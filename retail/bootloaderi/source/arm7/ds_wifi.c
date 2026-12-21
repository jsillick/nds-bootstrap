// SPDX-License-Identifier: GPL-3.0-or-later
// Modern Wi-Fi (WPA2) for Nintendo WFC of DS games. Luma3DS (https://github.com/jsillick/Luma3DS) puts the program for it
// ("core") into the extra RAM of the 3DS before we get started, if its option "DS games: modern Wi-Fi" is on. In DS mode
// the card engine uses it (ds_wifi_host.h). Here we only make sure it survives clearing the RAM.
#include <string.h>
#include <nds/ndstypes.h>
#include <nds/memory.h>

#include "locations.h"
#include "tonccpy.h"
#include "../../../cardenginei/arm7/include/ds_wifi.h"

#define core ((const DswHeader*)DS_WIFI_LOCATION)

static bool isIntact(void) {
	const DslInfo* info = (const DslInfo*)(core + 1);
	return core->magic == DSW_MAGIC && core->startAddr == DS_WIFI_LOCATION
		&& core->endAddr > DS_WIFI_LOCATION && core->endAddr <= DS_WIFI_LOCATION + DS_WIFI_SIZE && (core->endAddr & 3) == 0
		&& info->magic == DSL_MAGIC && info->coreSize <= core->endAddr - DS_WIFI_LOCATION
		&& dswCalcSum(core) == info->sum;
}

// Returns how much of the RAM from DS_WIFI_LOCATION must not be cleared.
u32 findDsWifi(void) {
	if (!isIntact()) return 0;

	const DslInfo* info = (const DslInfo*)(core + 1);
	toncset((u8*)core + info->coreSize, 0, core->endAddr - DS_WIFI_LOCATION - info->coreSize);
	return (core->endAddr - DS_WIFI_LOCATION + 31) & ~31;
}
