// SPDX-License-Identifier: GPL-3.0-or-later
// Option files: programs that the Wi-Fi core runs next to itself when their option is on (see ds_wifi_options.h), for
// example the tunnel for local wireless. Each is a flat binary for one console, like the core, and has its own slot of
// DSW_MODULE_SIZE bytes right below the core's startAddr. A loader
//  - copies the file to its slot and sets fileSize and sum, when the option is on and the file is fine,
//  - and otherwise writes 0 to the first word of the slot, so that the core doesn't take what an earlier launch left.
// The core checks the header and the sum in its first run, clears the memory behind fileSize up to endAddr and calls
// init(). After that it calls run() again and again while it runs. Loaders copy this file.
// Modules run in the core's context: run(), the UDP callback and the services may only be used from there. Anything
// that runs in the game's threads (DswShared.wlRequest) must only hand work over to run().
#pragma once

#include <stdint.h>
#include "ds_wifi.h"
#include "ds_wifi_options.h"

#define DSW_MODULE_MAGIC   (0x324D5744u) // "DWM2", also the version of this interface.
#define DSW_MODULE_SIZE    (0x20000u)    // Of each slot.
#define DSW_MODULE_COUNT   (2u)

// Slot i (0: tunneling, 1: remote input) of the core that starts at coreStart. All slots end where the core starts.
#define DSW_MODULE_SLOT(coreStart, i)  ((coreStart) - ((i) + 1u) * DSW_MODULE_SIZE)
#define DSW_MODULES_START(coreStart)   DSW_MODULE_SLOT(coreStart, DSW_MODULE_COUNT - 1u)

// Received UDP data for a port that the module listens to.
typedef void (*DswUdpFunc)(const uint8_t srcIp[4], const uint8_t *data, uint32_t size);

// What the core does for its modules.
typedef struct
{
	// Our IP and MAC addresses while we have an IP address, else NULL.
	const uint8_t* (*getIp)(void);
	const uint8_t* (*getMac)(void);
	// Sends UDP data from and to port, see netSendUdp(). Returns 0 if it couldn't (yet).
	uint32_t (*udpSend)(const uint8_t dst[4], uint16_t port, const void *data, uint32_t size);
	// Received data for port goes to func from now on. Ports from 49152 also get broadcasts. One port per module.
	void (*udpListen)(uint16_t port, DswUdpFunc func);
	uint32_t (*getMs)(void);
	uint32_t maxUdp;          // Bytes that udpSend() takes.
} DswServices;

typedef struct
{
	uint32_t magic;
	uint32_t option;          // DSW_OPT_TUNNELING or DSW_OPT_REMOTE_INPUT: which slot it belongs in.
	uint32_t startAddr;       // Its slot.
	uint32_t endAddr;         // With its variables. At most startAddr + DSW_MODULE_SIZE.
	uint32_t fileSize;        // 0 in the file, set by the loader.
	uint32_t sum;             // 0 in the file, set by the loader, see dswModuleSum().
	void (*init)(DswShared *shared, const DswServices *services);
	void (*run)(void);        // Short: the core calls it in each of its runs, also in the game's spare time.
} DswModule;

// The option of slot i.
static inline uint32_t dswModuleOption(uint32_t i)
{
	return i == 0 ? DSW_OPT_TUNNELING : DSW_OPT_REMOTE_INPUT;
}

// Of everything behind the fields that the loader sets, up to fileSize.
static inline uint32_t dswModuleSum(const DswModule *module)
{
	return dswAddSum(0x4D575344u, (const uint32_t*)&module->init, (const uint32_t*)module + module->fileSize / 4);
}

// Whether the file in data (size bytes, read to slot i of the core at coreStart) can be used.
static inline int dswModuleFileOk(const DswModule *module, uint32_t size, uint32_t coreStart, uint32_t i)
{
	const uint32_t slot = DSW_MODULE_SLOT(coreStart, i);
	return size >= sizeof(DswModule) && size % 4 == 0 && module->magic == DSW_MODULE_MAGIC &&
	       module->option == dswModuleOption(i) && module->startAddr == slot && module->endAddr >= slot + size &&
	       module->endAddr <= slot + DSW_MODULE_SIZE && module->fileSize == 0 && module->sum == 0;
}

// Whether a loader left a usable module in slot i (before its first use).
static inline int dswModuleReady(const DswModule *module, uint32_t coreStart, uint32_t i)
{
	const uint32_t slot = DSW_MODULE_SLOT(coreStart, i);
	return module->magic == DSW_MODULE_MAGIC && module->option == dswModuleOption(i) && module->startAddr == slot &&
	       module->fileSize >= sizeof(DswModule) && module->fileSize % 4 == 0 && module->endAddr >= slot + module->fileSize &&
	       module->endAddr <= slot + DSW_MODULE_SIZE && module->sum == dswModuleSum(module);
}
