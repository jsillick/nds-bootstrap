// SPDX-License-Identifier: GPL-3.0-or-later
// Modern Wi-Fi (WPA2) for Nintendo WFC of DS games. In DS mode the card engine runs a program for it ("core", see
// ds_wifi_host.h, https://github.com/jsillick/gen4-modern-wifi), which comes from:
// - 3DS: Luma3DS (https://github.com/jsillick/Luma3DS) puts it into the extra RAM before we get started, if
//   sd:/_nds/gen4-modern-wifi-3ds.bin is there. Here we only make sure it survives clearing the RAM.
// - DSi: sd:/_nds/gen4-modern-wifi-dsi.bin, which the loader puts at DS_WIFI_BUFFERED_LOCATION if it's there. Here we move it to
//   DS_WIFI_LOCATION_DSI, which the ROM cache then skips. A file for another console or version of ds_wifi.h is ignored.
#include <string.h>
#include <nds/ndstypes.h>
#include <nds/memory.h>

#include "locations.h"
#include "tonccpy.h"
#include "../../../cardenginei/arm7/include/ds_wifi.h"

static bool isIntact(const DswHeader* core, const u32 addr) {
	const DslInfo* info = (const DslInfo*)(core + 1);
	return core->magic == DSW_MAGIC && core->startAddr == addr
		&& core->endAddr > addr && core->endAddr <= addr + DS_WIFI_SIZE && (core->endAddr & 3) == 0
		&& info->magic == DSL_MAGIC && info->coreSize <= core->endAddr - addr && info->coreSize <= DS_WIFI_BUFFERED_SIZE
		&& dswCalcSum(core) == info->sum;
}

// 3DS: Returns how much of the RAM from DS_WIFI_LOCATION must not be cleared.
u32 findDsWifi(void) {
	const DswHeader* core = (const DswHeader*)DS_WIFI_LOCATION;
	if (!isIntact(core, DS_WIFI_LOCATION)) return 0;

	const DslInfo* info = (const DslInfo*)(core + 1);
	toncset((u8*)core + info->coreSize, 0, core->endAddr - DS_WIFI_LOCATION - info->coreSize);
	return (core->endAddr - DS_WIFI_LOCATION + 31) & ~31;
}

// DSi: Only for DS mode. Returns whether the core is in place.
bool loadDsWifiDsi(const bool use) {
	const DswHeader* buffered = (const DswHeader*)DS_WIFI_BUFFERED_LOCATION;
	bool res = false;
	if (use && isIntact(buffered, DS_WIFI_LOCATION_DSI)) {
		const DslInfo* info = (const DslInfo*)(buffered + 1);
		tonccpy((u8*)DS_WIFI_LOCATION_DSI, buffered, info->coreSize);
		toncset((u8*)DS_WIFI_LOCATION_DSI + info->coreSize, 0, buffered->endAddr - DS_WIFI_LOCATION_DSI - info->coreSize);
		res = isIntact((const DswHeader*)DS_WIFI_LOCATION_DSI, DS_WIFI_LOCATION_DSI);
	}
	toncset((u8*)DS_WIFI_BUFFERED_LOCATION, 0, DS_WIFI_BUFFERED_SIZE);
	return res;
}
