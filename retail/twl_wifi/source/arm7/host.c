// SPDX-License-Identifier: GPL-3.0-or-later
/*
    Everything between the core and a DS game that the 3DS started itself, for example a cartridge (see launcher.c): Reads
    the network settings, leaves the radio to the game until it uses Nintendo WFC and gives the core its time. nds-bootstrap
    has its own version of this in ds_wifi_host.h, with the same file for patching the game's wireless (ds_wifi_wl.h).
*/

#include <string.h>
#include "types.h"
#include "platform.h"
#include "launcher.h"
#include "wifi/game_net.h"

#define REG_VCOUNT      (*(vu16*)0x04000006)
#define REG_TIMER(n)    (*(vu16*)(0x04000100 + (n) * 4))
#define REG_SPICNT      (*(vu16*)0x040001C0)
#define REG_SPIDATA     (*(vu16*)0x040001C2)
#define REG_IME         (*(vu32*)0x04000208)
#define SPI_BUSY        BIT(7)

#define START_FRAME     (300u) // The game has finished its startup checks by then.
#define CONNECT_LINES   (200u) // Of 263. The rest is for the game.
#define CONNECT_FRAMES  (900u)
#define RECONNECT_TRIES (10u)  // Takes about 7 minutes because the core waits longer after each one.
#define KEY_LINES       (20u)  // Only used if many packets are waiting.
#define KEY_LAST_LINE   (165u) // So we never run in the VBlank. The game updates its graphics there.
#define VBLANK_LINES    (6u)   // If the game doesn't read its buttons often enough.

void run(uint32_t lines);

// What ds_wifi_wl.h expects from nds-bootstrap.
#define isSdk5 BIT(13)
static u32 valueBits;

static u32 dswFrame = 0;

static int enterCriticalSection(void)
{
	const int old = REG_IME;
	REG_IME = 0;
	return old;
}

static void leaveCriticalSection(const int old)
{
	REG_IME = old;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-function" // dswWlPatch() is for nds-bootstrap.
#include "ds_wifi_wl.h"
#pragma GCC diagnostic pop

// IDLE: Waiting until the game uses Nintendo WFC. The core stays offline then.
enum { WAITING, CONNECTING, RUNNING, OFF, IDLE };

static struct
{
	u32 state;
	u32 networks;     // Bits 0-2: Usable settings found.
	u32 lastRun, connectFrames;
} g_hostStatus;

static DswHostConfig g_config;
static bool g_wlPatched = false;
static u32 g_startFailures;     // Value of g_shared.failures when this session of Nintendo WFC started.
static bool g_worked = false;
static volatile bool g_coreRuns = false;
static u32 g_lostFailures;      // Value of g_shared.failures when the connection was lost.

static u8 spi(const u8 val)
{
	REG_SPIDATA = val;
	while(REG_SPICNT & SPI_BUSY);
	return REG_SPIDATA;
}

static void readNvram(const u32 addr, u8 *dst, u32 size)
{
	REG_SPICNT = BIT(15) | BIT(11) | BIT(8); // Enable, hold chip select, firmware chip, 4 MHz.
	spi(3);
	spi(addr>>16);
	spi(addr>>8);
	spi(addr);
	while(size-- > 1) *dst++ = spi(0);
	REG_SPICNT = BIT(15) | BIT(8);
	*dst = spi(0);
}

static u16 crc16(const u8 *data, u32 size)
{
	u32 crc = 0;
	while(size-- > 0)
	{
		crc ^= *data++;
		for(u32 i = 0; i < 8; i++) crc = crc>>1 ^ (crc & 1 ? 0xA001 : 0);
	}
	return crc;
}

// Network settings of the console. 3 slots with the name and the finished WPA or WPA2 key.
static void loadNetworks(void)
{
	const u16 spiBak = REG_SPICNT;
	readNvram(0x36, dswMac, 6);

	u8 offset[2];
	readNvram(0x20, offset, 2);
	const u32 settings = (offset[0] | offset[1]<<8) * 8;

	for(u32 i = 0; i < DSW_MAX_NETWORKS; i++)
	{
		static u8 slot[0x200];
		readNvram(settings - 0x400 - (3 - i) * 0x200, slot, 0x200);

		const u32 ssidSize = slot[0xE8] | slot[0xE9]<<8;
		if(slot[0xE7] != 0xFF && ssidSize > 0 && ssidSize <= 32 && slot[0x181] >= 4 && slot[0x181] <= 7
		&& crc16(slot, 0xFE) == (slot[0xFE] | slot[0xFF]<<8) && crc16(slot + 0x100, 0xFE) == (slot[0x1FE] | slot[0x1FF]<<8))
		{
			DswNetwork *const network = &g_shared.networks[i];
			memcpy(network->ssid, slot + 0x40, 32);
			memcpy(network->pmk, slot + 0x100, 32);
			network->ssidSize = ssidSize;
			g_hostStatus.networks |= BIT(i);
		}
		memset(slot, 0, sizeof(slot));
	}
	REG_SPICNT = spiBak;
}

// Called before the start and again just before connecting. The core hashes this so it only has to be different each time.
static void addRandom(void)
{
	const u32 base = (valueBits & isSdk5) ? 0x02FFFC00 : 0x027FFC00;
	u32 val = 0x811C9DC5;
	for(u32 i = 0; i < 16; i++)
	{
		val = (val ^ ((vu32*)base)[i]) * 0x01000193;                // Boot info.
		val = (val ^ ((vu32*)(base + 0x1E8))[i & 1]) * 0x01000193;  // Start time.
		val = (val ^ REG_VCOUNT ^ (u32)REG_TIMER(i & 3)<<16) * 0x01000193;
		for(u32 j = 0; j < 64; j++) val = (val ^ ((const vu32*)0x037F8000)[i * 64 + j]) * 0x01000193;
		g_shared.random[i] = (g_shared.random[i] ^ val) * 0x01000193 + i;
	}
}

static void callCore(const u32 lines)
{
	g_coreRuns = true;
	run(lines);
	g_coreRuns = false;
}

static void runCore(const u32 lines)
{
	const u32 frames = dswFrame - g_hostStatus.lastRun;
	g_hostStatus.lastRun = dswFrame;
	callCore(DSW_RUN(frames, lines));
}

// The memory is the one of a DS here: The additional memory of the DSi would only be a mirror, and branches don't work in
// the copies.
static void patchWireless(void)
{
	if(!dswWlScan(0x037F8000, 0x0380F000)) dswWlScanRam();
}

static bool spiBusy(void)
{
	return (REG_SPICNT & (SPI_BUSY | BIT(11))) != 0;
}

static void lostConnection(void)
{
	g_lostFailures = g_shared.failures;
	g_hostStatus.state = CONNECTING;
}

// Tries again the next time the game asks for Nintendo WFC. The game shows its error in the meantime.
static void giveUp(void)
{
	g_shared.offline   = 1;
	g_shared.netWanted = 0;
	g_hostStatus.state = IDLE;
}

// The game has started Nintendo WFC (see game_wm.c). Before that the radio of the DS was left to it.
static void startSession(void)
{
	addRandom();
	if(!g_wlPatched)
	{
		// Before the core switches off the radio of the DS.
		patchWireless();
		g_wlPatched = true;
	}
	g_worked = false;
	g_startFailures = g_shared.failures;
	g_hostStatus.connectFrames = 0;
	g_shared.offline = 0;
	g_hostStatus.state = CONNECTING;
}

// Never stop the game completely. It may show an error if the ARM7 doesn't answer for some seconds. Also called while
// waiting for the next try. The core returns immediately then.
static void connect(void)
{
	callCore(CONNECT_LINES);
	if(g_shared.connected)
	{
		g_worked = true;
		g_hostStatus.state   = RUNNING;
		g_hostStatus.lastRun = dswFrame;
	}
	else if(g_worked)
	{
		if(g_shared.failures - g_lostFailures >= RECONNECT_TRIES) giveUp();
	}
	else if(++g_hostStatus.connectFrames >= CONNECT_FRAMES || g_shared.failures - g_startFailures >= 2) giveUp();
}

static void newVblank(void)
{
	g_config.vblank();

	dswFrame++;
	// The game is using the SPI bus, for example to read the settings for its wireless library at the start of it. A
	// thread of Pokemon Diamond with a high priority then waits in a loop until the bus is free, and if we make the
	// transfer take longer the thread that does it may never get to run again. So keep this as short as possible.
	if(spiBusy())
	{
		dswWlVBlank();
		return;
	}
	dswWlVBlank();
	switch(g_hostStatus.state)
	{
		case WAITING:
			if(dswFrame < START_FRAME) break;
			g_hostStatus.state = IDLE;
			break;

		case IDLE:
			if(g_wlPatched) dswWlCheck();
			// Let the core disconnect after the game has ended Nintendo WFC.
			if(g_shared.connected) runCore(VBLANK_LINES);
			else if(g_shared.netWanted) startSession();
			break;

		case CONNECTING:
			dswWlCheck();
			connect();
			break;

		case RUNNING:
			dswWlCheck();
			if(!g_shared.netWanted)
			{
				g_shared.offline = 1;
				g_hostStatus.state = IDLE;
				break;
			}
			if(dswFrame - g_hostStatus.lastRun > 2) runCore(VBLANK_LINES);
			// For example after the HOME Menu dialog of the 3DS. It stops everything here, including us.
			if(!g_shared.connected) lostConnection();
			break;
	}
	if(g_hostStatus.state == RUNNING || g_hostStatus.state == CONNECTING || g_hostStatus.state == IDLE) gameNetCheck();
}

// Called where the game writes its buttons for the ARM9 code (see launcher.c), which happens early in each frame. That
// is where the core gets most of its time.
static void newKeys(u16 *const extKeys, const u16 value)
{
	g_config.keys(extKeys, value);

	if(g_hostStatus.state != RUNNING) return;

	// Interrupts are handled one after the other so this can't happen while the core is already running. Once per frame
	// is enough: Each run takes a while with interrupts off, which is too long for the sound of some games. See
	// newVblank() for the rest.
	if(REG_VCOUNT <= KEY_LAST_LINE && !spiBusy() && dswFrame != g_hostStatus.lastRun)
	{
		runCore(KEY_LINES);
		gameNetCheck();
	}
}

// The patches in the game are repeated once per frame if necessary. The core doesn't notice anything.
void hostReset(void)
{
	if(g_coreRuns) // Interrupted, it can't continue.
	{
		g_coreRuns = false;
		g_hostStatus.state = OFF;
	}
	if(g_hostStatus.state == WAITING) dswFrame = 0;

	dswWlPending = NULL; // Nobody waits for it anymore.
	dswWl.state  = 0;
	dswWl.mode   = 0;
}

bool hostHasNetworks(void)
{
	return g_hostStatus.networks != 0;
}

void hostInit(DswHostConfig *const config)
{
	g_config = *config;
	valueBits = config->sdk5 ? isSdk5 : 0;
	g_shared.offline = 1; // Before the core runs for the first time.

	loadNetworks();
	addRandom();

	config->newVblank = newVblank;
	config->newKeys   = newKeys;
}
