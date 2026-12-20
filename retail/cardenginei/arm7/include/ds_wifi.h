// SPDX-License-Identifier: GPL-3.0-or-later
// Interface between the Wi-Fi core for DS games (its own binary at a fixed address) and whatever hosts it on the DS ARM7:
// host.c for games that the 3DS starts itself, nds-bootstrap's ds_wifi_host.h for the others.
#pragma once

#include <stdint.h>

#define DSW_MAGIC         (0x31575344u) // "DSW1"
#define DSW_MAX_NETWORKS  (3u)

// Values for DswShared.error in addition to the ones of the WiFi code.
#define DSW_ERR_NO_CONFIG (100u)

typedef struct
{
	uint8_t ssid[32];
	uint8_t pmk[32];
	uint32_t ssidSize;         // 0 = not used.
} DswNetwork;

#define DSW_TRACE_SIZE  (32u)
#define DSW_MAX_TRIES   (6u)

// Test only: What happened in each try to connect.
typedef struct
{
	uint32_t variant;      // Bit 0: Small key command, bit 1: Protocol version 2 instead of 3.
	uint32_t error;        // 0 while running or connected.
	uint32_t step;
	uint32_t rejected[2];  // First 2 commands the chip rejected. Error code<<16 | command.
	uint32_t numRejected;
	uint32_t keyMessages;  // Key exchange messages from the router.
	uint32_t keyFrames;    // Duration of the key exchange.
	uint32_t dataPackets;  // Received after it.
	uint32_t dhcpState;    // 0: No offer, 1: Waiting for the confirmation, 2: Got an address.
	uint32_t options;      // Firmware options before we change them.
} DswTry;

typedef struct
{
	// Set by the host before the first call of run().
	uint32_t random[16];
	DswNetwork networks[DSW_MAX_NETWORKS];

	// Set by the host at any time. The core disconnects, sets stopped and does nothing from then on.
	volatile uint32_t stop;

	// Everything below is set by the core.
	volatile uint32_t stopped;
	volatile uint32_t connected;
	volatile uint8_t ip[4];

	// Debugging.
	volatile uint32_t step;          // See WifiStep.
	volatile uint32_t bootStep;
	volatile uint32_t error;         // Last error and the step it happened in.
	volatile uint32_t errorStep;
	volatile uint32_t failures;
	volatile uint32_t disconnectReason;
	volatile uint32_t rejectedCmd;
	volatile uint32_t chipId;
	volatile uint32_t badCmd;        // Last SDIO command that failed and its status.
	volatile uint32_t badStatus;
	volatile uint32_t frames;
	volatile uint32_t connectFrames; // How long the last connection took.
	volatile uint32_t lines;         // Time used by the last call in scanlines (63.6 us each).
	volatile uint32_t maxLines;      // The host may reset this.
	volatile uint32_t stackUsed;

	// The first failure of all tries with the SDIO commands before it. No data, so it can't contain any keys.
	volatile uint32_t firstError;
	volatile uint32_t firstStep;     // step<<8 | bootStep.
	volatile uint32_t ram[8];        // Parts of the chip's RAM after turning it on and before the start. See ar6k_boot.c.
	volatile uint32_t stubResult;
	volatile uint32_t numTries;
	volatile DswTry tries[DSW_MAX_TRIES]; // The last one stays at the end if there are more.
	volatile uint32_t blockFrames;   // How long the part took that can't be interrupted.
	volatile uint32_t traceCount;    // Number of commands. The last one is at (traceCount - 1) % DSW_TRACE_SIZE.
	struct
	{
		uint32_t cmd, arg, resp, status;
	} trace[DSW_TRACE_SIZE];
	volatile uint32_t burst[8];      // How often 0, 1, ... 7 or more packets were waiting at once.

	// Time used in all key exchanges together in scanlines. Only set on the ARM7.
	volatile uint32_t keyLines;

	// Nintendo Wi-Fi Connection of the game over our connection (see game_wm.c). Set in the first run(). The host calls
	// netCheck() once per frame and after each run(), never while run() is running. It works in interrupt handlers and
	// returns quickly.
	volatile uint32_t netMagic;
	void (*netCheck)(void);
	volatile uint32_t net[8];        // Debugging, see GnStat in game_wm.c.

	// Debugging: The core sends reports over the network once a second (see gameNetDebugTick()). If debugMagic is
	// DSW_DEBUG_MAGIC, the host may set hostDebug to add its own part (words 16-117, see host.c).
	volatile uint32_t debugMagic;
	void (*volatile hostDebug)(uint32_t *out);

	// The core only connects while the game uses Nintendo WFC. Set by the host at any time: Not 0: Disconnect (if
	// connected) and wait, without using the Wi-Fi chip. Set it before the first run().
	volatile uint32_t offline;
	// Set by game_wm.c: The game wants Nintendo WFC (a scan for an access point), 0 again when it has ended it. The host
	// may clear it after giving up.
	volatile uint32_t netWanted;
} DswShared;

#define DSW_DEBUG_MAGIC   (0x31474244u) // "DBG1"

#define DSW_NET_MAGIC     (0x3154454Eu) // "NET1"

#define DSW_RUN(frames, lines)  (((frames) + 1u)<<16 | (lines))

// Between the host and the game's original functions.
typedef struct
{
	// Set by the caller.
	uint32_t sdk5;
	void (*vblank)(void);                       // The original functions. Our own ones call them.
	void (*keys)(uint16_t *extKeys, uint16_t value);

	// Set by hostInit(). To be called instead of the original functions.
	void (*newVblank)(void);
	void (*newKeys)(uint16_t *extKeys, uint16_t value);
} DswHostConfig;

// At the start of the binary. The host copies it to its address and clears the memory behind it up to endAddr.
typedef struct
{
	uint32_t magic;
	uint32_t startAddr;
	uint32_t endAddr;
	// Returns after about the given number of scanlines. Works in interrupt handlers. Call it once per frame or use
	// DSW_RUN() and tell how many frames have passed since the last call (0 is fine).
	void (*run)(uint32_t lines);
	DswShared *shared;
} DswHeader;

#define DSL_MAGIC         (0x314C5744u) // "DWL1"

// Directly behind DswHeader. Luma3DS puts the program into the RAM before anything else gets started. It also sets the sizes and the sum, so others (nds-bootstrap) can check and use it.
typedef struct
{
	uint32_t magic;
	uint32_t boot;         // See ds_wifi_twl.h. Subtract startAddr for the offset in the program.
	uint32_t coreSize;     // The memory from there up to endAddr must be cleared before the first use.
	uint32_t sum;          // See dswCalcSum().
} DslInfo;

static inline uint32_t dswAddSum(uint32_t sum, const uint32_t *ptr, const uint32_t *const end)
{
	while(ptr < end) sum = (sum<<1 | sum>>31) + *ptr++;
	return sum;
}

// Of everything except DslInfo. Only valid until the first use because the program has variables.
static inline uint32_t dswCalcSum(const DswHeader *const core)
{
	const DslInfo *const info = (const DslInfo*)(core + 1);
	const uint32_t sum = dswAddSum(0, (const uint32_t*)core, (const uint32_t*)info);
	return dswAddSum(sum, (const uint32_t*)(info + 1), (const uint32_t*)core + info->coreSize / 4);
}
