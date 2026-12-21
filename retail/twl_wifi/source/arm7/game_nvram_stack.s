@ SPDX-License-Identifier: GPL-3.0-or-later
@ The entries of our functions in front of the game's flash functions (see game_nvram.c). The game calls them on its SPI
@ thread, whose stack is too small for us: The game froze when building the virtual slots on it. So they switch to our
@ own stack first. Only the SPI thread calls them and never two at a time, so one stack is enough. A thread switch in
@ between saves and restores sp with the rest.

#include "wifi/game_nvram.h"

.arm
.section .text.gameNvramEntries, "ax", %progbits
.align 2

#define ENTRY(name, hook) \
	.global name; \
	.type name, %function; \
name: \
	ldr r3, =hook; \
	b ownStack

ENTRY(gameNvramEntryRead, hookRead)
ENTRY(gameNvramEntryFastRead, hookFastRead)
ENTRY(gameNvramEntryWrite, hookWrite)
ENTRY(gameNvramEntryProgram, hookProgram)

@ r0-r2: the game's arguments, r3: our function.
ownStack:
	ldr r12, =g_gameNvramGameSp
	str sp, [r12]
	ldr sp, =g_gameNvramStack + GAME_NVRAM_STACK_SIZE
	push {r4, lr}
	mov lr, pc
	bx r3
	pop {r4, lr}
	ldr r12, =g_gameNvramGameSp
	ldr sp, [r12]
	bx lr

.pool
