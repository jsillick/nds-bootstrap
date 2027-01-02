// SPDX-License-Identifier: GPL-3.0-or-later
// Remote input for DS games in DSi mode, only on the 3DS: with the DSi WiFi binaries (DSI_WIFI), or Pokémon Gen 5, which has
// its own driver for the Wi-Fi chip. The loader has put sd:/_nds/pokemon-input-redirection.bin
// (https://github.com/jsillick/pokemon-input-redirection) at DS_WIFI_BUFFERED_LOCATION if the game is supported and remote
// input is on. It changes the binary or driver so that both use the same connection, and does everything else itself. We
// only put it in front of 2 functions of the card engine.
#include <string.h>
#include <nds/ndstypes.h>
#include <nds/memory.h>

#include "locations.h"
#include "tonccpy.h"
#include "debug_file.h"
#include "cardengine_header_arm7.h"
#include "../../../cardenginei/arm7/include/ds_remote.h"

typedef void (*KeysFunc)(u16* extKeys, u16 value);

static bool isUsable(const DsrHeader* core) {
	return core->magic == DSR_MAGIC && core->hostMagic == DSR_HOST_MAGIC && core->startAddr == REMOTE_INPUT_LOCATION
		&& core->endAddr > REMOTE_INPUT_LOCATION && core->endAddr <= REMOTE_INPUT_LOCATION + REMOTE_INPUT_SIZE;
}

// Moves it into place. Returns how much of the RAM from REMOTE_INPUT_LOCATION must not be cleared, 0 without it.
u32 findRemoteInput(void) {
	const DsrHeader* buffered = (const DsrHeader*)DS_WIFI_BUFFERED_LOCATION;
	if (!isUsable(buffered)) return 0;

	const u32 end = (buffered->endAddr + 31) & ~31;
	tonccpy((u8*)REMOTE_INPUT_LOCATION, buffered, DS_WIFI_BUFFERED_CORE_SIZE);
	toncset((u8*)REMOTE_INPUT_LOCATION + DS_WIFI_BUFFERED_CORE_SIZE, 0, end - REMOTE_INPUT_LOCATION - DS_WIFI_BUFFERED_CORE_SIZE);
	toncset((u8*)DS_WIFI_BUFFERED_LOCATION, 0, DS_WIFI_BUFFERED_SIZE);
	return end - REMOTE_INPUT_LOCATION;
}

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

void startRemoteInput(cardengineArm7* ce7, const tNDSHeader* ndsHeader, const bool sdk5) {
	const DsrHeader* core = (const DsrHeader*)REMOTE_INPUT_LOCATION;
	u32* literal = keysLiteral(ce7);
	u32* literalThumb = keysLiteralThumb(ce7);
	if (!isUsable(core) || literal == NULL || literalThumb == NULL || *literal != *literalThumb) {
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
	if (config.newVblank == NULL) { // It doesn't know the binary.
		dbg_printf("Remote input: Unknown DSi WiFi binary or game\n");
		return;
	}

	ce7->intr_vblank_orig_return = (u32)config.newVblank;
	*literal      = (u32)config.newKeys;
	*literalThumb = (u32)config.newKeys;
	dbg_printf("Remote input loaded\n");
}
