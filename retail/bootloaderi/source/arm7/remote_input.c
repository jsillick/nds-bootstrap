// SPDX-License-Identifier: GPL-3.0-or-later
// Loads DSREMOTE.BIN (ds-remote-input) for games in DSi mode. The card engine for this mode has no space left, so the
// core does everything itself and we only put it in front of 2 functions of the card engine.
#include <string.h>
#include <nds/ndstypes.h>
#include <nds/memory.h>

#include "my_fat.h"
#include "locations.h"
#include "tonccpy.h"
#include "debug_file.h"
#include "cardengine_header_arm7.h"
#include "../../../cardenginei/arm7/include/ds_remote.h"

#define FILE_MAGIC 0x46525344 // "DSRF"

typedef struct {
	u32 magic;
	u32 coreSize;
	u32 firmwareSize;
	u32 unused;
} RemoteInputFile; // Followed by the core and the firmware.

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

void loadRemoteInput(cardengineArm7* ce7, const tNDSHeader* ndsHeader, const bool sdk5, const bool bootstrapOnFlashcard) {
	aFile file;
	// Luma3DS creates this file if InputRedirection is off.
	getBootFileCluster(&file, "DSREMOTE.OFF", bootstrapOnFlashcard);
	if (file.firstCluster != CLUSTER_FREE) return;
	getBootFileCluster(&file, "DSREMOTE.BIN", bootstrapOnFlashcard);
	if (file.firstCluster == CLUSTER_FREE) return;

	RemoteInputFile info;
	fileRead((char*)&info, &file, 0, sizeof(info));
	if (info.magic != FILE_MAGIC || info.coreSize > 0x10000 || info.firmwareSize > 0x8000) return;

	const DsrHeader* core = (DsrHeader*)REMOTE_INPUT_LOCATION;
	fileRead((char*)core, &file, sizeof(info), info.coreSize);

	u32* literal = keysLiteral(ce7);
	u32* literalThumb = keysLiteralThumb(ce7);
	if (core->magic != DSR_MAGIC || core->startAddr != REMOTE_INPUT_LOCATION || core->hostMagic != DSR_HOST_MAGIC
	 || core->endAddr + info.firmwareSize > dev_CACHE_ADRESS_START_TWLSDK_SMALL
	 || literal == NULL || literalThumb == NULL || *literal != *literalThumb) {
		dbg_printf("Remote input: Not compatible\n");
		toncset((u8*)REMOTE_INPUT_LOCATION, 0, info.coreSize);
		return;
	}

	toncset((u8*)core + info.coreSize, 0, core->endAddr - core->startAddr - info.coreSize);
	fileRead((char*)core->endAddr, &file, sizeof(info) + info.coreSize, info.firmwareSize);
	core->shared->firmware     = (const u8*)core->endAddr;
	core->shared->firmwareSize = info.firmwareSize;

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
	dbg_printf("Remote input loaded\n");
}
