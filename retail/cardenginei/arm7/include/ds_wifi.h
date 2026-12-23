// SPDX-License-Identifier: GPL-3.0-or-later
// Interface between the Wi-Fi core for DS games (its own binary at a fixed address, sd:/_nds/gen4-modern-wifi-3ds.bin or
// gen4-modern-wifi-dsi.bin) and whatever hosts it on the DS ARM7: host.c for games that the 3DS starts itself or that a loader starts with
// DslInfo.start, nds-bootstrap's ds_wifi_host.h for the others. Loaders copy this file.
#pragma once

#include <stdint.h>

#define DSW_MAGIC         (0x31575344u) // "DSW1"
#define DSW_MAX_NETWORKS  (3u)

typedef struct
{
	uint8_t ssid[32];
	uint8_t pmk[32];
	uint32_t ssidSize;         // 0 = not used.
} DswNetwork;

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

	volatile uint32_t failures;      // Failed tries to connect, never reset. The host gives up after some.
	volatile uint32_t frames;        // Counted by the core, see DSW_RUN().

	// Nintendo Wi-Fi Connection of the game over our connection (see game_wm.c). Set in the first run(). The host calls
	// netCheck() once per frame and after each run(), never from inside run(). It works in interrupt handlers, also
	// while the core runs in the game's spare time (see coIdle() in main.c), and returns quickly.
	volatile uint32_t netMagic;
	void (*netCheck)(void);

	// The core only connects while the game uses Nintendo WFC. Set by the host at any time: Not 0: Disconnect (if
	// connected) and wait, without using the Wi-Fi chip. Set it before the first run().
	volatile uint32_t offline;
	// Set by game_wm.c: The game wants Nintendo WFC (a scan for an access point), 0 again when it has ended it. The host
	// may clear it after giving up.
	volatile uint32_t netWanted;

	// Local wireless over our connection (the tunnel, see ds_wifi_module.h). Set in the first run() if a module takes
	// the requests of the game's radio driver, else NULL. The host's stand-in for the driver (ds_wifi_wl.h) then calls it
	// first, in the game's WM thread, and the host patches the driver as soon as it can instead of waiting for Nintendo
	// WFC. Returns 0 if it doesn't take the request, else 1 + the frames to wait before the answer goes back.
	uint32_t (*wlRequest)(uint16_t *msg);
	// Set by the host once it has patched the driver: where the driver's code is.
	volatile uint32_t wlStart, wlEnd;
	// Set by the host before the first run(): the MAC address that the game's wireless uses (the one of the DS).
	uint8_t wlMac[6];
	uint16_t reserved;
	// Set by the tunnel while the game uses local wireless. The host keeps the core online meanwhile, like for netWanted.
	volatile uint32_t localWanted;
} DswShared;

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
	// DSW_RUN() and tell how many frames have passed since the last call (0 is fine). While connected the core also
	// runs in the game's spare time, with interrupts on. A call from an interrupt then only counts the frames.
	void (*run)(uint32_t lines);
	DswShared *shared;
} DswHeader;

// Also the version of this interface: a loader only takes a binary with its own DSL_MAGIC. Changes to the interface
// change it, so an old binary and a new loader (or the other way around) don't work together but don't crash either.
#define DSL_MAGIC         (0x334C5744u) // "DWL3"

// Directly behind DswHeader. The binary has 0 in coreSize and sum. Loaders set them after reading it, so that others
// (nds-bootstrap) can check and use the program in the RAM, for example the one that Luma3DS puts there on the 3DS.
typedef struct
{
	uint32_t magic;
	uint32_t boot;         // See ds_wifi_twl.h. Subtract startAddr for the offset in the program.
	uint32_t coreSize;     // The memory from there up to endAddr must be cleared before the first use.
	uint32_t sum;          // See dswCalcSum().
	// For loaders that start DS games themselves, for example TWiLight Menu++ for cartridges on the DSi: call it on the
	// ARM7 after the game's ARM7 code and header are in memory and before the game starts, with the stack of the loader:
	// u32 start(u32 *newExt, u32 ext, u32 flags), see launcherMain() in launcher.c. It returns 1 if we run with the game.
	// The ARM9 must then keep SCFG_EXT bits 14-15 (the memory above 4 MB) set for the game.
	uint32_t start;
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
