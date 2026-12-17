// SPDX-License-Identifier: GPL-3.0-or-later
// Remote input over Wi-Fi. Luma3DS (https://github.com/jsillick/Luma3DS) puts the program for it ("core") into the extra
// RAM of the 3DS before we get started, if InputRedirection is on. In DS mode the card engine uses it (ds_remote_host.h).
// In DSi mode the card engine has no space left, so the core does everything itself and we only put it in front of 2
// functions of the card engine.
#include <string.h>
#include <nds/ndstypes.h>
#include <nds/memory.h>

#include "locations.h"
#include "tonccpy.h"
#include "debug_file.h"
#include "cardengine_header_arm7.h"
#include "../../../cardenginei/arm7/include/ds_remote.h"

#define core ((const DsrHeader*)REMOTE_INPUT_LOCATION)

typedef void (*KeysFunc)(u16* extKeys, u16 value);

// The card engine's functions for the buttons (ARM and Thumb) load the address of the real one with their first
// instruction: ldr r12/r3, [pc, #x]
static u32* keysLiteral(const cardengineArm7* ce7) {
	const u32 addr = (u32)ce7->patches->patchKeyInputs;
	const u32 instr = *(u32*)addr;
	if ((instr & 0xFF7FF000) != 0xE51FC000) return NULL;
	const u32 offset = instr & 0xFFF;
	return (u32*)(addr + 8 + ((instr & BIT(23)) ? offset : -offset)); // The assembler writes 0 as -0.
}

static u32* keysLiteralThumb(const cardengineArm7* ce7) {
	const u32 addr = (u32)ce7->patches->patchKeyInputsThumb & ~1;
	const u16 instr = *(u16*)addr;
	return (instr & 0xFF00) == 0x4B00 ? (u32*)(((addr + 4) & ~3) + (instr & 0xFF) * 4) : NULL;
}

static bool isIntact(void) {
	const DslInfo* info = (const DslInfo*)(core + 1);
	return core->magic == DSR_MAGIC && core->startAddr == REMOTE_INPUT_LOCATION && core->hostMagic == DSR_HOST_MAGIC
		&& core->endAddr > REMOTE_INPUT_LOCATION && core->endAddr < dev_CACHE_ADRESS_START_TWLSDK_SMALL && (core->endAddr & 3) == 0
		&& info->magic == DSL_MAGIC && info->coreSize <= core->endAddr - REMOTE_INPUT_LOCATION
		&& info->firmwareSize <= dev_CACHE_ADRESS_START_TWLSDK_SMALL - core->endAddr // 0 since Luma3DS stopped adding it
		&& dsrCalcSum(core) == info->sum;
}

// Returns how much of the RAM from REMOTE_INPUT_LOCATION must not be cleared.
u32 findRemoteInput(void) {
	if (!isIntact()) return 0;

	const DslInfo* info = (const DslInfo*)(core + 1);
	toncset((u8*)core + info->coreSize, 0, core->endAddr - REMOTE_INPUT_LOCATION - info->coreSize);
	// The core restarts the Wi-Fi firmware that is still in the chip. Older versions of Luma3DS also put a copy behind the
	// core, which is kept so that the sum stays valid, but not used.
	return (core->endAddr + info->firmwareSize - REMOTE_INPUT_LOCATION + 31) & ~31;
}

// Only for DSi mode.
void startRemoteInput(cardengineArm7* ce7, const tNDSHeader* ndsHeader, const bool sdk5) {
	if (!isIntact()) return;

	u32* literal = keysLiteral(ce7);
	u32* literalThumb = keysLiteralThumb(ce7);
	if (literal == NULL || literalThumb == NULL || *literal != *literalThumb) {
		dbg_printf("Remote input: Not compatible\n");
		return;
	}

	DsrHostConfig config = {
		.sdk5   = sdk5,
		.arm9   = ndsHeader->arm9destination,
		.vblank = (void*)ce7->intr_vblank_orig_return,
		.keys   = (KeysFunc)*literal,
		.valueBits = &ce7->valueBits,
		.saveTimer = ce7->patches->saveTimer,
		.menu      = (DsrMenu*)ce7->patches->remoteMenu
	};
	core->hostInit(&config);

	ce7->intr_vblank_orig_return = (u32)config.newVblank;
	*literal      = (u32)config.newKeys;
	*literalThumb = (u32)config.newKeys;
	dbg_printf("Remote input started\n");
}
