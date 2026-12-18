// SPDX-License-Identifier: GPL-3.0-or-later
// Uses the Wi-Fi core that Luma3DS has put into the RAM (see remote_input.c of the bootloader), connects after the start of
// the game and merges the received buttons.
// Part of cardengine.c because it needs its SD card state.
#include "ds_remote.h"

// Extra RAM of the 3DS. dev_CACHE_ADRESS_SIZE is small enough for the ROM cache to end before this.
#define DSR_CORE_ADDR      REMOTE_INPUT_LOCATION
#define DSR_CORE_END       (REMOTE_INPUT_LOCATION + REMOTE_INPUT_SIZE)
#define DSR_START_FRAME    300 // The game has finished its startup checks by then.
#define DSR_CONNECT_LINES  200 // Of 263. The rest is for the game.
#define DSR_CONNECT_FRAMES 900
#define DSR_RECONNECT_TRIES 10 // Takes about 7 minutes because the core waits longer after each one.
#define DSR_KEY_LINES      20  // Only used if many packets are waiting.
#define DSR_KEY_LAST_LINE  165 // So we never run in the VBlank. The game updates its graphics there.
#define DSR_VBLANK_LINES   6   // If the game doesn't read its buttons often enough.

// DSR_IDLE: Modern Wi-Fi only (see DSL_FEATURE_*), waiting until the game uses Nintendo WFC. The core stays offline.
enum { DSR_WAITING, DSR_RUNNING, DSR_OFF, DSR_CONNECTING, DSR_IDLE };

static u8 dsrState = DSR_WAITING;
static u32 dsrFrame = 0;
static u32 dsrError = 0;
static u32 dsrConnectFrames = 0;
static bool dsrWorked = false;
static u32 dsrLostFailures = 0; // Value of the core's counter when the connection was lost.
static u32 dsrLastRun = 0;
static bool dsrInput = true;       // Remote input. Otherwise only modern Wi-Fi.
static bool dsrWlPatched = false;
static u32 dsrStartFailures = 0;   // Value of the core's counter when this session of Nintendo WFC started.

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

static bool dsrPrepare(void) {
	const DslInfo* info = (const DslInfo*)(dsrHeader + 1);
	if (dsrHeader->magic != DSR_MAGIC || info->magic != DSL_MAGIC) {
		dsrError = 1; // InputRedirection is off.
		return false;
	}
	if (dsrCalcSum(dsrHeader) != info->sum) {
		dsrError = 3;
		return false;
	}

	dsrInput = (info->features & DSL_FEATURE_INPUT) || !(info->features & DSL_FEATURE_WIFI);
	if (!dsrInput) dsrHeader->shared->offline = 1; // Before the core runs for the first time.
	dsrMakeRandom(dsrHeader->shared);
	dsrLoadNetworks(dsrHeader->shared);
	return true;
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
	if (dsrMemoryUsed()) {
		dsrError = 5;
		dsrState = DSR_OFF;
		return;
	}
	if (!dsrPrepare()) {
		dsrState = DSR_OFF;
		return;
	}

	if (!dsrInput) {
		// The radio of the DS stays the game's until it uses Nintendo WFC.
		dsrState = DSR_IDLE;
		return;
	}

	// Before the core switches off the radio of the DS.
	dsrWlPatch();
	dsrWlPatched = true;
	dsrTpPatch();
	dsrState = DSR_CONNECTING;
}

// Remote input stops for good. Modern Wi-Fi only tries again the next time the game asks for Nintendo WFC: The game shows
// its error in the meantime.
static void dsrGiveUp(void) {
	dsrError = 4;
	if (dsrInput) {
		dsrState = DSR_OFF;
		return;
	}
	dsrHeader->shared->offline = 1;
	dsrHeader->shared->netWanted = 0;
	dsrState = DSR_IDLE;
}

// Modern Wi-Fi only: The game has started Nintendo WFC (see game_wm.c in Luma3DS).
static void dsrStartSession(void) {
	DsrShared* shared = dsrHeader->shared;
	if (!dsrWlPatched) {
		// Before the core switches off the radio of the DS.
		dsrWlPatch();
		dsrWlPatched = true;
	}
	dsrWorked = false;
	dsrStartFailures = shared->failures;
	dsrConnectFrames = 0;
	shared->offline = 0;
	dsrState = DSR_CONNECTING;
}

// The key exchange needs most of each frame. Never stop the game completely: Pokemon Diamond shows an error if the ARM7
// doesn't answer for 4 seconds. While the core waits for its next try it returns immediately.
static void dsrConnect(void) {
	const DsrShared* shared = dsrHeader->shared;
	dsrHeader->run(DSR_CONNECT_LINES);
	if (shared->connected) {
		dsrWorked = true;
		dsrState = DSR_RUNNING;
		dsrLastRun = dsrFrame;
	} else if (dsrWorked) {
		if (shared->failures - dsrLostFailures >= DSR_RECONNECT_TRIES) dsrGiveUp();
	} else if (++dsrConnectFrames >= DSR_CONNECT_FRAMES || shared->failures - dsrStartFailures >= 2) {
		dsrGiveUp();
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

// Nintendo WFC of some games over our connection, see game_wm.c in Luma3DS. Older cores don't have it.
static void dsrNetCheck(void) {
	const DsrShared* shared = dsrHeader->shared;
	if (shared->netMagic == DSR_NET_MAGIC && shared->netCheck != NULL) shared->netCheck();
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

// For the in-game menu. 0: Show nothing because it is off or not started yet, 1: connecting, 2: connected,
// 3: gave up. ip: First number in the lowest byte, 0 if not connected.
u32 dsrMenuStatus(u32* ip) {
	*ip = 0;
	// A word for finding problems (see printRemote() of the in-game menu). net[0]: flags of game_wm.c,
	// net[6]: requests that reached game_wm.c, net[7]: last answered request.
	if (dsrState != DSR_WAITING) {
		const DsrShared* shared = dsrHeader->shared;
		*ip = (shared->netMagic == DSR_NET_MAGIC ? (shared->net[0] & 0xFF) : 0xFF)
		    | (dsrState & 0x7) << 8 | (dsrInput ? BIT(11) : 0) | (shared->netWanted ? BIT(12) : 0)
		    | (shared->offline ? BIT(13) : 0) | (shared->connected ? BIT(14) : 0)
		    | ((*(vu16*)0x04004C04 & BIT(8)) ? BIT(15) : 0)
		    | (shared->net[6] > 0xFF ? 0xFF : shared->net[6] & 0xFF) << 16 | (shared->net[7] & 0xFF) << 24;
		return 4;
	}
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
	if (dsrState != DSR_RUNNING || !dsrInput) return 0;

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

// Debugging: Our part of the core's reports (see DsrShared.hostDebug), the same as host.c in Luma3DS. Runs in run().
static void dsrDebugFill(u32* out) {
	out[3]  = dsrFrame | (u32)dsrState<<24;
	out[16] = dsrKeys.count;
	out[17] = dsrKeys.everPressed;
	out[18] = dsrKeys.fixedAgain;
	out[19] = dsrKeys.searches | dsrKeysPos<<8;
	for (u32 i = 0; i < DSR_KEYS_MAX; i++) out[20 + i] = dsrKeys.addr[i];
	out[32] = dsrKeysMiss.count;
	const u32 misses = dsrKeysMiss.count < DSR_KEYS_MISSES ? dsrKeysMiss.count : DSR_KEYS_MISSES;
	for (u32 i = 0; i < misses; i++) out[33 + i] = dsrKeysMiss.addr[i];
	out[65] = (u32)ndsHeader->arm9destination;
	for (u32 j = 0; j < 3; j++) {
		u32 addr = 0;
		if (misses > j) addr = dsrKeysMiss.addr[misses - 1 - j];
		else if (dsrKeys.count > j) addr = dsrKeys.addr[(dsrKeys.count - 1 - j) % DSR_KEYS_MAX];
		out[66 + j] = addr;
		if (addr == 0) continue;
		for (u32 i = 0; i < 16; i++) out[69 + j * 16 + i] = *(vu32*)(addr - 32 + i * 4);
	}
	out[117] = valueBits;
}

static void dsrVBlank(void) {
	dsrFrame++;
	dsrEndPowerOff();
	if (dsrInput) dsrKeysVBlank();
	if (dsrKeysChanged) {
		dsrKeysChanged = false;
		IPC_SendSync(0xA); // The ARM9 may still have the old address in its data cache.
	}
	dsrWlVBlank();
	if (dsrState == DSR_CONNECTING || dsrState == DSR_RUNNING || dsrState == DSR_IDLE) {
		if (dsrWlPatched) dsrWlCheck();
		if (dsrInput) dsrTpCheck();
		dsrNetCheck();
		DsrShared* shared = dsrHeader->shared; // Older cores don't have these.
		if (shared->debugMagic == DSR_DEBUG_MAGIC && shared->hostDebug == NULL) shared->hostDebug = dsrDebugFill;
	}

	if (dsrState == DSR_WAITING) {
		if (dsrFrame < DSR_START_FRAME || (REG_SPICNT & (SPI_BUSY | BIT(11))) || (valueBits & gameOnFlashcard) || !dsrCanUseSd()) return;
		dsrStart();
		unlockMutex(&saveMutex);
		return;
	}

	if (dsrState == DSR_IDLE) {
		// Let the core disconnect after the game has ended Nintendo WFC.
		// The core only publishes netCheck (the hooks for Nintendo WFC) in its first run. While offline it just waits.
		if (dsrHeader->shared->connected || dsrHeader->shared->netCheck == NULL) dsrRun(DSR_VBLANK_LINES);
		else if (dsrHeader->shared->netWanted) dsrStartSession();
		return;
	}

	if (dsrState == DSR_CONNECTING) {
		dsrConnect();
		return;
	}

	if (dsrState == DSR_RUNNING) {
		if (!dsrInput && !dsrHeader->shared->netWanted) {
			dsrHeader->shared->offline = 1;
			dsrState = DSR_IDLE;
			return;
		}
		if (dsrFrame - dsrLastRun > 2) {
			dsrRun(DSR_VBLANK_LINES);
		}
		if (dsrInput) dsrCheckHomePower();
		dsrCheckLost();
	}
}

static u32 dsrTouched(void) {
	return dsrState == DSR_RUNNING && dsrInput ? dsrHeader->shared->touch : 0;
}

// Bits 0-9 like REG_KEYINPUT, 10: X, 11: Y. 1 = pressed.
static u32 dsrPressed(void) {
	// The game calls this about 4 times per frame. Interrupts are handled one after the other so this can't happen while
	// the core is already running.
	// Without remote input (Nintendo WFC only) once per frame is enough. Each run takes a while with interrupts off, which
	// made the music in Mario Kart DS crackle.
	if (dsrState == DSR_RUNNING && REG_VCOUNT <= DSR_KEY_LAST_LINE && (dsrInput || dsrFrame != dsrLastRun)) {
		dsrRun(DSR_KEY_LINES);
		dsrNetCheck();
	}
	const u32 pressed = dsrState == DSR_RUNNING && dsrInput ? dsrHeader->shared->pressed : 0;
	dsrKeys.everPressed |= pressed;
	return pressed;
}
