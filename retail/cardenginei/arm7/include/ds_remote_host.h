// SPDX-License-Identifier: GPL-3.0-or-later
// Loads the WiFi core of ds-remote-input, connects after the start of the game and merges the received buttons.
// Part of cardengine.c because it needs its SD card state.
#include "ds_remote.h"

// Extra RAM of the 3DS. dev_CACHE_ADRESS_SIZE is small enough for the ROM cache to end before this.
#define DSR_CORE_ADDR      REMOTE_INPUT_LOCATION
#define DSR_CORE_END       (REMOTE_INPUT_LOCATION + REMOTE_INPUT_SIZE)
#define DSR_FILE_MAGIC     0x46525344 // "DSRF"
#define DSR_LOG_MAGIC      0x4C525344 // "DSRL"
#define DSR_LOG_SIZE       2048
#define DSR_START_FRAME    300 // The game has finished its startup checks by then.
#define DSR_CONNECT_LINES  200 // Of 263. The rest is for the game.
#define DSR_CONNECT_FRAMES 900
#define DSR_RECONNECT_TRIES 10 // Takes about 7 minutes because the core waits longer after each one.
#define DSR_KEY_LINES      20  // Only used if many packets are waiting.
#define DSR_KEY_LAST_LINE  165 // So we never run in the VBlank. The game updates its graphics there.
#define DSR_VBLANK_LINES   6   // If the game doesn't read its buttons often enough.

typedef struct {
	u32 magic;
	u32 coreSize;
	u32 firmwareSize;
	u32 unused;
} DsrFileHeader; // Followed by the core and the firmware.

enum { DSR_WAITING, DSR_RUNNING, DSR_OFF, DSR_CONNECTING };

static u8 dsrState = DSR_WAITING;
static u8 dsrLogsWritten = 0;
static u32 dsrFrame = 0;
static u32 dsrError = 0;
static u32 dsrNetworks = 0;
static u32 dsrKeyCalls = 0;
static u32 dsrConnectFrames = 0;
static bool dsrWorked = false;
static u32 dsrLostFailures = 0; // Value of the core's counter when the connection was lost.
static u32 dsrLastRun = 0;
static u32 dsrVBlankRuns = 0;
static aFile dsrLogFile;

#include "ds_remote_wl.h"
#include "ds_remote_keys.h"
#include "ds_remote_touch.h"

#define DSR_TWICE_FRAMES   120
#define DSR_MENU_LINES     100 // The game is paused so there is more time than usual.
#define DSR_MENU_DELAY     30  // Frames. So pressing HOME twice by accident doesn't leave the game.

enum { DSR_EXIT_NONE, DSR_EXIT_HOME, DSR_EXIT_POWER };

typedef struct {
	u32 count;
	u32 frame; // Of the last press.
} DsrButton;

static DsrButton dsrHome;
static u32 dsrPowerCount = 0;
static u32 dsrPowerFrame = 0; // When we asked to turn off the console. 0: Not.
static u8 dsrExit = DSR_EXIT_NONE;
static bool dsrMenuWanted = false;

static inline void rebootConsole(void);

#define dsrHeader ((const DsrHeader*)DSR_CORE_ADDR)

static u8 dsrSpi(const u8 val) {
	REG_SPIDATA = val;
	while (REG_SPICNT & SPI_BUSY);
	return REG_SPIDATA;
}

static void dsrReadNvram(u32 addr, u8* dst, u32 size) {
	REG_SPICNT = BIT(15) | BIT(11) | BIT(8); // Enable, hold chip select, firmware chip, 4 MHz.
	dsrSpi(3);
	dsrSpi(addr >> 16);
	dsrSpi(addr >> 8);
	dsrSpi(addr);
	while (size-- > 1) *dst++ = dsrSpi(0);
	REG_SPICNT = BIT(15) | BIT(8);
	*dst = dsrSpi(0);
}

// Network settings of the console. 3 slots with the name and the finished WPA2 key.
static void dsrLoadNetworks(DsrShared* shared) {
	const u16 spiBak = REG_SPICNT;

	dsrReadNvram(0x36, dsrMac, 6);

	u8 offset[2];
	dsrReadNvram(0x20, offset, 2);
	const u32 settings = (offset[0] | offset[1] << 8) * 8;

	for (int i = 0; i < DSR_MAX_NETWORKS; i++) {
		// Behind the place for the core's data, which isn't in use yet.
		u8* slot = (u8*)DSR_CORE_END - 0x200;
		dsrReadNvram(settings - 0x400 - (3 - i) * 0x200, slot, 0x200);

		const u32 ssidSize = *(u16*)(slot + 0xE8);
		if (slot[0xE7] != 0xFF && ssidSize > 0 && ssidSize <= 32 && (slot[0x181] == 5 || slot[0x181] == 7)
		&& swiCRC16(0, slot, 0xFE) == *(u16*)(slot + 0xFE) && swiCRC16(0, slot + 0x100, 0xFE) == *(u16*)(slot + 0x1FE)) {
			tonccpy(shared->networks[i].ssid, slot + 0x40, 32);
			tonccpy(shared->networks[i].pmk, slot + 0x100, 32);
			shared->networks[i].ssidSize = ssidSize;
			dsrNetworks |= BIT(i);
		}
		toncset(slot, 0, 0x200);
	}

	REG_SPICNT = spiBak;
}

static void dsrMakeRandom(DsrShared* shared) {
	// The core hashes this. It only has to be different each time.
	u32 val = 0x811C9DC5;
	for (int i = 0; i < 16; i++) {
		val = (val ^ ((u32*)((valueBits & isSdk5) ? 0x02FFFC00 : 0x027FFC00))[i]) * 0x01000193; // Boot info.
		val = (val ^ ((u32*)((valueBits & isSdk5) ? 0x02FFFDE8 : 0x027FFDE8))[i & 1]) * 0x01000193; // Start time.
		val = (val ^ REG_VCOUNT ^ TIMER_DATA(i & 3) << 16) * 0x01000193;
		for (int j = 0; j < 64; j++) val = (val ^ ((u32*)ndsHeader->arm7destination)[i * 64 + j]) * 0x01000193;
		shared->random[i] = val;
	}
}

static bool dsrLoad(void) {
	aFile file;
	DsrFileHeader header;
	// Luma3DS creates this file if InputRedirection is off.
	getBootFileCluster(&file, "DSREMOTE.OFF", false);
	const bool off = file.firstCluster != CLUSTER_FREE;
	getBootFileCluster(&file, "DSREMOTE.BIN", false);
	if (off || file.firstCluster == CLUSTER_FREE) {
		dsrError = 1;
		return false;
	}
	fileRead((char*)&header, &file, 0, sizeof(header));
	if (header.magic != DSR_FILE_MAGIC || header.coreSize > 0x10000 || header.firmwareSize > 0x8000) {
		dsrError = 2;
		return false;
	}

	fileRead((char*)DSR_CORE_ADDR, &file, sizeof(header), header.coreSize);
	if (dsrHeader->magic != DSR_MAGIC || dsrHeader->startAddr != DSR_CORE_ADDR
	 || dsrHeader->endAddr + header.firmwareSize > DSR_CORE_END - 0x200) {
		dsrError = 3;
		return false;
	}
	toncset((u8*)DSR_CORE_ADDR + header.coreSize, 0, dsrHeader->endAddr - DSR_CORE_ADDR - header.coreSize);
	fileRead((char*)dsrHeader->endAddr, &file, sizeof(header) + header.coreSize, header.firmwareSize);

	DsrShared* shared = dsrHeader->shared;
	shared->firmware     = (const u8*)dsrHeader->endAddr;
	shared->firmwareSize = header.firmwareSize;
	dsrMakeRandom(shared);
	dsrLoadNetworks(shared);
	return true;
}

// Only the status for debugging. No network names or keys.
static void dsrWriteLog(void) {
	if (dsrLogFile.firstCluster == CLUSTER_FREE) return;

	const u32 offset = __builtin_offsetof(DsrShared, stop);
	u32 size = (dsrError != 0 && dsrError != 4) ? 0 : sizeof(DsrShared) - offset;
	if (size > DSR_LOG_SIZE - 288) size = DSR_LOG_SIZE - 288;
	u32 info[8] = {DSR_LOG_MAGIC, dsrFrame, dsrState, dsrError, dsrNetworks, dsrKeyCalls, dsrVBlankRuns, size};
	const u32 pos = dsrLogsWritten * DSR_LOG_SIZE;
	fileWrite((char*)info, &dsrLogFile, pos, 32);
	if (size > 0) fileWrite((char*)dsrHeader->shared + offset, &dsrLogFile, pos + 32, size);
	fileWrite((char*)&dsrWl, &dsrLogFile, pos + DSR_LOG_SIZE - 256, sizeof(dsrWl));
	fileWrite((char*)&dsrKeys, &dsrLogFile, pos + DSR_LOG_SIZE - 128, sizeof(dsrKeys));
	fileWrite((char*)&dsrTp, &dsrLogFile, pos + DSR_LOG_SIZE - 64, sizeof(dsrTp));
	dsrLogsWritten++;
}

// Does the game or nds-bootstrap need our memory?
static bool dsrMemoryUsed(void) {
	if (consoleModel < 2) return true; // Only the 3DS has it.

	// Small games are completely in RAM. The bootloader leaves our memory free, but better make sure.
	for (u32 i = 0; i < romMapLines; i++) {
		if (romMap[i][1] < DSR_CORE_END && romMap[i][2] > DSR_CORE_ADDR) return true;
	}
	if (valueBits & ROMinRAM) return false; // There is no ROM cache.

	// The start address of each block of the ROM cache. Which table is used depends on the game.
	for (int i = 0; i < 0x2000 / 4; i++) {
		const u32 addr1 = ((u32*)CACHE_ADDRESS_TABLE_LOCATION)[i];
		const u32 addr2 = ((u32*)CACHE_ADDRESS_TABLE_LOCATION2)[i];
		if ((addr1 > DSR_CORE_ADDR - 0x10000 && addr1 < DSR_CORE_END) || (addr2 > DSR_CORE_ADDR - 0x10000 && addr2 < DSR_CORE_END)) return true;
	}
	return false;
}

static void dsrStart(void) {
	driveInitialize();
	getBootFileCluster(&dsrLogFile, "DSREMOTE.LOG", false);

	if (dsrMemoryUsed()) {
		dsrError = 5;
		dsrState = DSR_OFF;
		return;
	}
	if (!dsrLoad()) {
		dsrState = DSR_OFF;
		return;
	}

	// Before the core switches off the radio of the DS.
	dsrWlPatch();
	dsrTpPatch();
	dsrState = DSR_CONNECTING;
}

// The key exchange needs most of each frame. Never stop the game completely: Pokemon Diamond shows an error if the ARM7
// doesn't answer for 4 seconds. While the core waits for its next try it returns immediately.
static void dsrConnect(void) {
	const DsrShared* shared = dsrHeader->shared;
	dsrHeader->run(DSR_CONNECT_LINES);
	if (shared->connected) {
		// Replace the last log so it shows why the connection was lost.
		if (dsrWorked && dsrLogsWritten > 2) dsrLogsWritten = 2;
		dsrWorked = true;
		dsrState = DSR_RUNNING;
		dsrLastRun = dsrFrame;
	} else if (dsrWorked) {
		if (shared->failures - dsrLostFailures >= DSR_RECONNECT_TRIES) {
			if (dsrLogsWritten > 2) dsrLogsWritten = 2;
			dsrError = 4;
			dsrState = DSR_OFF;
		}
	} else if (++dsrConnectFrames >= DSR_CONNECT_FRAMES || shared->failures >= 2) {
		dsrError = 4;
		dsrState = DSR_OFF;
	}
}

// Nothing else may be using the SD card.
static bool dsrCanUseSd(void) {
	return !readOngoing && sharedAddr[3] == 0 && tryLockMutex(&saveMutex);
}

static void dsrRun(const u32 lines) {
	const u32 frames = dsrFrame - dsrLastRun;
	dsrLastRun = dsrFrame;
	dsrHeader->run(DSR_RUN(frames, lines));
}

// True if the button was pressed twice in a short time. There is no dialog for HOME, so a single press must not lose the progress.
static bool dsrPressedTwice(DsrButton* button, const u32 count) {
	if (count == button->count) return false;
	const bool twice = count - button->count > 1 || (button->count > 0 && dsrFrame - button->frame <= DSR_TWICE_FRAMES);
	button->count = count;
	button->frame = dsrFrame;
	return twice;
}

static void dsrLeaveGame(void) {
	if (dsrExit == DSR_EXIT_POWER) {
		// The 3DS asks first. The game must continue if the answer is no.
		dsrExit = DSR_EXIT_NONE;
		dsrPowerFrame = dsrFrame;
		writePowerManagement(PM_CONTROL_REG, readPowerManagement(PM_CONTROL_REG) | PM_SYSTEM_PWR);
		return;
	}

	REG_MASTER_VOLUME = 0;
	enterCriticalSection();
	// Without a title to start here the console returns to the HOME Menu.
	if (*(vu32*)0x02000300 == 0x434E4C54) *(vu32*)0x02000300 = 0; // 'TLNC'
	rebootConsole();
	while (1);
}

static bool dsrSpiBusy(void) {
	return (REG_SPICNT & (SPI_BUSY | BIT(11))) != 0;
}

static void dsrCheckPower(const u32 count) {
	if (count != dsrPowerCount && dsrPowerFrame == 0) dsrExit = DSR_EXIT_POWER;
	dsrPowerCount = count;
}

// Still running, so don't keep asking.
static void dsrEndPowerOff(void) {
	if (dsrPowerFrame == 0 || dsrFrame - dsrPowerFrame < 10 || dsrSpiBusy()) return;
	writePowerManagement(PM_CONTROL_REG, readPowerManagement(PM_CONTROL_REG) & ~PM_SYSTEM_PWR);
	dsrPowerFrame = 0;
}

// Nobody answers the HOME Menu dialog of the 3DS while it's open because it also stops us. So HOME opens the in-game menu.
// Without that menu it must be pressed twice.
static bool dsrMenuRequested(void) {
	if (wifiIrq) dsrMenuWanted = false; // Like the hotkey. The game is talking to another DS.
	return dsrMenuWanted && saveTimer == 0;
}

static void dsrCheckHomePower(void) {
	if (!(valueBits & igmAccessible)) {
		if (dsrPressedTwice(&dsrHome, dsrHeader->shared->home)) dsrExit = DSR_EXIT_HOME;
	} else if (dsrHome.count != dsrHeader->shared->home) {
		dsrHome.count = dsrHeader->shared->home;
		dsrMenuWanted = true;
	}
	dsrCheckPower(dsrHeader->shared->power);

	// Wait until the game has finished saving and nobody is using the power management chip.
	if (dsrExit == DSR_EXIT_NONE || saveTimer != 0 || dsrSpiBusy() || !dsrCanUseSd()) return;

	dsrLeaveGame();
	unlockMutex(&saveMutex);
}

// For example after the HOME Menu dialog of the 3DS. It stops everything here, including us.
static void dsrCheckLost(void) {
	if (dsrHeader->shared->connected) return;
	dsrLostFailures = dsrHeader->shared->failures;
	dsrState = DSR_CONNECTING;
}

// For the in-game menu. 0: Show nothing because DSREMOTE.BIN is missing or not loaded yet, 1: connecting, 2: connected,
// 3: gave up. ip: First number in the lowest byte, 0 if not connected.
u32 dsrMenuStatus(u32* ip) {
	*ip = 0;
	if (dsrState == DSR_CONNECTING) return 1;
	if (dsrState == DSR_OFF && dsrError == 4) return 3;
	if (dsrState != DSR_RUNNING) return 0;
	const DsrShared* shared = dsrHeader->shared;
	for (int i = 0; i < 4; i++) *ip |= (u32)shared->ip[i] << (i * 8);
	return 2;
}

// Called by the in-game menu once per frame because there are no interrupts. first: The menu was just opened.
// Returns the pressed buttons like dsrPressed().
u32 dsrMenuFrame(const bool first) {
	static u8 frames;
	if (first) {
		frames = 0;
		dsrMenuWanted = false;
	}
	if (frames < DSR_MENU_DELAY) frames++;

	dsrFrame++;
	if (saveTimer > 0 && ++saveTimer == 60) saveTimer = 0;
	dsrEndPowerOff();
	if (dsrState == DSR_CONNECTING) {
		dsrConnect();
	} else if (dsrState == DSR_RUNNING) {
		dsrRun(DSR_MENU_LINES);
		dsrCheckLost();
	}
	if (dsrState != DSR_RUNNING) return 0;

	const DsrShared* shared = dsrHeader->shared;
	if (shared->home != dsrHome.count) {
		dsrHome.count = shared->home;
		if (frames >= DSR_MENU_DELAY) dsrExit = DSR_EXIT_HOME;
	}
	dsrCheckPower(shared->power);
	// The menu already made sure that nobody else uses the SD card.
	if (dsrExit != DSR_EXIT_NONE && saveTimer == 0) dsrLeaveGame();

	return shared->pressed & 0xFFF;
}

static void dsrVBlank(void) {
	dsrFrame++;
	dsrEndPowerOff();
	dsrKeysVBlank();
	dsrWlVBlank();
	if (dsrState == DSR_CONNECTING || dsrState == DSR_RUNNING) {
		dsrWlCheck();
		dsrTpCheck();
	}

	if (dsrState == DSR_WAITING) {
		if (dsrFrame < DSR_START_FRAME || (REG_SPICNT & (SPI_BUSY | BIT(11))) || (valueBits & gameOnFlashcard) || !dsrCanUseSd()) return;
		dsrStart();
		unlockMutex(&saveMutex);
		return;
	}

	if (dsrState == DSR_CONNECTING) {
		dsrConnect();
		return;
	}

	if (dsrState == DSR_RUNNING) {
		if (dsrFrame - dsrLastRun > 2) {
			dsrRun(DSR_VBLANK_LINES);
			dsrVBlankRuns++;
		}
		dsrCheckHomePower();
		dsrCheckLost();
	}

	// After connecting and after about 20 and 45 seconds of playing.
	if (dsrLogsWritten == 0 || (dsrLogsWritten == 1 && dsrFrame >= 1200) || (dsrLogsWritten == 2 && dsrFrame >= 2700)) {
		if (!dsrCanUseSd()) return;
		dsrWriteLog();
		unlockMutex(&saveMutex);
	}
}

static u32 dsrTouched(void) {
	return dsrState == DSR_RUNNING ? dsrHeader->shared->touch : 0;
}

// Bits 0-9 like REG_KEYINPUT, 10: X, 11: Y. 1 = pressed.
static u32 dsrPressed(void) {
	dsrKeyCalls++;
	// The game calls this about 4 times per frame. Interrupts are handled one after the other so this can't happen while
	// the core is already running.
	if (dsrState == DSR_RUNNING && REG_VCOUNT <= DSR_KEY_LAST_LINE) dsrRun(DSR_KEY_LINES);
	const u32 pressed = dsrState == DSR_RUNNING ? dsrHeader->shared->pressed : 0;
	dsrKeys.everPressed |= pressed;
	return pressed;
}
