/* Copyright (c) 2026 mgba-splitscreen contributors
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 *
 * Instance manager: N linked mGBA cores on one thread. The frame loop is a C
 * port of the Rust EmulationManager's cooperative stepping
 * (mgba-splitscreen/src-tauri/src/emulation.rs): every player is advanced one
 * video frame by budgeted runLoop() steps, switching players whenever the
 * lockstep SIO driver puts one to sleep — the other player's transfers are
 * what wake it. Video composites the last COMPLETE frame per player
 * (snapshot on frame-counter change, before the ROM's vblank handler clears
 * the buffer), audio mixes per the selected source.
 */
#include "instances.h"

#include <mgba/core/core.h>
#include <mgba/core/serialize.h>
#include <mgba/core/timing.h>
#include <mgba/gba/interface.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/memory.h>
#include <mgba/internal/gba/serialize.h>
#include <mgba-util/audio-buffer.h>
#include <mgba-util/memory.h>

#include <errno.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#endif

static void _spResetAudioPost(void); /* defined with the audio helpers */

/* Livelock guard, same cap as the Rust loop. */
#define SP_MAX_STEPS 100000
/* Fallback per-frame cycle budget for an unrecognized core (~280896 for GBA). */
#define SP_FRAME_CYCLES_FALLBACK 280896

/* The lockstep callbacks recover the owning sp_player by casting the passed
 * &p->lockstepUser back to struct sp_player*, which is only valid when the
 * lockstepUser member sits at offset 0. Keep this assert with the struct. */
_Static_assert(offsetof(struct sp_player, lockstepUser) == 0,
               "mLockstepUser must be the first member of sp_player");

static void _spLog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

void (*spLogCallback)(const char* line) = NULL; /* wired by libretro.c */

static void _spLog(const char* fmt, ...) {
	char line[256];
	va_list args;
	va_start(args, fmt);
	vsnprintf(line, sizeof(line), fmt, args);
	va_end(args);
	if (spLogCallback) {
		spLogCallback(line);
	}
}

/* ---- Lockstep user callbacks (set the sleep flag; see emulation.rs) ---- */

static void _lockstepSleep(struct mLockstepUser* user) {
	struct sp_player* p = (struct sp_player*) user;
	p->asleep = true;
}

static void _lockstepWake(struct mLockstepUser* user) {
	struct sp_player* p = (struct sp_player*) user;
	p->asleep = false;
}

static int _lockstepRequestedId(struct mLockstepUser* user) {
	/* The driver asks which wire id this player wants; report the assigned
	 * slot (0..3). The coordinator renumbers by attach order anyway. */
	struct sp_player* p = (struct sp_player*) user;
	return p->playerId;
}

static void _lockstepPlayerIdChanged(struct mLockstepUser* user, int id) {
	struct sp_player* p = (struct sp_player*) user;
	p->playerId = id;
	_spLog("[splitscreen] player assigned wire id %d", id);
}

/* ---- Per-player audio pacing (port of the upstream core's leaky average) ---- */

#define SP_AUDIO_ALPHA (1.0f / 180.0f)

void sp_update_audio_rates(struct sp_manager* sp) {
	for (int i = 0; i < sp->nPlayers; ++i) {
		struct sp_player* p = &sp->players[i];
		struct mCore* core = p->core;
		unsigned rate = core->audioSampleRate(core);
		if (rate == p->audioRate) {
			continue;
		}
		p->audioRate = rate;
		double samples = (double) rate * core->frameCycles(core) / core->frequency(core);
		size_t frames = (size_t) samples + 1;
		size_t capacity = frames * 2;
		core->setAudioBufferSize(core, capacity < 0x4000 ? capacity : 0x4000);
		sp->audioEma[i] = (float) samples;
		if (i == 0) {
			sp->samplesPerFrame = frames;
		}
	}
}

/* ---- Single-ROM battery saves ---- */

static bool _spIsSeparator(char c) {
	return c == '/' || c == '\\';
}

#ifdef _WIN32
static bool _spWidePath(const char* path, wchar_t wide[PATH_MAX]) {
	return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, PATH_MAX) != 0;
}
#endif

void sp_save_base(char base[PATH_MAX], const char* romPath, const char* saveDir) {
	base[0] = '\0';
	if (!romPath || !romPath[0]) {
		_spLog("battery persistence disabled: missing ROM path");
		return;
	}
	const char* name = romPath;
#ifdef _WIN32
	if (isalpha((unsigned char) name[0]) && name[1] == ':') {
		name += 2;
	}
#endif
	for (const char* c = name; *c; ++c) {
		if (_spIsSeparator(*c)) {
			name = c + 1;
		}
	}
	const char* dot = strrchr(name, '.');
	size_t nameLen = dot ? (size_t) (dot - name) : strlen(name);
	if (!nameLen || strcmp(name, "..") == 0) {
		_spLog("battery persistence disabled: missing ROM basename");
		return;
	}

	char directory[PATH_MAX];
	int dirLen;
	if (saveDir && saveDir[0]) {
		dirLen = snprintf(directory, sizeof(directory), "%s", saveDir);
	} else if (name == romPath) {
		dirLen = snprintf(directory, sizeof(directory), ".");
#ifdef _WIN32
	} else if (name == romPath + 2 && romPath[1] == ':') {
		dirLen = snprintf(directory, sizeof(directory), "%.2s.", romPath);
#endif
	} else if ((size_t) (name - romPath) < sizeof(directory)) {
		/* Retain the final separator so roots such as / and C:\ stay intact. */
		dirLen = snprintf(directory, sizeof(directory), "%.*s", (int) (name - romPath), romPath);
	} else {
		dirLen = -1;
	}
	if (dirLen <= 0 || (size_t) dirLen >= sizeof(directory) || nameLen >= PATH_MAX) {
		_spLog("battery persistence disabled: save path is too long");
		return;
	}
#ifndef _WIN32
	if ((!saveDir || !saveDir[0]) && name != romPath) {
		for (int i = 0; i < dirLen; ++i) {
			if (directory[i] == '\\') {
				directory[i] = '/';
			}
		}
	}
#endif
#ifdef _WIN32
	const char* separator = _spIsSeparator(directory[dirLen - 1]) ? "" : "/";
#else
	/* A backslash in a frontend-provided Unix directory is literal. */
	const char* separator = directory[dirLen - 1] == '/' ? "" : "/";
#endif
	int len = snprintf(base, PATH_MAX, "%s%s%.*s", directory, separator, (int) nameLen, name);
	if (len <= 0 || (size_t) len + sizeof(".srm4") > PATH_MAX) {
		_spLog("battery persistence disabled: save path is too long");
		base[0] = '\0';
		return;
	}
#ifdef _WIN32
	wchar_t wide[PATH_MAX];
	/* Query the directory's "." entry as GetFileAttributesW rejects bare
	 * UNC share roots. Keep the saved path itself unchanged. */
	char directoryEntry[PATH_MAX];
	int entryLen = snprintf(directoryEntry, sizeof(directoryEntry), "%s%s.", directory, separator);
	DWORD attributes = INVALID_FILE_ATTRIBUTES;
	if (entryLen > 0 && (size_t) entryLen < sizeof(directoryEntry) && _spWidePath(directoryEntry, wide)) {
		attributes = GetFileAttributesW(wide);
	}
	bool usable = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
#else
	struct stat st;
	bool usable = stat(directory, &st) == 0 && S_ISDIR(st.st_mode);
#endif
	if (!usable) {
		_spLog("battery persistence disabled: unusable save directory '%s'", directory);
		base[0] = '\0';
	}
}

static bool _spReadSave(struct sp_player* p, int index) {
#ifdef _WIN32
	wchar_t path[PATH_MAX];
	if (!_spWidePath(p->savePath, path)) {
		_spLog("player %d: invalid battery save path", index + 1);
		return false;
	}
	FILE* file = _wfopen(path, L"rb");
#else
	struct stat st;
	if (lstat(p->savePath, &st) == 0 && !S_ISREG(st.st_mode)) {
		_spLog("player %d: battery save path is not a regular file", index + 1);
		return false;
	}
	FILE* file = fopen(p->savePath, "rb");
#endif
	if (!file) {
		if (errno == ENOENT) {
			return true;
		}
		_spLog("player %d: cannot open battery save: %s", index + 1, strerror(errno));
		return false;
	}
	size_t count = fread(p->saveData, 1, p->saveSize, file);
	int extra = fgetc(file);
	const char* error = NULL;
	if (ferror(file)) {
		error = "read failed";
	} else if (count >= sizeof("#RZIPv") - 1 && !memcmp(p->saveData, "#RZIPv", sizeof("#RZIPv") - 1)) {
		error = "RetroArch RZIP save needs conversion to raw SRAM";
	} else if (!count || extra != EOF) {
		error = "empty or oversized file";
	}
	if (fclose(file) != 0 && !error) {
		error = "close failed";
	}
	if (error) {
		memset(p->saveData, 0xFF, p->saveSize);
		_spLog("player %d: battery save import failed (%s)", index + 1, error);
		return false;
	}
	return true;
}

static void _spSeedSave(struct sp_player* p, int index, const char* base,
                        const struct sp_manager* outgoing) {
	static const char* const suffixes[] = { ".srm", ".srm2", ".srm3", ".srm4" };
	if (outgoing && index < outgoing->nPlayers) {
		const struct sp_player* old = &outgoing->players[index];
		memcpy(p->saveData, old->saveData, p->saveSize);
		memcpy(p->savePath, old->savePath, sizeof(p->savePath));
		p->saveWritable = old->saveWritable;
	} else if (base && base[0]) {
		int len = snprintf(p->savePath, sizeof(p->savePath), "%s%s", base, suffixes[index]);
		if (len <= 0 || (size_t) len >= sizeof(p->savePath)) {
			p->savePath[0] = '\0';
			_spLog("player %d: battery save path is too long", index + 1);
			return;
		}
		p->saveWritable = _spReadSave(p, index);
	}
}

static void _spWriteSave(const struct sp_player* p, int index) {
#ifdef _WIN32
	wchar_t path[PATH_MAX];
	wchar_t directory[PATH_MAX];
	wchar_t temp[PATH_MAX] = { 0 };
	if (!_spWidePath(p->savePath, path)) {
		_spLog("player %d: invalid battery save path", index + 1);
		return;
	}
	wcscpy(directory, path);
	wchar_t* end = directory + wcslen(directory);
	while (end > directory && end[-1] != L'/' && end[-1] != L'\\') {
		--end;
	}
	*end = L'\0';
	if (!directory[0] || !GetTempFileNameW(directory, L"mgb", 0, temp) || !temp[0]) {
		_spLog("player %d: cannot create temporary battery save (Windows error %lu)",
		       index + 1, (unsigned long) GetLastError());
		return;
	}
	FILE* file = _wfopen(temp, L"wb");
#else
	char temp[PATH_MAX];
	const char* end = strrchr(p->savePath, '/');
	int len = snprintf(temp, sizeof(temp), "%.*s.mgba-save-XXXXXX",
	                   end ? (int) (end + 1 - p->savePath) : 0, p->savePath);
	if (len <= 0 || (size_t) len >= sizeof(temp)) {
		_spLog("player %d: temporary battery save path is too long", index + 1);
		return;
	}
	int fd = mkstemp(temp);
	if (fd < 0) {
		_spLog("player %d: cannot create temporary battery save: %s", index + 1, strerror(errno));
		return;
	}
	FILE* file = fdopen(fd, "wb");
#endif
	int error = 0;
	if (!file) {
		error = errno ? errno : EIO;
#ifndef _WIN32
		close(fd);
#endif
	} else {
		if (fwrite(p->saveData, 1, p->saveSize, file) != p->saveSize) {
			error = errno ? errno : EIO;
		}
		if (fflush(file) != 0 && !error) {
			error = errno ? errno : EIO;
		}
		if (fclose(file) != 0 && !error) {
			error = errno ? errno : EIO;
		}
	}
	if (error) {
		_spLog("player %d: cannot write battery save: %s", index + 1, strerror(error));
	} else {
#ifdef _WIN32
		if (MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING)) {
			return;
		}
		_spLog("player %d: cannot replace battery save (Windows error %lu)",
		       index + 1, (unsigned long) GetLastError());
#else
		if (rename(temp, p->savePath) == 0) {
			return;
		}
		_spLog("player %d: cannot replace battery save: %s", index + 1, strerror(errno));
#endif
	}
#ifdef _WIN32
	DeleteFileW(temp);
#else
	remove(temp);
#endif
}

/* ---- Loading ---- */

static bool _spLoadOne(struct sp_player* p, int index, const void* rom, size_t romSize) {
	memset(p, 0, sizeof(*p));
	p->playerId = index;

	/* Per-player ROM copy: save data must not alias between players. */
	p->romData = anonymousMemoryMap(romSize);
	if (!p->romData) {
		return false;
	}
	memcpy(p->romData, rom, romSize);
	p->romSize = romSize;

	struct VFile* vfm = VFileFromMemory(p->romData, romSize);
	if (!vfm) {
		return false;
	}

	p->core = mCoreFindVF(vfm);
	if (!p->core) {
		vfm->close(vfm);
		return false;
	}
	if (p->core->platform(p->core) != mPLATFORM_GBA) {
		_spLog("[splitscreen] player %d: not a GBA ROM (GB/GBC in the GBA link subsystem is rejected)", index);
		free(p->core);
		p->core = NULL;
		vfm->close(vfm);
		return false;
	}

	mCoreInitConfig(p->core, NULL);
	/* Repo gotcha: core->init() BEFORE handing the core any buffers. */
	if (!p->core->init(p->core)) {
		mCoreConfigDeinit(&p->core->config);
		free(p->core);
		p->core = NULL;
		vfm->close(vfm);
		return false;
	}
	if (!p->core->loadROM(p->core, vfm)) {
		struct GBA* gba = p->core->board;
		if (gba->romVf != vfm && gba->mbVf != vfm) {
			vfm->close(vfm);
		}
		return false;
	}

	p->videoBuf = anonymousMemoryMap(SP_VIDEO_W * SP_VIDEO_H * BYTES_PER_PIXEL);
	if (!p->videoBuf) {
		return false;
	}
	memset(p->videoBuf, 0xFF, SP_VIDEO_W * SP_VIDEO_H * BYTES_PER_PIXEL);
	p->core->setVideoBuffer(p->core, p->videoBuf, SP_VIDEO_W);
	p->audio = p->core->getAudioBuffer(p->core);

	p->snapshot = anonymousMemoryMap(SP_VIDEO_W * SP_VIDEO_H * BYTES_PER_PIXEL);
	if (!p->snapshot) {
		return false;
	}
	memset(p->snapshot, 0, SP_VIDEO_W * SP_VIDEO_H * BYTES_PER_PIXEL);

	/* Each slot owns its flash-1M-sized backing buffer. */
	p->saveData = anonymousMemoryMap(GBA_SIZE_FLASH1M);
	if (!p->saveData) {
		return false;
	}
	memset(p->saveData, 0xFF, GBA_SIZE_FLASH1M);
	p->saveSize = GBA_SIZE_FLASH1M;

	/* Link driver: create + attach BEFORE reset, or games see the cable
	 * mid-boot (repo gotcha). */
	p->lockstepUser.sleep = _lockstepSleep;
	p->lockstepUser.wake = _lockstepWake;
	p->lockstepUser.requestedId = _lockstepRequestedId;
	p->lockstepUser.playerIdChanged = _lockstepPlayerIdChanged;
	GBASIOLockstepDriverCreate(&p->driver, &p->lockstepUser);

	return true;
}

static void _spAttachLink(struct sp_manager* sp) {
	int n = sp->nPlayers;
	if (n < 2) {
		return;
	}
	GBASIOLockstepCoordinatorInit(&sp->coordinator);
	for (int i = 0; i < n; ++i) {
		GBASIOLockstepCoordinatorAttach(&sp->coordinator, &sp->players[i].driver);
	}
	sp->linkAttached = true;
	_spLog("[splitscreen] link attached: %d players on the virtual cable", n);
}

static bool _spFinishLoad(struct sp_manager* sp, const char* saveBase,
                          const struct sp_manager* outgoing) {
	/* Attach link first, then load saves + reset (upstream defers save wiring
	 * until after loadROM because the frontend copies into the buffer late;
	 * here the buffer is ours, so wiring it before reset is safe and simpler). */
	_spAttachLink(sp);
	for (int i = 0; i < sp->nPlayers; ++i) {
		struct sp_player* p = &sp->players[i];
		_spSeedSave(p, i, saveBase, outgoing);
		struct VFile* save = VFileFromMemory(p->saveData, p->saveSize);
		if (!save) {
			return false;
		}
		if (!p->core->loadSave(p->core, save)) {
			save->close(save);
			return false;
		}
		if (sp->linkAttached) {
			p->core->setPeripheral(p->core, mPERIPH_GBA_LINK_PORT, &p->driver);
		}
		p->core->reset(p->core);
		p->lastFrameCounter = p->core->frameCounter(p->core);
	}
	sp_update_audio_rates(sp);
	return true;
}

bool sp_load(struct sp_manager* sp, int nPlayers, const void* rom, size_t romSize,
             const char* saveBase, const struct sp_manager* outgoing) {
	if (nPlayers < 1 || nPlayers > SP_MAX_PLAYERS || !rom || !romSize) {
		return false;
	}
	sp->nPlayers = nPlayers;
	bool ok = true;
	for (int i = 0; i < nPlayers && ok; ++i) {
		ok = _spLoadOne(&sp->players[i], i, rom, romSize);
		if (!ok) {
			_spLog("[splitscreen] player %d failed to load", i);
		}
	}
	if (ok) {
		ok = _spFinishLoad(sp, saveBase, outgoing);
	}
	if (!ok) {
		sp_deinit(sp);
	}
	return ok;
}

void sp_accept(struct sp_manager* sp) {
	sp->saveAccepted = true;
	_spResetAudioPost();
}

void sp_deinit(struct sp_manager* sp) {
	for (int i = 0; i < sp->nPlayers; ++i) {
		struct sp_player* p = &sp->players[i];
		if (p->core) {
			mCoreConfigDeinit(&p->core->config);
			p->core->deinit(p->core);
		}
	}
	if (sp->linkAttached) {
		GBASIOLockstepCoordinatorDeinit(&sp->coordinator);
	}
	for (int i = 0; i < sp->nPlayers; ++i) {
		struct sp_player* p = &sp->players[i];
		if (p->videoBuf) {
			mappedMemoryFree(p->videoBuf, SP_VIDEO_W * SP_VIDEO_H * BYTES_PER_PIXEL);
		}
		if (p->snapshot) {
			mappedMemoryFree(p->snapshot, SP_VIDEO_W * SP_VIDEO_H * BYTES_PER_PIXEL);
		}
		if (p->saveData) {
			if (sp->saveAccepted && p->saveWritable && p->savePath[0]) {
				_spWriteSave(p, i);
			}
			mappedMemoryFree(p->saveData, p->saveSize);
		}
		if (p->romData) {
			mappedMemoryFree(p->romData, p->romSize);
		}
	}
	memset(sp, 0, sizeof(*sp));
}

void sp_set_fs_assist(struct sp_manager* sp, bool on) {
	if (sp->linkAttached) {
		/* Default OFF matches the desktop/web apps; the driver's own hard sync
		 * is the real fix (RETROARCH_CORE.md section 8). */
		GBASIOLockstepCoordinatorSetFSSuppressed(&sp->coordinator, !on);
		sp->fsSuppressed = !on;
	}
}

void sp_reset(struct sp_manager* sp) {
	sp->stallRun = 0;
	sp->stepCapRun = 0;
	for (int i = 0; i < sp->nPlayers; ++i) {
		sp->players[i].asleep = false;
	}
	/* The coordinator carries round state across a reset; tear the link layer
	 * down cleanly and re-attach (mirrors the app's mgs_reset_sio after state
	 * import). Drivers must be detached BEFORE the coordinator dies, or their
	 * stale lockstepIds point into a freed table on the next reset. */
	if (sp->linkAttached) {
		for (int i = 0; i < sp->nPlayers; ++i) {
			GBASIOLockstepCoordinatorDetach(&sp->coordinator, &sp->players[i].driver);
		}
		GBASIOLockstepCoordinatorDeinit(&sp->coordinator);
		GBASIOLockstepCoordinatorInit(&sp->coordinator);
		for (int i = 0; i < sp->nPlayers; ++i) {
			GBASIOLockstepCoordinatorAttach(&sp->coordinator, &sp->players[i].driver);
		}
		/* CoordinatorInit restores library defaults; re-apply the host's
		 * FS-assist policy so a reset can't silently re-enable the kick. */
		GBASIOLockstepCoordinatorSetFSSuppressed(&sp->coordinator, sp->fsSuppressed);
	}
	for (int i = 0; i < sp->nPlayers; ++i) {
		struct sp_player* p = &sp->players[i];
		p->core->reset(p->core);
		p->lastFrameCounter = p->core->frameCounter(p->core);
		p->audioRate = 0;
	}
	sp_update_audio_rates(sp);
	_spLog("[splitscreen] %d players reset", sp->nPlayers);
}

/* ---- Frame loop (port of the Rust cooperative stepping) ---- */

bool sp_run_frame(struct sp_manager* sp, void (*poll)(void),
                  uint32_t (*readKeys)(unsigned port)) {
	if (poll) {
		poll();
	}

	int n = sp->nPlayers;
	int32_t budget[SP_MAX_PLAYERS];
	int32_t frameCycles[SP_MAX_PLAYERS];
	bool anyCore = false;
	for (int i = 0; i < n; ++i) {
		struct sp_player* p = &sp->players[i];
		uint32_t keys = readKeys ? readKeys((unsigned) i) : 0;
		p->core->setKeys(p->core, keys);
		int32_t fc = p->core->frameCycles(p->core);
		if (fc <= 0) {
			fc = SP_FRAME_CYCLES_FALLBACK;
		}
		frameCycles[i] = fc;
		budget[i] = fc;
		anyCore = true;
	}
	(void) anyCore;

	bool progress = true;
	int32_t steps = 0;
	while (progress && steps < SP_MAX_STEPS) {
		progress = false;
		for (int i = 0; i < n; ++i) {
			struct sp_player* p = &sp->players[i];
			if (budget[i] <= 0 || p->asleep) {
				continue;
			}
			progress = true;
			int32_t before = mTimingCurrentTime(p->core->timing);
			p->core->runLoop(p->core);
			int32_t delta = mTimingCurrentTime(p->core->timing) - before;
			if (delta < 1) {
				delta = 1;
			}
			budget[i] -= delta;
			++steps;
			/* Frame complete? Snapshot the fully-drawn buffer before the
			 * ROM's vblank handler can clear it (tear-free composite source). */
			uint32_t fc = p->core->frameCounter(p->core);
			if (fc != p->lastFrameCounter) {
				p->lastFrameCounter = fc;
				memcpy(p->snapshot, p->videoBuf, SP_VIDEO_W * SP_VIDEO_H * BYTES_PER_PIXEL);
				++p->framesProduced;
			}
		}
	}
	if (steps >= SP_MAX_STEPS && progress) {
		sp->stallRun = 0;
		if (sp->stepCapRun < 60 && ++sp->stepCapRun == 60) {
			_spLog("STALL: %d players hit the %d-step frame cap for %u consecutive frames",
			       n, SP_MAX_STEPS, sp->stepCapRun);
		}
		return false;
	}
	sp->stepCapRun = 0;
	if (steps == 0) {
		/* Every player slept without stepping: the link layer deadlocked
		 * (all cores asleep waiting on a barrier that nothing will clear --
		 * a sleeping core cannot service its own event queue). Self-heal:
		 * after ~60 frozen frames (~1 s) clear the coordinator barrier and
		 * wake everyone so the games re-handshake; the games treat it like
		 * link static (see GBASIOLockstepCoordinatorRecover). */
		if (sp->stallRun < 90) {
			++sp->stallRun;
		}
		if (sp->stallRun == 30 && sp->linkAttached) {
			int asleep = 0;
			for (int i = 0; i < n; ++i) {
				asleep += sp->players[i].asleep;
			}
			_spLog("[splitscreen] STALL: 0 steps on all %d players for ~%d frames; asleep=%d, transferActive=%d, waiting=%u", n, sp->stallRun, asleep, sp->coordinator.transferActive, sp->coordinator.waiting);
		}
		if (sp->stallRun >= 60 && sp->linkAttached) {
			GBASIOLockstepCoordinatorRecover(&sp->coordinator);
			sp->stallRun = 0;
		}
	} else {
		sp->stallRun = 0;
	}
	return true;
}

/* ---- Video composition ---- */

/* Player color palette, ported from the app (src/styles.css): P1 red,
 * P2 blue, P3 green, P4 orange — outlines and P-number badges. */
const uint16_t spPlayerColors[SP_MAX_PLAYERS] = {
	0xF908, /* #ff4444 */
	0x445F, /* #4488ff */
	0x2D48, /* #2eaa44 */
	0xE443, /* #e08a1e */
};

static void _hLine(struct sp_video* vid, int x0, int x1, int y, uint16_t color) {
	if (y < 0 || y >= (int) vid->height) {
		return;
	}
	if (x0 < 0) {
		x0 = 0;
	}
	if (x1 >= (int) vid->width) {
		x1 = (int) vid->width - 1;
	}
	for (int x = x0; x <= x1; ++x) {
		vid->out[y * vid->width + x] = color;
	}
}

static void _vLine(struct sp_video* vid, int y0, int y1, int x, uint16_t color) {
	if (x < 0 || x >= (int) vid->width) {
		return;
	}
	if (y0 < 0) {
		y0 = 0;
	}
	if (y1 >= (int) vid->height) {
		y1 = (int) vid->height - 1;
	}
	for (int y = y0; y <= y1; ++y) {
		vid->out[y * vid->width + x] = color;
	}
}

static void _fillRect(struct sp_video* vid, int ox, int oy, int w, int h, uint16_t color) {
	for (int y = oy; y < oy + h; ++y) {
		_hLine(vid, ox, ox + w - 1, y, color);
	}
}

/* 3x5 glyphs (MSB = left column) for "P" and digits 1-4. */
static const uint8_t _glyphP[5] = { 0x7, 0x5, 0x7, 0x4, 0x4 };
/* Digits from Tom Thumb (same source as the boot-menu font), so the
 * badges match the menu and no glyph is hand-drawn. */
static const uint8_t _glyphDigits[4][5] = {
	{ 0x2, 0x6, 0x2, 0x2, 0x2 }, /* 1 */
	{ 0x6, 0x1, 0x2, 0x4, 0x7 }, /* 2 */
	{ 0x6, 0x1, 0x2, 0x1, 0x6 }, /* 3 */
	{ 0x5, 0x5, 0x7, 0x1, 0x1 }, /* 4 */
};

static void _drawPText(struct sp_video* vid, int ox, int oy, int player) {
	const uint8_t* glyphs[2] = { _glyphP, _glyphDigits[player & 3] };
	for (int gi = 0; gi < 2; ++gi) {
		for (int row = 0; row < 5; ++row) {
			for (int col = 0; col < 3; ++col) {
				if (glyphs[gi][row] & (0x4 >> col)) {
					int px = ox + gi * 4 + col;
					int py = oy + row;
					if (px >= 0 && px < (int) vid->width && py >= 0 && py < (int) vid->height) {
						vid->out[py * vid->width + px] = 0xFFFF;
					}
				}
			}
		}
	}
}

/* One player's screen decoration: colored inset outline (the app's
 * .screen-cell) plus a bottom-right "P<n>" badge on the player's color
 * (the app's .screen-tag). Drawn AFTER the pixels, so it survives every
 * layout at any scale. */
static void _drawOverlayCell(struct sp_video* vid, int player, int ox, int oy,
                             int w, int h, bool draw) {
	if (!draw || player < 0 || player >= SP_MAX_PLAYERS) {
		return;
	}
	const uint16_t color = spPlayerColors[player];
	for (int i = 0; i < SP_OUTLINE_PX; ++i) {
		int x0 = ox + i;
		int y0 = oy + i;
		int x1 = ox + w - 1 - i;
		int y1 = oy + h - 1 - i;
		if (x0 > x1 || y0 > y1) {
			break;
		}
		_hLine(vid, x0, x1, y0, color);
		_hLine(vid, x0, x1, y1, color);
		_vLine(vid, y0, y1, x0, color);
		_vLine(vid, y0, y1, x1, color);
	}
	int bw = SP_TAG_W;
	int bh = SP_TAG_H;
	int bx = ox + w - bw - 1;
	int by = oy + h - bh - 1;
	if (bx < ox + SP_OUTLINE_PX) {
		bx = ox + SP_OUTLINE_PX;
	}
	if (by < oy + SP_OUTLINE_PX) {
		by = oy + SP_OUTLINE_PX;
	}
	_fillRect(vid, bx, by, bw, bh, color);
	_drawPText(vid, bx + (bw - 7) / 2, by + (bh - 5) / 2, player);
}

static void _blitRow(mColor* dst, const mColor* src, int w) {
	memcpy(dst, src, w * BYTES_PER_PIXEL);
}

/* Blit a snapshot at half scale (nearest 2x2 downsample), used by overlay
 * PiPs and narrow speaker-strip cells. Clips against the WxH output. */
static void _blitHalf(struct sp_video* vid, const mColor* snap, int ox, int oy) {
	const int W = (int) vid->width;
	const int H = (int) vid->height;
	for (int y = 0; y < SP_VIDEO_H; y += 2) {
		int dy = oy + y / 2;
		if (dy >= H) {
			break;
		}
		if (dy < 0) {
			continue;
		}
		mColor* dstRow = vid->out + dy * W;
		const mColor* srcRow = snap + y * SP_VIDEO_W;
		for (int x = 0; x < SP_VIDEO_W; x += 2) {
			int dx = ox + x / 2;
			if (dx >= 0 && dx < W) {
				dstRow[dx] = srcRow[x];
			}
		}
	}
}

/* Blit one player's snapshot at integer scale `scale` with top-left (ox, oy);
 * clips against the WxH output. Grid uses scale 1; the focused views use 2. */
static void _blitScaled(struct sp_video* vid, const mColor* snap, int ox, int oy, int scale) {
	const int W = (int) vid->width;
	const int H = (int) vid->height;
	const int sw = SP_VIDEO_W * scale;
	const int sh = SP_VIDEO_H * scale;
	if (ox >= W || oy >= H || ox + sw <= 0 || oy + sh <= 0) {
		return;
	}
	for (int y = 0; y < sh; ++y) {
		int dy = oy + y;
		if (dy < 0 || dy >= H) {
			continue;
		}
		const mColor* srcRow = snap + (y / scale) * SP_VIDEO_W;
		mColor* dstRow = vid->out + dy * W;
		for (int x = 0; x < sw; ++x) {
			int dx = ox + x;
			if (dx < 0 || dx >= W) {
				continue;
			}
			dstRow[dx] = srcRow[x / scale];
		}
	}
}

void sp_composite(struct sp_manager* sp, struct sp_video* vid, bool overlays) {
	const int W = (int) vid->width;
	const int H = (int) vid->height;
	memset(vid->out, 0, vid->outSize);
	int n = sp->nPlayers;

	/* Clamp the focused player into range; grid layouts ignore it. */
	int f = vid->focused;
	if (f < 0 || f >= n) {
		f = 0;
	}

	enum spLayout layout = vid->layout;
	if (layout == SP_LAYOUT_FOCUS) {
		/* App's focus view: the focused player alone, 2x. */
		_blitScaled(vid, sp->players[f].snapshot, 0, 0, 2);
		_drawOverlayCell(vid, f, 0, 0, SP_VIDEO_W * 2, SP_VIDEO_H * 2, overlays);
		return;
	}
	if (layout == SP_LAYOUT_SPEAKER) {
		/* App's speaker view: focused 2x centered on top, remaining players
		 * in a 1x strip beneath. */
		int bigX = (W - SP_VIDEO_W * 2) / 2;
		_blitScaled(vid, sp->players[f].snapshot, bigX, 0, 2);
		_drawOverlayCell(vid, f, bigX, 0, SP_VIDEO_W * 2, SP_VIDEO_H * 2, overlays);
		int rest = n - 1;
		if (rest > 0) {
			int stripY = SP_VIDEO_H * 2;
			int stripH = H - stripY;
			int step = W / rest; /* equal cells across the full width */
			/* Cells narrower than a full screen drop to half scale so the
			 * strip never overlaps (4P: three 160px cells). */
			int half = step < SP_VIDEO_W;
			int dw = half ? SP_VIDEO_W / 2 : SP_VIDEO_W;
			int dh = half ? SP_VIDEO_H / 2 : SP_VIDEO_H;
			int ox = (W - step * rest) / 2; /* center the group of cells */
			int cy = stripY + (stripH - dh) / 2;
			if (cy < stripY) {
				cy = stripY;
			}
			int idx = 0;
			for (int i = 0; i < n; ++i) {
				if (i == f) {
					continue;
				}
				int cx = ox + step * idx + (step - dw) / 2;
				if (half) {
					_blitHalf(vid, sp->players[i].snapshot, cx, cy);
				} else {
					_blitScaled(vid, sp->players[i].snapshot, cx, cy, 1);
				}
				_drawOverlayCell(vid, i, cx, cy, dw, dh, overlays);
				++idx;
			}
		}
		return;
	}
	if (layout == SP_LAYOUT_OVERLAY) {
		/* App's overlay view: focused 2x fills the frame, others as small
		 * (half-scale) PiPs along the right edge. */
		_blitScaled(vid, sp->players[f].snapshot, 0, 0, 2);
		_drawOverlayCell(vid, f, 0, 0, SP_VIDEO_W * 2, SP_VIDEO_H * 2, overlays);
		const int pipW = SP_VIDEO_W / 2;
		int idx = 0;
		for (int i = 0; i < n; ++i) {
			if (i == f) {
				continue;
			}
			int py = idx * (SP_VIDEO_H / 2);
			_blitHalf(vid, sp->players[i].snapshot, W - pipW, py);
			_drawOverlayCell(vid, i, W - pipW, py, pipW, SP_VIDEO_H / 2, overlays);
			++idx;
		}
		return;
	}

	/* Grid layouts (2x1 / 1x2 / 2x2 / auto). */
	int cols, rows;
	switch (layout) {
	case SP_LAYOUT_2X1:
		cols = 2;
		rows = 1;
		break;
	case SP_LAYOUT_1X2:
		cols = 1;
		rows = 2;
		break;
	case SP_LAYOUT_2X2:
		cols = 2;
		rows = 2;
		break;
	case SP_LAYOUT_AUTO:
	default:
		if (n <= 2) {
			cols = 2;
			rows = 1;
		} else {
			cols = 2;
			rows = 2;
		}
		break;
	}
	if (cols * rows < n) {
		/* Requested layout can't hold the players: fall back to quadrant. */
		cols = 2;
		rows = 2;
	}
	int cellW = W / cols;
	int cellH = H / rows;

	for (int i = 0; i < n; ++i) {
		struct sp_player* p = &sp->players[i];
		int col = i % cols;
		int row = i / cols;
		int ox = col * cellW + (cellW - SP_VIDEO_W) / 2;
		int oy = row * cellH + (cellH - SP_VIDEO_H) / 2;
		if (ox < 0) {
			ox = 0;
		}
		if (oy < 0) {
			oy = 0;
		}
		for (int y = 0; y < SP_VIDEO_H; ++y) {
			int dy = oy + y;
			if (dy >= H) {
				break;
			}
			int dx = ox;
			if (dx + SP_VIDEO_W > W) {
				/* Would overflow: clamp the source columns. */
				int visible = W - dx;
				if (visible <= 0) {
					break;
				}
				_blitRow(vid->out + dy * W + dx, p->snapshot + y * SP_VIDEO_W, visible);
				continue;
			}
			_blitRow(vid->out + dy * W + dx, p->snapshot + y * SP_VIDEO_W, SP_VIDEO_W);
		}
		_drawOverlayCell(vid, i, ox, oy, SP_VIDEO_W, SP_VIDEO_H, overlays);
	}
}

/* ---- Audio ---- */

/* ---- Audio ---- */

#define SP_AUDIO_EMA_ALPHA (1.0f / 180.0f) /* upstream: ~3 s leaky average */

/* Per-frame drain scratch: 2048 frames covers the 65536 Hz SOUNDBIAS case
 * (1097.2 frames/frame) with headroom. */
static int16_t scratch[SP_MAX_PLAYERS][SP_AUDIO_MAX_FRAMES * 2];

/* Single-pole low-pass (6 dB/octave), ported verbatim from upstream mGBA's
 * libretro core ("mgba_audio_low_pass_filter"): tames GBA speaker harshness. */
static int32_t sLowPassLPrev, sLowPassRPrev;
#define SP_LOWPASS_RANGE_DEFAULT ((60 * 0x10000) / 100)
static void _spLowPass(int16_t* buffer, size_t frames) {
	int32_t l = sLowPassLPrev;
	int32_t r = sLowPassRPrev;
	const int32_t factorA = SP_LOWPASS_RANGE_DEFAULT;
	const int32_t factorB = 0x10000 - factorA;
	for (size_t s = 0; s < frames; ++s) {
		int16_t* out = &buffer[s * 2];
		l = (l * factorA) + (out[0] * factorB);
		r = (r * factorA) + (out[1] * factorB);
		l >>= 16;
		r >>= 16;
		out[0] = (int16_t) l;
		out[1] = (int16_t) r;
	}
	sLowPassLPrev = l;
	sLowPassRPrev = r;
}

void _spResetAudioPost(void) {
	sLowPassLPrev = 0;
	sLowPassRPrev = 0;
}

/* Soft-knee limiter: linear below the knee, asymptotic above it. Replaces
 * the old hard clamp that made loud 2-4 player mixes "tear". */
static int16_t _softLimit(int32_t x) {
	const int32_t knee = 24576;
	if (x > -knee && x < knee) {
		return (int16_t) x;
	}
	int32_t a = x >= 0 ? x : -x;
	int32_t y = knee + ((a - knee) * knee) / a;
	if (y > 32767) {
		y = 32767;
	}
	return (int16_t) (x >= 0 ? y : -y);
}

size_t sp_audio(struct sp_manager* sp, enum spAudio source, int16_t* out, size_t outFrames) {
	int n = sp->nPlayers;
	/* Read every player first: mAudioBufferRead consumes, so all players must
	 * drain every frame regardless of the audio option (otherwise a player's
	 * buffer fills and the emulator blocks). Drain amount is an upstream-style
	 * leaky average of actual production: locked to the production rate (no
	 * drift, no backlog) while smoothing batch jitter. */
	size_t got[SP_MAX_PLAYERS];
	size_t produced = 0;
	for (int i = 0; i < n; ++i) {
		struct sp_player* p = &sp->players[i];
		size_t avail = mAudioBufferAvailable(p->audio);
		if (!avail) {
			got[i] = 0;
			continue;
		}
		float ema = sp->audioEma[i] > 0.0f ? sp->audioEma[i] : (float) avail;
		ema = SP_AUDIO_EMA_ALPHA * (float) avail + (1.0f - SP_AUDIO_EMA_ALPHA) * ema;
		sp->audioEma[i] = ema;
		size_t toRead = (size_t) ema;
		if (toRead > SP_AUDIO_MAX_FRAMES) {
			toRead = SP_AUDIO_MAX_FRAMES;
		}
		if (toRead > outFrames) {
			toRead = outFrames;
		}
		got[i] = mAudioBufferRead(p->audio, scratch[i], toRead);
		if (got[i] > produced) {
			produced = got[i];
		}
	}
	if (!produced) {
		return 0;
	}

	if (source >= SP_AUDIO_MIX) {
		/* Mix across all players. */
		for (size_t s = 0; s < produced; ++s) {
			int32_t left = 0, right = 0;
			for (int i = 0; i < n; ++i) {
				if (got[i] <= s) {
					continue;
				}
				left += scratch[i][s * 2];
				right += scratch[i][s * 2 + 1];
			}
			if (sp->limiter) {
				out[s * 2] = _softLimit(left);
				out[s * 2 + 1] = _softLimit(right);
			} else {
				/* Saturate to int16. */
				if (left > 0x7FFF) left = 0x7FFF;
				if (left < -0x8000) left = -0x8000;
				if (right > 0x7FFF) right = 0x7FFF;
				if (right < -0x8000) right = -0x8000;
				out[s * 2] = (int16_t) left;
				out[s * 2 + 1] = (int16_t) right;
			}
		}
	} else {
		int pick = (int) source;
		if (pick >= n) {
			pick = 0;
		}
		for (size_t s = 0; s < produced; ++s) {
			if (got[pick] <= s) {
				out[s * 2] = out[s * 2 + 1] = 0;
				continue;
			}
			if (sp->limiter) {
				out[s * 2] = _softLimit(scratch[pick][s * 2]);
				out[s * 2 + 1] = _softLimit(scratch[pick][s * 2 + 1]);
			} else {
				out[s * 2] = scratch[pick][s * 2];
				out[s * 2 + 1] = scratch[pick][s * 2 + 1];
			}
		}
	}
	if (sp->lowPass) {
		_spLowPass(out, produced);
	}
	return produced;
}

/* ---- Save states ---- */

/* SPST v1 uses native-order u32 fields: magic, version, player count,
 * then one length per player, the raw mGBA slices, and optional padding. */
#define SP_STATE_MAGIC 0x54535053u
#define SP_STATE_VERSION 1
#define SP_STATE_FLAGS (SAVESTATE_SAVEDATA | SAVESTATE_RTC)
#define SP_STATE_HEADER_WORDS 3
#define SP_EXTDATA_HEADER_SIZE (2 * sizeof(uint32_t) + sizeof(uint64_t))
/* The private wire format in gba/sio/lockstep.c has a fixed-size assertion. */
#define SP_LOCKSTEP_STATE_SIZE 0x1F0

struct sp_state_slice {
	const uint8_t* data;
	size_t size;
};

static size_t _spStateHeaderSize(int nPlayers) {
	return (SP_STATE_HEADER_WORDS + (size_t) nPlayers) * sizeof(uint32_t);
}

size_t sp_serialize_size(int nPlayers) {
	if (nPlayers < 2 || nPlayers > SP_MAX_PLAYERS) {
		return 0;
	}
	/* mCoreSaveStateNamed emits savedata, generic RTC (no custom source),
	 * and lockstep state with its driver ID. The software renderer emits
	 * no payload and these flags omit metadata, cheats and screenshots.
	 * The extdata table includes one terminating entry. */
	const size_t sliceCapacity = sizeof(struct GBASerializedState) + GBA_SIZE_FLASH1M
	    + sizeof(struct mRTCGenericState) + sizeof(uint32_t) + SP_LOCKSTEP_STATE_SIZE
	    + 4 * SP_EXTDATA_HEADER_SIZE;
	return _spStateHeaderSize(nPlayers) + (size_t) nPlayers * sliceCapacity;
}

/* Walk the raw mGBA extdata table. With extdata == NULL, validate the
 * entire table without allocating or touching a core. */
static bool _spStateExtdata(const struct sp_state_slice* slice, struct mStateExtdata* extdata) {
	size_t offset = sizeof(struct GBASerializedState);
	if (slice->size == offset) {
		return true; /* No extdata. */
	}
	size_t firstPayload = slice->size;
	while (firstPayload - offset >= SP_EXTDATA_HEADER_SIZE) {
		uint32_t rawTag, rawLength, tag, length;
		uint64_t rawPos, pos;
		/* The SPST slice itself need not be aligned. */
		memcpy(&rawTag, slice->data + offset, sizeof(rawTag));
		memcpy(&rawLength, slice->data + offset + sizeof(rawTag), sizeof(rawLength));
		memcpy(&rawPos, slice->data + offset + sizeof(rawTag) + sizeof(rawLength), sizeof(rawPos));
		LOAD_32LE(tag, 0, &rawTag);
		LOAD_32LE(length, 0, &rawLength);
		LOAD_64LE(pos, 0, &rawPos);
		offset += SP_EXTDATA_HEADER_SIZE;
		if (tag == EXTDATA_NONE) {
			return true;
		}
		if (!length || length > INT32_MAX || pos < offset || pos > slice->size ||
		    length > slice->size - pos ||
		    (tag == EXTDATA_SAVEDATA && length > GBA_SIZE_FLASH1M)) {
			return false;
		}
		if (pos < firstPayload) {
			firstPayload = (size_t) pos;
		}
		if (extdata && tag < EXTDATA_MAX) {
			struct mStateExtdataItem item = { .size = (int32_t) length, .data = malloc(length), .clean = free };
			if (!item.data) {
				return false;
			}
			memcpy(item.data, slice->data + (size_t) pos, length);
			mStateExtdataPut(extdata, tag, &item);
		}
	}
	return false;
}

static int _spParseState(const void* data, size_t size, struct sp_state_slice slices[SP_MAX_PLAYERS]) {
	uint32_t header[SP_STATE_HEADER_WORDS];
	if (!data || size < sizeof(header)) {
		return 0;
	}
	memcpy(header, data, sizeof(header));
	if (header[0] != SP_STATE_MAGIC || header[1] != SP_STATE_VERSION ||
	    header[2] < 2 || header[2] > SP_MAX_PLAYERS) {
		return 0;
	}
	int nPlayers = (int) header[2];
	size_t offset = _spStateHeaderSize(nPlayers);
	if (offset > size) {
		return 0;
	}
	const uint8_t* bytes = data;
	for (int i = 0; i < nPlayers; ++i) {
		uint32_t len;
		memcpy(&len, bytes + sizeof(header) + (size_t) i * sizeof(len), sizeof(len));
		if (len < sizeof(struct GBASerializedState) || len > size - offset) {
			return 0;
		}
		slices[i].data = bytes + offset;
		slices[i].size = len;
		if (!_spStateExtdata(&slices[i], NULL)) {
			return 0;
		}
		offset += len;
	}
	return nPlayers;
}

int sp_state_player_count(const void* data, size_t size) {
	struct sp_state_slice slices[SP_MAX_PLAYERS];
	return _spParseState(data, size, slices);
}

bool sp_serialize(struct sp_manager* sp, void* data, size_t size) {
	size_t offset = _spStateHeaderSize(sp->nPlayers);
	if (!data || size < offset) {
		return false;
	}
	uint32_t header[] = { SP_STATE_MAGIC, SP_STATE_VERSION, (uint32_t) sp->nPlayers };
	uint8_t* bytes = data;
	memcpy(bytes, header, sizeof(header));
	for (int i = 0; i < sp->nPlayers; ++i) {
		struct VFile* vfm = VFileMemChunk(NULL, 0);
		if (!vfm) {
			return false;
		}
		bool saved = mCoreSaveStateNamed(sp->players[i].core, vfm, SP_STATE_FLAGS);
		ssize_t n = saved ? vfm->size(vfm) : 0;
		bool ok = n > 0 && (uint64_t) n <= UINT32_MAX && (size_t) n <= size - offset &&
		    vfm->seek(vfm, 0, SEEK_SET) == 0 && vfm->read(vfm, bytes + offset, n) == n;
		vfm->close(vfm);
		if (!ok) {
			_spLog("serialize: player %d failed to write state (%zd bytes, %zu available)", i + 1, n, size - offset);
			return false;
		}
		struct sp_state_slice slice = { bytes + offset, (size_t) n };
		if (!_spStateExtdata(&slice, NULL)) {
			return false;
		}
		uint32_t len = (uint32_t) n;
		memcpy(bytes + sizeof(header) + (size_t) i * sizeof(len), &len, sizeof(len));
		offset += len;
	}
	memset(bytes + offset, 0, size - offset);
	return true;
}

static bool _spRestorePlayer(struct mCore* core, const struct sp_state_slice* slice,
                             struct GBASerializedState* state) {
	struct mStateExtdata extdata;
	mStateExtdataInit(&extdata);
	memcpy(state, slice->data, sizeof(*state));
	/* The upstream named loader ignores errors from extra-state (including
	 * the link driver), battery restore and RTC. Propagate those failures. */
	bool ok = _spStateExtdata(slice, &extdata) && core->loadState(core, state) &&
	    core->loadExtraState(core, &extdata);
	struct mStateExtdataItem item;
	if (ok && mStateExtdataGet(&extdata, EXTDATA_SAVEDATA, &item) && item.data) {
		ok = core->savedataRestore(core, item.data, item.size, SP_STATE_FLAGS & SAVESTATE_SAVEDATA);
	}
	if (ok && (SP_STATE_FLAGS & SAVESTATE_RTC) && core->rtc.d.deserialize &&
	    mStateExtdataGet(&extdata, EXTDATA_RTC, &item) && item.data) {
		ok = core->rtc.d.deserialize(&core->rtc.d, &item);
	}
	mStateExtdataDeinit(&extdata);
	return ok;
}

bool sp_unserialize(struct sp_manager* sp, const void* data, size_t size) {
	struct sp_state_slice slices[SP_MAX_PLAYERS];
	int count = _spParseState(data, size, slices);
	if (!count || count != sp->nPlayers) {
		return false;
	}
	struct GBASerializedState* state = malloc(sizeof(*state));
	if (!state) {
		return false;
	}
	for (int i = 0; i < count; ++i) {
		if (!_spRestorePlayer(sp->players[i].core, &slices[i], state)) {
			_spLog("unserialize: player %d failed to restore", i + 1);
			free(state);
			return false;
		}
	}
	free(state);

	/* Player 1's link state has already restored the shared coordinator. */
	sp->stallRun = 0;
	sp->stepCapRun = 0;
	for (int i = 0; i < count; ++i) {
		struct sp_player* p = &sp->players[i];
		p->lastFrameCounter = p->core->frameCounter(p->core);
		p->audioRate = 0;
		mAudioBufferClear(p->audio);
	}
	sp_update_audio_rates(sp);
	return true;
}

/* ---- Memory interface ---- */

void* sp_memory_data(struct sp_manager* sp, unsigned id) {
	if (id == RETRO_MEMORY_SAVE_RAM) {
		return sp->players[0].saveData;
	}
	/* TGB Dual convention: RETRO_MEMORY_GAMEBOY_1_SRAM + (n-1) — these ids are
	 * frontend-defined subsystem memory types declared in the manifest; the
	 * core maps them to players 1..3. */
	if (id >= 0x100 && id < 0x100 + SP_MAX_PLAYERS - 1) {
		return sp->players[id - 0x100 + 1].saveData;
	}
	return NULL;
}

size_t sp_memory_size(struct sp_manager* sp, unsigned id) {
	if (id == RETRO_MEMORY_SAVE_RAM) {
		return sp->players[0].saveSize;
	}
	if (id >= 0x100 && id < 0x100 + SP_MAX_PLAYERS - 1) {
		return sp->players[id - 0x100 + 1].saveSize;
	}
	return 0;
}
