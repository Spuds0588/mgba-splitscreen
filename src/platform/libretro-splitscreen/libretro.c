/* Copyright (c) 2026 mgba-splitscreen contributors
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 *
 * mgba-splitscreen libretro core: 2-4 linked mGBA GBA cores inside ONE core
 * instance, linked over the lockstep SIO coordinator (the same driver the
 * web/desktop apps drive). Multiplayer only: a single-ROM load boots an
 * in-core "how many players?" menu (2-4, driven by Player 1) - see
 * instances_menu.c; multi-ROM subsystem loads (GBA Link 2/3/4 Player) boot
 * their declared count directly; the Players per ROM core option is the
 * menu's persisted default.
 */
#include "libretro.h"

#include <mgba-util/common.h>

#include <mgba/core/core.h>
#include <mgba/core/log.h>
#include <mgba/core/serialize.h>
#include <mgba/core/version.h>
#include <mgba/gba/interface.h>
#include <mgba-util/memory.h>
#include <mgba-util/vfs.h>

#include "instances.h"
#include "instances_menu.h"
#include <mgba/internal/gba/sio/lockstep.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static retro_environment_t environCallback;
static retro_video_refresh_t videoCallback;
static retro_audio_sample_batch_t audioCallback;
static retro_input_poll_t inputPollCallback;
static retro_input_state_t inputCallback;
static retro_log_printf_t logCallback;

/* Each manager stays at a fixed address while its link drivers are alive. */
static struct sp_manager managers[2];
static struct sp_manager* sp = &managers[0];
static struct sp_video vid;
static void* romCopy;       /* single-ROM quick path: the shared ROM bytes */
static size_t romCopySize;
enum sp_content_mode {
	SP_CONTENT_NONE,
	SP_CONTENT_SINGLE_ROM,
	SP_CONTENT_SUBSYSTEM,
};
static enum sp_content_mode contentMode;
static char saveBase[PATH_MAX];
static size_t stateCapacity;
static bool pendingLoad;    /* deferred until first retro_run (options ready) */
static int pendingPlayers;
static bool menuActive;     /* in-core boot menu (single-ROM quick path) */
static unsigned lastWidth = 240;
static unsigned lastHeight = 160;

/* Forward: option values cached per frame. */
static enum spLayout layoutOpt = SP_LAYOUT_AUTO;
static enum spAudio audioOpt = SP_AUDIO_P1;
static int playersOpt = 1;
static int focusedOpt = 0;   /* zero-based player index for speaker/focus/overlay */
static bool fsAssistOpt = false;
static bool overlaysOpt = true;
static bool lowPassOpt = false;  /* audio post: single-pole low-pass */
static bool limiterOpt = true;   /* audio post: soft-knee limiter */
static unsigned advertisedRate = SP_DEFAULT_AUDIO_RATE;
static double silenceFraction;
static const double videoFps = 16777272.0 / 280896.0;
static bool coreOptionsChanged; /* option visibility changed since last poll */

/* The upstream keymap order: libretro pad -> GBA keymask bit. */
static const int keymap[] = {
	RETRO_DEVICE_ID_JOYPAD_A,
	RETRO_DEVICE_ID_JOYPAD_B,
	RETRO_DEVICE_ID_JOYPAD_SELECT,
	RETRO_DEVICE_ID_JOYPAD_START,
	RETRO_DEVICE_ID_JOYPAD_RIGHT,
	RETRO_DEVICE_ID_JOYPAD_LEFT,
	RETRO_DEVICE_ID_JOYPAD_UP,
	RETRO_DEVICE_ID_JOYPAD_DOWN,
	RETRO_DEVICE_ID_JOYPAD_R,
	RETRO_DEVICE_ID_JOYPAD_L,
};

/* Subsystem ids: documented custom range, chosen to avoid TGB Dual's 0x101. */
#define RETRO_GAME_TYPE_GBA_LINK_2P 0x201
#define RETRO_GAME_TYPE_GBA_LINK_3P 0x202
#define RETRO_GAME_TYPE_GBA_LINK_4P 0x203

/* Per-instance subsystem memory ids (TGB Dual's convention: >= 0x100). */
#define SP_MEMORY_P2 0x100
#define SP_MEMORY_P3 0x101
#define SP_MEMORY_P4 0x102

static void _spLogLine(const char* line) {
	if (logCallback) {
		logCallback(RETRO_LOG_INFO, "[splitscreen] %s\n", line);
	}
}

/* ---- Core options (v2) ----
 * Sent as a full static table; the view-layout VALUE LIST is rebuilt whenever
 * the number of emulated sessions changes (views that cannot hold N players
 * are removed from the menu instead of showing dead entries), and the whole
 * struct is re-sent to the frontend on load. Frontends without v2 support
 * fall back to the legacy SET_VARIABLES string form below. */
#define SP_OPT_LAYOUT 1 /* index of the layout definition in _optionDefs */

static struct retro_core_option_v2_definition _optionDefs[] = {
	{ "splitscreen_players", "Players per ROM (requires reload)", NULL,
	  "Link N instances of one ROM (subsystems load distinct ROMs instead). 1-player mode was removed: this core is for linked multiplayer; use upstream mGBA to play solo.",
	  NULL, NULL, { { NULL, NULL } }, "2" },
	{ "splitscreen_layout", "View layout", NULL,
	  "Applies live; per-viewer (each netplay client picks their own view).",
	  NULL, NULL, { { NULL, NULL } }, "auto" },
	{ "splitscreen_focus_player", "Focused player", NULL,
	  "Player enlarged in speaker/focus/overlay views. Applies live.",
	  NULL, NULL, { { NULL, NULL } }, "1" },
	{ "splitscreen_audio", "Audio source", NULL,
	  "Whose mix to play (mixed blends all players). Applies live.",
	  NULL, NULL, { { NULL, NULL } }, "player 1" },
	{ "splitscreen_audio_low_pass", "Audio low-pass filter", NULL,
	  "Tames GBA speaker harshness (upstream mGBA has the same option). Applies live.",
	  NULL, NULL, { { NULL, NULL } }, "on" },
	{ "splitscreen_audio_limiter", "Audio limiter", NULL,
	  "Soft-knee limiter: keeps 2-4 player mixed audio from hard-clipping. Applies live.",
	  NULL, NULL, { { NULL, NULL } }, "on" },
	{ "splitscreen_fs_assist", "Four Swords link assist", NULL,
	  "Handshake assist for Four Swords (matches the app default: off).",
	  NULL, NULL, { { NULL, NULL } }, "off" },
	{ "splitscreen_overlays", "Player outlines & badges", NULL,
	  "Colored border and P-number tag on each player's screen (like the app).",
	  NULL, NULL, { { NULL, NULL } }, "on" },
	{ NULL, NULL, NULL, NULL, NULL, NULL, { { NULL, NULL } }, NULL },
};

static struct retro_core_options_v2 _optionsV2 = {
	NULL,          /* categories: top level */
	_optionDefs,
};

/* Fill one option's value list from a NULL-terminated initializer. */
static void _setValues(struct retro_core_option_v2_definition* def,
                       const struct retro_core_option_value* vals, int count) {
	memset(def->values, 0, sizeof(def->values));
	memcpy(def->values, vals, sizeof(*vals) * count);
}

/* (Re)build the view-layout value list for `n` emulated sessions; n <= 0
 * means unknown (all views). Views that cannot hold n players are dropped:
 * 1P sees only Auto, 2P drops Quadrants, 3-4P drop the 2x1/1x2 grids. */
static void _setLayoutValues(int n) {
	static const struct retro_core_option_value all[] = {
		{ "auto", "Auto" },
		{ "2x1", "Side by side (2x1)" },
		{ "1x2", "Stacked (1x2)" },
		{ "2x2", "Quadrants (2x2)" },
		{ "speaker", "Speaker (big + strip)" },
		{ "focus", "Focus (single screen)" },
		{ "overlay", "Overlay (big + thumbnails)" },
	};
	static const struct retro_core_option_value two[] = {
		{ "auto", "Auto (side by side)" },
		{ "2x1", "Side by side (2x1)" },
		{ "1x2", "Stacked (1x2)" },
		{ "speaker", "Speaker (big + strip)" },
		{ "focus", "Focus (single screen)" },
		{ "overlay", "Overlay (big + thumbnails)" },
	};
	static const struct retro_core_option_value multi[] = {
		{ "auto", "Auto (quadrants)" },
		{ "2x2", "Quadrants (2x2)" },
		{ "speaker", "Speaker (big + strip)" },
		{ "focus", "Focus (single screen)" },
		{ "overlay", "Overlay (big + thumbnails)" },
	};
	static const struct retro_core_option_value solo[] = {
		{ "auto", "Single player" },
	};
	if (n <= 0) {
		_setValues(&_optionDefs[SP_OPT_LAYOUT], all, sizeof(all) / sizeof(*all));
	} else if (n == 1) {
		_setValues(&_optionDefs[SP_OPT_LAYOUT], solo, sizeof(solo) / sizeof(*solo));
	} else if (n == 2) {
		_setValues(&_optionDefs[SP_OPT_LAYOUT], two, sizeof(two) / sizeof(*two));
	} else {
		_setValues(&_optionDefs[SP_OPT_LAYOUT], multi, sizeof(multi) / sizeof(*multi));
	}
	_optionDefs[SP_OPT_LAYOUT].default_value = "auto";
	coreOptionsChanged = true;
}

static void _initOptionDefs(void) {
	static const struct retro_core_option_value valsPlayers[] = {
		{ "2", "2" }, { "3", "3" }, { "4", "4" },
	};
	static const struct retro_core_option_value valsFocus[] = {
		{ "1", "Player 1" }, { "2", "Player 2" }, { "3", "Player 3" }, { "4", "Player 4" },
	};
	static const struct retro_core_option_value valsAudio[] = {
		{ "player 1", "Player 1" }, { "player 2", "Player 2" },
		{ "player 3", "Player 3" }, { "player 4", "Player 4" }, { "mixed", "Mixed" },
	};
	static const struct retro_core_option_value valsAssist[] = {
		{ "off", "Off" }, { "on", "On" },
	};
	static const struct retro_core_option_value valsOverlays[] = {
		{ "on", "On" }, { "off", "Off" },
	};
	static const struct retro_core_option_value valsLowPass[] = {
		{ "off", "Off" }, { "on", "On" },
	};
	static const struct retro_core_option_value valsLimiter[] = {
		{ "on", "On" }, { "off", "Off" },
	};
	_setValues(&_optionDefs[0], valsPlayers, 3);
	_setValues(&_optionDefs[2], valsFocus, 4);
	_setValues(&_optionDefs[3], valsAudio, 5);
	_setValues(&_optionDefs[4], valsLowPass, 2);
	_setValues(&_optionDefs[5], valsLimiter, 2);
	_setValues(&_optionDefs[6], valsAssist, 2);
	_setValues(&_optionDefs[7], valsOverlays, 2);
	_setLayoutValues(0);
}

/* Hide options that make no sense for the current session (called by the
 * frontend's update-display poll and once right after a load). Returns
 * whether visibility changed since the last call, per the libretro spec. */
static bool _updateOptionVisibility(void) {
	int n = sp->nPlayers ? sp->nPlayers : pendingPlayers;
	struct retro_core_option_display d;
	d.visible = n > 1;
	d.key = "splitscreen_focus_player";
	environCallback(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &d);
	bool changed = coreOptionsChanged;
	coreOptionsChanged = false;
	return changed;
}

static const struct retro_subsystem_memory_info _gba1_mem[] = {
	{ "sav", RETRO_MEMORY_SAVE_RAM },
};
static const struct retro_subsystem_memory_info _gba2_mem[] = {
	{ "sav2", SP_MEMORY_P2 },
};
static const struct retro_subsystem_memory_info _gba3_mem[] = {
	{ "sav3", SP_MEMORY_P3 },
};
static const struct retro_subsystem_memory_info _gba4_mem[] = {
	{ "sav4", SP_MEMORY_P4 },
};

#define SP_ROM_INFO(n, mem) \
	{ "Player " #n, "gba", false, false, true, mem, sizeof(mem) / sizeof(*mem) }

static const struct retro_subsystem_rom_info _gba_roms2[] = {
	SP_ROM_INFO(1, _gba1_mem), SP_ROM_INFO(2, _gba2_mem),
};
static const struct retro_subsystem_rom_info _gba_roms3[] = {
	SP_ROM_INFO(1, _gba1_mem), SP_ROM_INFO(2, _gba2_mem), SP_ROM_INFO(3, _gba3_mem),
};
static const struct retro_subsystem_rom_info _gba_roms4[] = {
	SP_ROM_INFO(1, _gba1_mem), SP_ROM_INFO(2, _gba2_mem), SP_ROM_INFO(3, _gba3_mem),
	SP_ROM_INFO(4, _gba4_mem),
};

static const struct retro_subsystem_info _subsystems[] = {
	{ "GBA Link 2 Player", "gba_link_2p", _gba_roms2, 2, RETRO_GAME_TYPE_GBA_LINK_2P },
	{ "GBA Link 3 Player", "gba_link_3p", _gba_roms3, 3, RETRO_GAME_TYPE_GBA_LINK_3P },
	{ "GBA Link 4 Player", "gba_link_4p", _gba_roms4, 4, RETRO_GAME_TYPE_GBA_LINK_4P },
	{ NULL, NULL, NULL, 0, 0 },
};

static void _applyFsAssist(void) {
	if (sp->linkAttached) {
		sp_set_fs_assist(sp, fsAssistOpt);
	}
}

static enum spLayout lastLoggedLayout = SP_LAYOUT_AUTO;
static int lastLoggedFocus = -1;

/* Can session size `n` show this layout? (Mirrors the dynamic option list.) */
static bool _layoutValidFor(int n, enum spLayout layout) {
	if (n <= 1) {
		return layout == SP_LAYOUT_AUTO;
	}
	switch (layout) {
	case SP_LAYOUT_SPEAKER:
	case SP_LAYOUT_FOCUS:
	case SP_LAYOUT_OVERLAY:
		return true;
	case SP_LAYOUT_2X1:
	case SP_LAYOUT_1X2:
		return n == 2;
	case SP_LAYOUT_2X2:
		return n >= 3;
	case SP_LAYOUT_AUTO:
	default:
		return true;
	}
}

static const char* _layoutName(enum spLayout layout) {
	switch (layout) {
	case SP_LAYOUT_2X1: return "side by side";
	case SP_LAYOUT_1X2: return "stacked";
	case SP_LAYOUT_2X2: return "quadrants";
	case SP_LAYOUT_SPEAKER: return "speaker";
	case SP_LAYOUT_FOCUS: return "focus";
	case SP_LAYOUT_OVERLAY: return "overlay";
	case SP_LAYOUT_AUTO:
	default: return "auto";
	}
}

static void _readOptions(void) {
	struct retro_variable var;
	var.value = NULL;

	var.key = "splitscreen_layout";
	layoutOpt = SP_LAYOUT_AUTO;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		if (strcmp(var.value, "2x1") == 0) layoutOpt = SP_LAYOUT_2X1;
		else if (strcmp(var.value, "1x2") == 0) layoutOpt = SP_LAYOUT_1X2;
		else if (strcmp(var.value, "2x2") == 0) layoutOpt = SP_LAYOUT_2X2;
		else if (strcmp(var.value, "speaker") == 0) layoutOpt = SP_LAYOUT_SPEAKER;
		else if (strcmp(var.value, "focus") == 0) layoutOpt = SP_LAYOUT_FOCUS;
		else if (strcmp(var.value, "overlay") == 0) layoutOpt = SP_LAYOUT_OVERLAY;
	}

	var.key = "splitscreen_focus_player";
	focusedOpt = 0;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		focusedOpt = atoi(var.value) - 1;
		if (focusedOpt < 0 || focusedOpt >= SP_MAX_PLAYERS) {
			focusedOpt = 0;
		}
	}

	var.key = "splitscreen_audio";
	audioOpt = SP_AUDIO_P1;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		if (strcmp(var.value, "player 1") == 0) audioOpt = SP_AUDIO_P1;
		else if (strcmp(var.value, "player 2") == 0) audioOpt = SP_AUDIO_P2;
		else if (strcmp(var.value, "player 3") == 0) audioOpt = SP_AUDIO_P3;
		else if (strcmp(var.value, "player 4") == 0) audioOpt = SP_AUDIO_P4;
		else if (strcmp(var.value, "mixed") == 0) audioOpt = SP_AUDIO_MIX;
	}

	var.key = "splitscreen_players";
	/* 1-player sessions were removed (this core is linked-multiplayer only);
	 * a stale persisted "1" clamps to 2 so old configs still load. */
	playersOpt = 2;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		playersOpt = atoi(var.value);
		if (playersOpt < 2 || playersOpt > SP_MAX_PLAYERS) {
			playersOpt = 2;
		}
	}

	var.key = "splitscreen_audio_low_pass";
	lowPassOpt = true;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		lowPassOpt = strcmp(var.value, "on") == 0;
	}

	var.key = "splitscreen_audio_limiter";
	limiterOpt = true;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		limiterOpt = strcmp(var.value, "off") != 0;
	}

	var.key = "splitscreen_fs_assist";
	fsAssistOpt = false;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		fsAssistOpt = strcmp(var.value, "on") == 0;
	}

	var.key = "splitscreen_overlays";
	overlaysOpt = true;
	if (environCallback(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value) {
		overlaysOpt = strcmp(var.value, "on") == 0;
	}

	/* A persisted value may name a view the current session cannot show (e.g.
	 * a saved quadrant layout after dropping to 2 players); fall back to Auto. */
	if (!_layoutValidFor(sp->nPlayers ? sp->nPlayers : pendingPlayers, layoutOpt)) {
		layoutOpt = SP_LAYOUT_AUTO;
	}

	if (layoutOpt != lastLoggedLayout || focusedOpt != lastLoggedFocus) {
		char msg[96];
		snprintf(msg, sizeof(msg), "view: %s, focused player %d",
		         _layoutName(layoutOpt), focusedOpt + 1);
		_spLogLine(msg);
		lastLoggedLayout = layoutOpt;
		lastLoggedFocus = focusedOpt;
	}
	_applyFsAssist();
}

#define SP_MAX_W 480
#define SP_MAX_H 480  /* speaker view: 2x focused (320) + 1x strip (160) */
static unsigned baseWidth, baseHeight; /* geometry the aspect was built from */

static void _applyGeometry(void) {
	int n = sp->nPlayers ? sp->nPlayers : pendingPlayers;
	unsigned wantW, wantH;
	switch (layoutOpt) {
	case SP_LAYOUT_2X1:
		wantW = 480;
		wantH = 160;
		break;
	case SP_LAYOUT_1X2:
		wantW = 240;
		wantH = 320;
		break;
	case SP_LAYOUT_2X2:
		wantW = 480;
		wantH = 320;
		break;
	case SP_LAYOUT_SPEAKER:
		/* 2x focused screen on top (320) + 1x strip beneath (160). */
		wantW = 480;
		wantH = 480;
		break;
	case SP_LAYOUT_OVERLAY:
	case SP_LAYOUT_FOCUS:
		/* Focused player alone at 2x (overlay PiPs draw over the edge). */
		wantW = 480;
		wantH = 320;
		break;
	case SP_LAYOUT_AUTO:
	default:
		if (n <= 2) {
			wantW = 480;
			wantH = 160;
		} else {
			wantW = 480;
			wantH = 320;
		}
		break;
	}
	if (wantW != lastWidth || wantH != lastHeight) {
		struct retro_system_av_info info;
		retro_get_system_av_info(&info);
		info.geometry.base_width = wantW;
		info.geometry.base_height = wantH;
		/* retro_get_system_av_info derives the aspect from the PREVIOUS
		 * base size; with it stale, the frontend stretched the new composite
		 * to the old view's shape after every live layout switch. */
		info.geometry.aspect_ratio = wantW / (double) wantH;
		info.geometry.max_width = SP_MAX_W;
		info.geometry.max_height = SP_MAX_H;
		advertisedRate = (unsigned) info.timing.sample_rate;
		environCallback(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &info);
		lastWidth = wantW;
		lastHeight = wantH;
		baseWidth = wantW;
		baseHeight = wantH;
	}
	vid.width = wantW;
	vid.height = wantH;
	vid.outSize = (size_t) wantW * wantH * BYTES_PER_PIXEL;
}

static void _clearContent(void) {
	sp_deinit(sp);
	free(romCopy);
	romCopy = NULL;
	romCopySize = 0;
	free(vid.out);
	memset(&vid, 0, sizeof(vid));
	contentMode = SP_CONTENT_NONE;
	saveBase[0] = '\0';
	stateCapacity = 0;
	pendingLoad = false;
	menuActive = false;
	pendingPlayers = 0;
	baseWidth = baseHeight = 0;
	lastWidth = lastHeight = 0;
	advertisedRate = SP_DEFAULT_AUDIO_RATE;
	silenceFraction = 0;
}

static bool _copyContent(const struct retro_game_info* game, enum sp_content_mode mode,
                         int nPlayers) {
	if (!game || !game->data || !game->size) {
		return false;
	}
	void* copy = malloc(game->size);
	mColor* output = malloc(SP_MAX_W * SP_MAX_H * BYTES_PER_PIXEL);
	if (!copy || !output) {
		free(copy);
		free(output);
		return false;
	}
	memcpy(copy, game->data, game->size);
	_clearContent();
	romCopy = copy;
	romCopySize = game->size;
	vid.out = output;
	contentMode = mode;
	pendingPlayers = nPlayers;
	pendingLoad = true;
	stateCapacity = sp_serialize_size(mode == SP_CONTENT_SINGLE_ROM ? SP_MAX_PLAYERS : nPlayers);
	return true;
}

static void _commitSession(struct sp_manager* ready) {
	struct sp_manager* outgoing = sp;
	sp = ready;
	if (outgoing != ready) {
		sp_deinit(outgoing);
	}
	sp_accept(sp);
	pendingLoad = false;
	menuActive = false;
	pendingPlayers = 0;
	silenceFraction = 0;
	_readOptions();
	lastWidth = lastHeight = 0; /* Send the accepted session's geometry and rate. */
	_applyGeometry();
	_setLayoutValues(sp->nPlayers);
	_updateOptionVisibility();
	char msg[96];
	snprintf(msg, sizeof(msg), "loaded %d linked players (per-viewer views active)", sp->nPlayers);
	_spLogLine(msg);
}

static bool _doLoad(int nPlayers) {
	if (!sp_load(sp, nPlayers, romCopy, romCopySize, saveBase, NULL)) {
		_clearContent();
		return false;
	}
	_commitSession(sp);
	return true;
}

static void _updateAudioTiming(void) {
	sp_update_audio_rates(sp);
	unsigned rate = sp->players[0].audioRate;
	if (rate != advertisedRate) {
		struct retro_system_av_info info;
		retro_get_system_av_info(&info);
		advertisedRate = rate;
		environCallback(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &info);
	}
}

static void _sendSilence(void) {
	if (!audioCallback) {
		return;
	}
	static const int16_t silence[SP_AUDIO_MAX_FRAMES * 2];
	double frames = silenceFraction + advertisedRate / videoFps;
	size_t remaining = (size_t) frames;
	silenceFraction = frames - remaining;
	while (remaining) {
		size_t chunk = remaining < SP_AUDIO_MAX_FRAMES ? remaining : SP_AUDIO_MAX_FRAMES;
		audioCallback(silence, chunk);
		remaining -= chunk;
	}
}

/* ---- libretro API ---- */

unsigned retro_api_version(void) {
	return RETRO_API_VERSION;
}

void retro_set_environment(retro_environment_t env) {
	environCallback = env;
	/* Populate the v2 value lists BEFORE sending the struct: frontends parse
	 * it immediately, and empty value lists made RetroArch silently drop
	 * every option (Core Options showed nothing). retro_init re-runs this
	 * for frontends that call it before reading options. */
	_initOptionDefs();
	struct retro_core_options_update_display_callback udisp = {
		_updateOptionVisibility,
	};
		environCallback(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK, &udisp);
		/* Prefer the v2 interface (per-value visibility, clean labels); fall
		 * back to the legacy string form for frontends without v2. */
		if (!environCallback(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2, &_optionsV2)) {
			static struct retro_variable vars[] = {
				{ "splitscreen_players",
				  "Players per ROM (requires reload); 2|3|4" },
				{ "splitscreen_layout",
				  "View layout (applies live); auto|2x1|1x2|2x2|speaker|focus|overlay" },
				{ "splitscreen_focus_player",
				  "Focused player (applies live); 1|2|3|4" },
				{ "splitscreen_audio",
				  "Audio source (applies live); player 1|player 2|player 3|player 4|mixed" },
				{ "splitscreen_audio_low_pass",
				  "Audio low-pass filter (applies live); on|off" },
				{ "splitscreen_audio_limiter",
				  "Audio limiter (applies live); on|off" },
				{ "splitscreen_fs_assist",
				  "Four Swords link handshake assist; off|on" },
				{ "splitscreen_overlays",
				  "Player outlines & badges; on|off" },
				{ NULL, NULL },
			};
			environCallback(RETRO_ENVIRONMENT_SET_VARIABLES, vars);
		}
		environCallback(RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO, (void*) _subsystems);
}

void retro_set_video_refresh(retro_video_refresh_t video) {
	videoCallback = video;
}

void retro_set_audio_sample(retro_audio_sample_t audio) {
	UNUSED(audio);
}

void retro_set_audio_sample_batch(retro_audio_sample_batch_t audioBatch) {
	audioCallback = audioBatch;
}

void retro_set_input_poll(retro_input_poll_t inputPoll) {
	inputPollCallback = inputPoll;
}

void retro_set_input_state(retro_input_state_t input) {
	inputCallback = input;
}

void retro_get_system_info(struct retro_system_info* info) {
	info->need_fullpath = false;
	info->valid_extensions = "gba";
	info->library_version = "0.1.0";
	info->library_name = "mGBA Splitscreen";
	info->block_extract = false;
}

void retro_get_system_av_info(struct retro_system_av_info* info) {
	unsigned w = baseWidth ? baseWidth : (lastWidth ? lastWidth : 480);
	unsigned h = baseHeight ? baseHeight : (lastHeight ? lastHeight : 160);
	info->geometry.base_width = w;
	info->geometry.base_height = h;
	info->geometry.max_width = SP_MAX_W;
	info->geometry.max_height = SP_MAX_H;
	info->geometry.aspect_ratio = w / (double) h;
	/* 59.7275 Hz GBA video. The sample rate is DYNAMIC: games may rewrite
	 * SOUNDBIAS (Mario Kart Super Circuit does at boot), which changes the
	 * emulator's production rate (32768 -> 65536 Hz). Advertising a stale
	 * rate makes the frontend's audio pacing wedge retro_run entirely. */
	info->timing.fps = videoFps;
	info->timing.sample_rate = sp->nPlayers ? sp->players[0].audioRate : SP_DEFAULT_AUDIO_RATE;
}

void retro_init(void) {
	enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_RGB565;
	environCallback(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt);

	struct retro_input_descriptor descs[SP_MAX_PLAYERS * 10 + 1];
	int d = 0;
	for (unsigned port = 0; port < SP_MAX_PLAYERS; ++port) {
		static const char* names[10] = { "A", "B", "Select", "Start", "Right", "Left", "Up", "Down", "R", "L" };
		for (unsigned k = 0; k < 10; ++k) {
			static char labels[SP_MAX_PLAYERS][10][16];
			snprintf(labels[port][k], sizeof(labels[port][k]), "P%u %s", port + 1, names[k]);
			descs[d].port = port;
			descs[d].device = RETRO_DEVICE_JOYPAD;
			descs[d].index = 0;
			descs[d].id = keymap[k];
			descs[d].description = labels[port][k];
			++d;
		}
	}
	descs[d].description = NULL;
	environCallback(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, descs);

	struct retro_log_callback log;
	if (environCallback(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log)) {
		logCallback = log.log;
	} else {
		logCallback = NULL;
	}
	spLogCallback = _spLogLine;

	_clearContent();
	vid.layout = SP_LAYOUT_AUTO;
	vid.audio = SP_AUDIO_P1;
	_initOptionDefs();

	static struct mLogger logger; /* lives for the process: fine, global state allowed */
	logger.log = 0;
	(void) logger;
}

void retro_deinit(void) {
	_clearContent();
}

void retro_reset(void) {
	/* Diagnostic: the MKSC 4P "session restarted" mystery (2026-10-01) traced
	 * to a full SIO teardown+rebuild, which only this path or retro_unload_game
	 * can produce. Log which one the frontend asked for. */
	_spLogLine("frontend requested RESET (retro_reset)");
	sp_reset(sp);
	menuActive = false; /* a reset restarts the game, not the boot menu */
}

static uint32_t _readKeys(unsigned port) {
	uint32_t keys = 0;
	for (unsigned i = 0; i < sizeof(keymap) / sizeof(*keymap); ++i) {
		keys |= (uint32_t) (!!inputCallback(port, RETRO_DEVICE_JOYPAD, 0, keymap[i])) << i;
	}
	return keys;
}

void retro_run(void) {
	/* Boot menu (single-ROM loads): render through the normal video callback
	 * until P1 confirms a count, then spin the sessions up in-place. The
	 * frontend sees only a slow-loading core. */
	if (menuActive) {
		_applyGeometry(); /* 480x160 menu canvas before the first draw */
		spMenuFrame(&vid, inputPollCallback, _readKeys);
		videoCallback(vid.out, vid.width, vid.height, vid.width * BYTES_PER_PIXEL);
		_sendSilence();
		if (spMenuTakeConfirmed()) {
			if (!_doLoad(spMenuSelection())) {
				_spLogLine("ERROR: load failed after menu; refusing to run");
			}
		}
		return;
	}
	if (pendingLoad && !_doLoad(pendingPlayers)) {
		_spLogLine("ERROR: load failed; refusing to run");
		return;
	}

	if (!sp->nPlayers) {
		return;
	}

	/* Option updates are cheap; layout/audio/focus changes apply live. */
	_readOptions();
	vid.layout = layoutOpt;
	vid.audio = audioOpt;
	vid.focused = focusedOpt;
	vid.overlays = overlaysOpt;
	sp->lowPass = lowPassOpt;
	sp->limiter = limiterOpt;
	_applyGeometry();

	/* Even a step-cap bailout still presents the last complete snapshots. */
	sp_run_frame(sp, inputPollCallback, _readKeys);
	_updateAudioTiming();

	sp_composite(sp, &vid, overlaysOpt);
	videoCallback(vid.out, vid.width, vid.height, vid.width * BYTES_PER_PIXEL);

	int16_t mix[SP_AUDIO_MAX_FRAMES * 2];
	size_t produced = sp_audio(sp, audioOpt, mix, SP_AUDIO_MAX_FRAMES);
	if (!produced) {
		_sendSilence();
	} else if (audioCallback) {
		audioCallback(mix, produced);
	}
}

bool retro_load_game(const struct retro_game_info* game) {
	/* Retain the ROM so the boot menu or an incoming state can choose the count. */
	if (!_copyContent(game, SP_CONTENT_SINGLE_ROM, 2)) {
		return false;
	}
	const char* saveDir = NULL;
	if (!environCallback(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &saveDir)) {
		saveDir = NULL;
	}
	sp_save_base(saveBase, game->path, saveDir);
	_readOptions();
	menuActive = true;
	spMenuStart(playersOpt);
	return true;
}

bool retro_load_game_special(unsigned game_type, const struct retro_game_info* info, size_t num_info) {
	int n = 0;
	switch (game_type) {
	case RETRO_GAME_TYPE_GBA_LINK_2P:
		n = 2;
		break;
	case RETRO_GAME_TYPE_GBA_LINK_3P:
		n = 3;
		break;
	case RETRO_GAME_TYPE_GBA_LINK_4P:
		n = 4;
		break;
	default:
		_spLogLine("unsupported subsystem type");
		return false;
	}
	if (!info || num_info < (size_t) n) {
		char msg[96];
		snprintf(msg, sizeof(msg), "subsystem needs %d ROMs, got %u", n, (unsigned) num_info);
		_spLogLine(msg);
		return false;
	}
	/* The declared slots still run copies of the primary ROM. */
	if (!_copyContent(&info[0], SP_CONTENT_SUBSYSTEM, n)) {
		return false;
	}
	_readOptions();
	return true;
}

void retro_unload_game(void) {
	_spLogLine("frontend requested UNLOAD (retro_unload_game)");
	_clearContent();
}

unsigned retro_get_region(void) {
	return RETRO_REGION_NTSC;
}

void retro_set_controller_port_device(unsigned port, unsigned device) {
	/* Per-player joypads are read directly by port; nothing to negotiate. */
	UNUSED(port);
	UNUSED(device);
}

size_t retro_serialize_size(void) {
	return stateCapacity;
}

bool retro_serialize(void* data, size_t size) {
	return sp->nPlayers && sp_serialize(sp, data, size);
}

bool retro_unserialize(const void* data, size_t size) {
	int count = sp_state_player_count(data, size);
	if (!count) {
		return false;
	}
	if (count == sp->nPlayers) {
		if (!sp_unserialize(sp, data, size)) {
			return false;
		}
		_updateAudioTiming();
		return true;
	}
	if (contentMode != SP_CONTENT_SINGLE_ROM || !romCopy || !romCopySize) {
		return false;
	}

	struct sp_manager* candidate = sp == &managers[0] ? &managers[1] : &managers[0];
	if (!sp_load(candidate, count, romCopy, romCopySize, saveBase, sp)) {
		return false;
	}
	if (!sp_unserialize(candidate, data, size)) {
		sp_deinit(candidate);
		return false;
	}
	_commitSession(candidate);
	return true;
}

void retro_cheat_reset(void) {
	/* Per-player cheats land in phase 6 (per-player core options). */
}

void retro_cheat_set(unsigned index, bool enabled, const char* code) {
	UNUSED(index);
	UNUSED(enabled);
	UNUSED(code);
}

void* retro_get_memory_data(unsigned id) {
	if (contentMode != SP_CONTENT_SUBSYSTEM || !sp->nPlayers) {
		return NULL;
	}
	return sp_memory_data(sp, id);
}

size_t retro_get_memory_size(unsigned id) {
	if (contentMode != SP_CONTENT_SUBSYSTEM || !sp->nPlayers) {
		return 0;
	}
	return sp_memory_size(sp, id);
}
