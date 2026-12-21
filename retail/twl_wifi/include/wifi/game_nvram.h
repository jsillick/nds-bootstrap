// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Our own stack for the functions in front of the game's flash functions, see game_nvram_stack.s.
#define GAME_NVRAM_STACK_SIZE (1024)

#ifndef __ASSEMBLER__
#include "types.h"

#ifdef __cplusplus
extern "C"
{
#endif

// The networks of System Settings as the game's Nintendo WFC connections 1-3, see game_nvram.c.

typedef void (*GameNvramRead)(u32 addr, u32 size, u8 *buf);

enum
{
	GAME_NVRAM_PASS   = 0, // Not the DS slots: Write as it is.
	GAME_NVRAM_DROP   = 1, // Only the virtual slot changes.
	GAME_NVRAM_MERGED = 2  // Write the real page with the new WFC user ID instead.
};

// Called through gameNetCheck() once per frame while modern Wi-Fi is on. Finds and changes the
// functions a part at a time, and again after a soft reset.
void gameNvramCheck(const bool haveNetworks);

// Parts of gameNvramCheck() and of the hooks it installs.
s32 gameNvramFind(const u32 *const code, const u32 words, const u32 cmd);
bool gameNvramMakeTrampoline(u32 *const t, const u32 *const code);
void gameNvramLoad(const GameNvramRead read);
void gameNvramPatchRead(const u32 addr, u8 *const buf, const u32 size);
u32 gameNvramFilterWrite(const GameNvramRead read, const u32 addr, const u8 *const data, u32 size, u8 *const merged,
                         u32 *const pageAddr);

#ifdef __cplusplus
}
#endif
#endif // __ASSEMBLER__
