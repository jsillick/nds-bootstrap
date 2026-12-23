// SPDX-License-Identifier: GPL-3.0-or-later
// Modern Wi-Fi (WPA/WPA2) for Nintendo WFC of DS games on the 3DS and DSi. On the 3DS Luma3DS
// (https://github.com/jsillick/Luma3DS) puts a Wi-Fi core (https://github.com/jsillick/gen4-modern-wifi) into the extra RAM before
// we get started if sd:/_nds/gen4-modern-wifi-3ds.bin is there. On the DSi the bootloader puts sd:/_nds/gen4-modern-wifi-dsi.bin there
// (see ds_wifi.c of the bootloader). It drives the Wi-Fi chip with the networks of System Settings and answers the game's
// requests for Nintendo WFC (game_wm.c in twl_wifi). We only give it time: once per frame when the game reads its buttons,
// and in the VBlank if the game doesn't do that often enough. The core stays offline until the game uses Nintendo WFC.
// Only DS mode: DSi-enhanced games have WPA2 themselves in DSi mode.
// Part of cardengine.c because it needs its SD card state.
#include "ds_wifi.h"

// 3DS: dev_CACHE_ADRESS_SIZE is small enough for the ROM cache to end before this. DSi: The ROM cache skips it.
#define DSW_CORE_ADDR       (consoleModel > 0 ? DS_WIFI_LOCATION : DS_WIFI_LOCATION_DSI)
#define DSW_CORE_END        (DSW_CORE_ADDR + DS_WIFI_SIZE)
#define DSW_START_FRAME     300 // The game has finished its startup checks by then.
#define DSW_CONNECT_LINES   200 // Of 263. The rest is for the game.
#define DSW_CONNECT_FRAMES  900
#define DSW_RECONNECT_TRIES 10  // Takes about 7 minutes because the core waits longer after each one.
#define DSW_KEY_LINES       20
#define DSW_KEY_LAST_LINE   165 // So we never run in the VBlank. The game updates its graphics there.
#define DSW_VBLANK_LINES    6   // If the game doesn't read its buttons often enough.

// DSW_IDLE: Waiting until the game uses Nintendo WFC. The core stays offline.
enum { DSW_WAITING, DSW_RUNNING, DSW_OFF, DSW_CONNECTING, DSW_IDLE };

static u8 dswState = DSW_WAITING;
static u32 dswFrame = 0;
static u32 dswError = 0;
static u32 dswConnectFrames = 0;
static bool dswWorked = false;
static u32 dswLostFailures = 0;  // Value of the core's counter when the connection was lost.
static u32 dswLastRun = 0;
static bool dswWlPatched = false;
static u32 dswStartFailures = 0; // Value of the core's counter when this session of Nintendo WFC started.

// The tunnel for local wireless (DswShared.wlRequest), once the core is checked.
#define DSW_WL_SHARED ((dswState == DSW_IDLE || dswState == DSW_CONNECTING || dswState == DSW_RUNNING) ? ((const DswHeader*)DSW_CORE_ADDR)->shared : NULL)
#include "ds_wifi_wl.h"

#define dswHeader ((const DswHeader*)DSW_CORE_ADDR)

static u8 dswSpi(const u8 val) {
	REG_SPIDATA = val;
	while (REG_SPICNT & SPI_BUSY);
	return REG_SPIDATA;
}

static void dswReadNvram(u32 addr, u8* dst, u32 size) {
	REG_SPICNT = BIT(15) | BIT(11) | BIT(8); // Enable, hold chip select, firmware chip, 4 MHz.
	dswSpi(3);
	dswSpi(addr >> 16);
	dswSpi(addr >> 8);
	dswSpi(addr);
	while (size-- > 1) *dst++ = dswSpi(0);
	REG_SPICNT = BIT(15) | BIT(8);
	*dst = dswSpi(0);
}

// Network settings of the console. 3 slots with the name and the finished WPA or WPA2 key. 4-7: WPA/WPA2 with TKIP/AES.
static void dswLoadNetworks(DswShared* shared) {
	const u16 spiBak = REG_SPICNT;

	dswReadNvram(0x36, dswMac, 6);

	u8 offset[2];
	dswReadNvram(0x20, offset, 2);
	const u32 settings = (offset[0] | offset[1] << 8) * 8;

	for (int i = 0; i < DSW_MAX_NETWORKS; i++) {
		// Behind the place for the core's data, which isn't in use yet.
		u8* slot = (u8*)DSW_CORE_END - 0x200;
		dswReadNvram(settings - 0x400 - (3 - i) * 0x200, slot, 0x200);

		const u32 ssidSize = *(u16*)(slot + 0xE8);
		if (slot[0xE7] != 0xFF && ssidSize > 0 && ssidSize <= 32 && slot[0x181] >= 4 && slot[0x181] <= 7
		&& swiCRC16(0, slot, 0xFE) == *(u16*)(slot + 0xFE) && swiCRC16(0, slot + 0x100, 0xFE) == *(u16*)(slot + 0x1FE)) {
			tonccpy(shared->networks[i].ssid, slot + 0x40, 32);
			tonccpy(shared->networks[i].pmk, slot + 0x100, 32);
			shared->networks[i].ssidSize = ssidSize;
		}
		toncset(slot, 0, 0x200);
	}

	REG_SPICNT = spiBak;
}

static void dswMakeRandom(DswShared* shared) {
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

static bool dswPrepare(void) {
	const DslInfo* info = (const DslInfo*)(dswHeader + 1);
	if (dswHeader->magic != DSW_MAGIC || info->magic != DSL_MAGIC) {
		dswError = 1; // Off in Luma3DS.
		return false;
	}
	if (dswCalcSum(dswHeader) != info->sum) {
		dswError = 3;
		return false;
	}

	dswHeader->shared->offline = 1; // Before the core runs for the first time.
	dswMakeRandom(dswHeader->shared);
	dswLoadNetworks(dswHeader->shared);
	tonccpy(dswHeader->shared->wlMac, dswMac, 6);
	return true;
}

// Does the game or nds-bootstrap need our memory?
static bool dswMemoryUsed(void) {
	if (consoleModel == 1) return true; // Not for the DSi with more RAM.

	// Small games are completely in RAM. The bootloader leaves our memory free, but better make sure.
	for (u32 i = 0; i < romMapLines; i++) {
		if (romMap[i][1] < DSW_CORE_END && romMap[i][2] > DSW_CORE_ADDR) return true;
	}
	if (valueBits & ROMinRAM) return false; // There is no ROM cache.
	// On the DSi the ROM cache always skips us when we are there (romLocationAdjust() of the bootloader). The table that
	// the game doesn't use can still hold the blocks of an earlier start, which used our memory.
	if (consoleModel == 0) return false;

	// The start address of each block of the ROM cache. Which table is used depends on the game.
	for (int i = 0; i < 0x2000 / 4; i++) {
		const u32 addr1 = ((u32*)CACHE_ADDRESS_TABLE_LOCATION)[i];
		const u32 addr2 = ((u32*)CACHE_ADDRESS_TABLE_LOCATION2)[i];
		if ((addr1 > DSW_CORE_ADDR - 0x10000 && addr1 < DSW_CORE_END) || (addr2 > DSW_CORE_ADDR - 0x10000 && addr2 < DSW_CORE_END)) return true;
	}
	return false;
}

static void dswStart(void) {
	if (dswMemoryUsed()) {
		dswError = 5;
		dswState = DSW_OFF;
		return;
	}
	if (!dswPrepare()) {
		dswState = DSW_OFF;
		return;
	}
	// The radio of the DS stays the game's until it uses Nintendo WFC.
	dswState = DSW_IDLE;
}

// Tries again the next time the game asks for Nintendo WFC. The game shows its error in the meantime.
static void dswGiveUp(void) {
	dswError = 4;
	dswHeader->shared->offline = 1;
	dswHeader->shared->netWanted = 0;
	dswHeader->shared->localWanted = 0; // The tunnel sets it again at the game's next try.
	dswState = DSW_IDLE;
}

// Once the driver is patched the radio of the DS is gone for the game.
static void dswPatchWirelessOnce(void) {
	DswShared* shared = dswHeader->shared;
	if (!dswWlPatched) {
		dswWlPatch();
		dswWlPatched = true;
	}
	shared->wlStart = dswWlStart;
	shared->wlEnd = dswWlEnd;
}

// The game wants Nintendo WFC (see game_wm.c in gen4-modern-wifi) or local wireless through the tunnel.
static bool dswSessionWanted(void) {
	const DswShared* shared = dswHeader->shared;
	return shared->netWanted || shared->localWanted;
}

// The game has started Nintendo WFC or local wireless through the tunnel.
static void dswStartSession(void) {
	DswShared* shared = dswHeader->shared;
	dswPatchWirelessOnce(); // Before the core switches off the radio of the DS.
	dswWorked = false;
	dswStartFailures = shared->failures;
	dswConnectFrames = 0;
	shared->offline = 0;
	dswState = DSW_CONNECTING;
}

// The key exchange needs most of each frame. Never stop the game completely: Pokemon Diamond shows an error if the ARM7
// doesn't answer for 4 seconds. While the core waits for its next try it returns immediately.
static void dswConnect(void) {
	const DswShared* shared = dswHeader->shared;
	dswHeader->run(DSW_CONNECT_LINES);
	if (shared->connected) {
		dswWorked = true;
		dswState = DSW_RUNNING;
		dswLastRun = dswFrame;
	} else if (dswWorked) {
		if (shared->failures - dswLostFailures >= DSW_RECONNECT_TRIES) dswGiveUp();
	} else if (++dswConnectFrames >= DSW_CONNECT_FRAMES || shared->failures - dswStartFailures >= 2) {
		dswGiveUp();
	}
}

// Nothing else may be using the SD card.
static bool dswCanUseSd(void) {
	return !readOngoing && sharedAddr[3] == 0 && tryLockMutex(&saveMutex);
}

static void dswRun(const u32 lines) {
	const u32 frames = dswFrame - dswLastRun;
	dswLastRun = dswFrame;
	dswHeader->run(DSW_RUN(frames, lines));
}

// Nintendo WFC of the game over our connection, see game_wm.c in Luma3DS.
static void dswNetCheck(void) {
	const DswShared* shared = dswHeader->shared;
	if (shared->netMagic == DSW_NET_MAGIC && shared->netCheck != NULL) shared->netCheck();
}

// For example after the HOME Menu dialog of the 3DS. It stops everything here, including us.
static void dswCheckLost(void) {
	if (dswHeader->shared->connected) return;
	dswLostFailures = dswHeader->shared->failures;
	dswState = DSW_CONNECTING;
}

static void dswVBlank(void) {
	dswFrame++;
	dswWlVBlank();
	if (dswState == DSW_CONNECTING || dswState == DSW_RUNNING || dswState == DSW_IDLE) {
		if (dswWlPatched) dswWlCheck();
		dswNetCheck();
	}

	if (dswState == DSW_WAITING) {
		if (dswFrame < DSW_START_FRAME || (REG_SPICNT & (SPI_BUSY | BIT(11))) || (valueBits & gameOnFlashcard) || !dswCanUseSd()) return;
		dswStart();
		unlockMutex(&saveMutex);
		return;
	}

	if (dswState == DSW_IDLE) {
		// Let the core disconnect after the game has ended Nintendo WFC.
		// The core only publishes netCheck (the hooks for Nintendo WFC) in its first run. While offline it just waits.
		// The tunnel needs the game's requests from the start.
		if (dswHeader->shared->wlRequest != NULL) dswPatchWirelessOnce();
		if (dswHeader->shared->connected || dswHeader->shared->netCheck == NULL) dswRun(DSW_VBLANK_LINES);
		else if (dswSessionWanted()) dswStartSession();
		return;
	}

	if (dswState == DSW_CONNECTING) {
		dswConnect();
		return;
	}

	if (dswState == DSW_RUNNING) {
		if (!dswSessionWanted()) {
			dswHeader->shared->offline = 1;
			dswState = DSW_IDLE;
			return;
		}
		if (dswFrame - dswLastRun > 2) {
			dswRun(DSW_VBLANK_LINES);
		}
		dswCheckLost();
	}
}

// Called each time the game reads its buttons, about 4 times per frame. Interrupts are handled one after the other so
// this can't happen while the core is already running. Once per frame is enough: each run takes a while with interrupts
// off, which is too long for the sound of some games.
static void dswKeys(void) {
	if (dswState == DSW_RUNNING && REG_VCOUNT <= DSW_KEY_LAST_LINE && dswFrame != dswLastRun) {
		dswRun(DSW_KEY_LINES);
		dswNetCheck();
	}
}
