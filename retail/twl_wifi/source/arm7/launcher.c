// SPDX-License-Identifier: GPL-3.0-or-later
/*
    Start without nds-bootstrap, see include/ds_wifi_twl.h. Does what nds-bootstrap does for its own host: Keeps the
    Wi-Fi chip accessible and makes the game call us once per frame and each time it updates its buttons, which is when
    the core gets its time (host.c). DSi titles, for example DSi-enhanced games in DSi mode, have WPA2 themselves and
    start without us.
*/

#include <string.h>
#include "types.h"
#include "launcher.h"
#include "ds_wifi_twl.h"

#define REG_VCOUNT      (*(vu16*)0x04000006)
#define REG_KEYINPUT    (*(vu16*)0x04000130)
#define REG_EXTKEYIN    (*(vu16*)0x04000136) // Bits 0-1: X, Y.
#define REG_SCFG_CLK    (*(vu16*)0x04004004)
#define REG_SCFG_EXT    (*(vu32*)0x04004008)
#define REG_SCFG_WL     (*(vu16*)0x04004020)
#define CLK_SDIO        (7u)                // The Wi-Fi chip doesn't answer with only bit 0.
#define EXT_RAM         (BIT(14) | BIT(15))
#define EXT_SDIO        BIT(19)
#define EXT_I2C         BIT(22)
#define EXT_GPIO        BIT(23)
#define EXT_OPEN        BIT(31)

#define HEADER          ((const u32*)0x027FFE00)
#define HEADER_ENTRY7   (0x34u / 4)
#define HEADER_ARM7     (0x38u / 4)
#define HEADER_ARM7SIZE (0x3Cu / 4)

// A jump to our function. The game's code can't reach our memory directly. DS games only know the first 4 MB and the
// last part of 0x02400000-0x027FFFFF, which is the same memory on a DS.
#define VENEER          ((vu32*)0x02E00000)
#define LDR_PC          (0xE51FF004u) // ldr pc, [pc, #-4]. Only for Arm code, the ARM7 can't switch to Thumb with it.
#define LDR_R12         (0xE59FC000u) // ldr r12, [pc]
#define BX_R12          (0xE12FFF1Cu)

#define RESET_FRAMES    (60u) // The game has copied the header by then.

typedef void (*KeysFunc)(u16 *extKeys, u16 value);

void launcherBoot(void);
void launcherArm7(void);
void launcherArm9(void);
void launcherReset(void);
void launcherKeysThumb(void);
u32 launcherMain(u32 *const newExt, const u32 ext, const u32 flags);
extern vu16 launcherKeysThumbPop[];
extern u32 __run_start__[], __data_end__[], __run_end__[]; // See linker_arm7.ld.

KeysFunc launcherNewKeys;
u32 launcherKeysReturn;

static bool g_sdk5;
static u32 *g_code;                      // Where the game's ARM7 code gets loaded. It runs at + g_toRuntime.
static s32 g_toRuntime;
static u32 *g_vblankHook;                // The replaced pointer in it.
static u32 g_keysHook;                   // See patchKeys().
static void (*g_vblank)(void), (*g_newVblank)(void);
static u32 g_entry;                      // Where the game starts.
static u32 *g_mirrorCheck = NULL;        // See patchMirrorCheck().
static u32 g_frames = 0;
static bool g_keysWritten = false;

// The rest is set by arm9/source/twl_wifi.c.
__attribute__((section(".info"), used)) DslInfo g_info =
{
	.magic = DSL_MAGIC,
	.boot  = (u32)launcherBoot,
	.start = (u32)launcherMain
};

static u32 calcSum(void)
{
	return dswCalcSum((const DswHeader*)__run_start__);
}

// Called by launcher.s after it has copied us here.
void launcherInstall(void)
{
	static const u32 entries[2] = {DSL_ARM7_ENTRY, DSL_ARM9_ENTRY};
	((vu32*)entries[0])[0] = LDR_PC;
	((vu32*)entries[0])[1] = (u32)launcherArm7;
	((vu32*)entries[1])[0] = LDR_PC;
	((vu32*)entries[1])[1] = (u32)launcherArm9;
}

static void waitLines(u32 lines)
{
	while(lines-- > 0)
	{
		const u32 line = REG_VCOUNT;
		while(REG_VCOUNT == line);
	}
}

// What the replaced instruction has done, and the other buttons for the game's ARM9 code.
static void writeKeys(u16 *const extKeys, const u16 value)
{
	*(vu16*)((u32)extKeys - 0x30) = REG_KEYINPUT;
	*(vu16*)extKeys = value;
	g_keysWritten = true;
}

static vu32* entryInHeader(void)
{
	return (vu32*)(g_sdk5 ? 0x02FFFE00 : 0x027FFE00) + HEADER_ENTRY7;
}

// For a soft reset the game loads its code again and then jumps to the address in the header. So make that our own.
static void hookReset(void)
{
	if(g_frames < RESET_FRAMES)
	{
		g_frames++;
		return;
	}

	vu32 *const entry = entryInHeader();
	const u32 addr = *entry;
	if(addr == (u32)launcherReset || addr < 0x02000000 || addr >= 0x03810000) return;
	g_entry = addr;
	*entry  = (u32)launcherReset;
}

static void vblank(void)
{
	g_vblank();
	hookReset();

	vu16 *const extKeys = (vu16*)(g_sdk5 ? 0x02FFFFA8 : 0x027FFFA8);
	if(g_keysHook == 0)     launcherNewKeys((u16*)extKeys, (*extKeys & ~0xC00) | (REG_EXTKEYIN & 3)<<10);
	else if(!g_keysWritten) *(vu16*)((u32)extKeys - 0x30) = REG_KEYINPUT; // The ARM9 may already read this.
}

// The start and end of OS_IrqHandler(). Behind it are the runtime addresses of the table with the functions for all
// interrupts and of the next function. That tells us where the table is before the game has copied everything.
static u32* findVblank(u32 *const code, const u32 words, s32 *const toRuntime)
{
	for(u32 i = 0; i + 64 < words; i++)
	{
		if(code[i] != 0xE92D4000 || code[i + 1] != 0xE3A0C301 || code[i + 2] != 0xE28CCE21) continue;
		for(u32 j = i + 3; j < i + 50; j++)
		{
			if(code[j] != 0xE12FFF10) continue; // bx r0

			const u32 table = code[j + 1], next = code[j + 2];
			if(next < 0x037F0000 || next >= 0x03810000 || table < 0x037F0000 || table >= 0x03810000) return NULL;
			const u32 pos = j + 3 + (s32)(table - next) / 4;
			if((table & 3) != 0 || pos >= words) return NULL;
			const u32 func = code[pos];
			if(func < 0x037F0000 || func >= 0x03810000) return NULL;
			*toRuntime = next - (u32)&code[j + 3];
			return &code[pos];
		}
	}
	return NULL;
}

static bool patchKeysArm(u32 *const instr, const s32 toRuntime)
{
	VENEER[0] = LDR_R12;
	VENEER[1] = BX_R12;
	VENEER[2] = (u32)launcherNewKeys;

	const s32 distance = (s32)((u32)VENEER - ((u32)instr + toRuntime + 8)) / 4;
	if(distance < -0x800000 || distance >= 0x800000) return false;
	*instr = 0xEB000000 | (distance & 0xFFFFFF); // bl
	return true;
}

// strh r1, [r0]; pop {...}; pop {r3}; bx r3; nop
static bool patchKeysThumb(u16 *const instr)
{
	if((((u32)instr + 2) & 3) != 0 || (instr[1] & 0xFF00) != 0xBC00 || instr[2] != 0xBC08 || instr[3] != 0x4718) return false;

	launcherKeysThumbPop[0] = instr[1];
	instr[0] = 0x46C0; // nop
	instr[1] = 0x4B00; // ldr r3, [pc, #0]
	instr[2] = 0x4718; // bx r3
	const u32 func = (u32)launcherKeysThumb | 1;
	memcpy(&instr[3], &func, 4);
	return true;
}

// The game's function that reads X, Y and the pen on the ARM7 and writes them for the ARM9. Returns the position of the
// addresses behind it or 0.
static u32 patchKeys(u32 *const code, const u32 words, const s32 toRuntime)
{
	for(u32 i = 16; i + 1 < words; i++)
	{
		if(code[i] != 0x04000136 || (code[i + 1] != 0x027FFFA8 && code[i + 1] != 0x02FFFFA8)) continue;

		for(u32 *instr = &code[i - 1]; instr > &code[i - 10]; instr--)
			if(*instr == 0xE1C010B0 && patchKeysArm(instr, toRuntime)) return i; // strh r1, [r0]
		for(u16 *instr = (u16*)&code[i] - 4; instr > (u16*)&code[i] - 14; instr--)
			if(*instr == 0x8001 && patchKeysThumb(instr)) return i;              // The same in Thumb
	}
	return 0;
}

static bool usesSdk5(const u32 *const code, const u32 words)
{
	for(u32 i = 0; i + 1 < words; i++)
		if(code[i] == 0x04000136 && code[i + 1] == 0x02FFFFA8) return true;
	return false;
}

// The start code of the game's ARM7 tests whether 0x02400000 is a mirror of 0x02000000, and stores the result at
// 0x027FFFFA for both processors. It is a mirror on a DS (4 MB) but not on an IS-NITRO debugger (8 MB). We keep the
// 32 MB of the 3DS on for our program, so the game would believe it runs on a debugger, and with that changes how it
// uses its memory. Some games then show broken graphics, or depend on what is left in RAM above 4 MB. So make the
// function always report a DS, like nds-bootstrap does (patchMirrorCheck()). Returns its position or NULL.
static void writeMirrorCheck(u32 *const func)
{
	static const u32 code[5] =
	{
		0xE3A01001, // mov r1, #1
		0xE59F2004, // ldr r2, =0x027FFFFA
		0xE1C210B0, // strh r1, [r2]
		0xE12FFF1E, // bx lr
		0x027FFFFA
	};
	memcpy(func, code, sizeof(code));
}

static u32* patchMirrorCheck(u32 *const code, const u32 words)
{
	for(u32 i = 8; i < words; i++)
	{
		if(code[i] != 0x027FFFFA) continue;

		// The function ends before its constants, and the previous one with bx lr.
		u32 start = i - 4;
		while(start > 1 && start + 40 > i && code[start - 1] != 0xE12FFF1E) start--;
		if(code[start - 1] != 0xE12FFF1E) return NULL;
		// It must load this constant with ldr rX, [pc, #x].
		bool loads = false;
		for(u32 j = start; j < i && !loads; j++)
			loads = (code[j] & 0xFFFF0000) == 0xE59F0000 && j + 2 + (code[j] & 0xFFF) / 4 == i;
		if(!loads) return NULL;

		writeMirrorCheck(&code[start]);
		return &code[start];
	}
	return NULL;
}

static bool prepare(const u32 *const header)
{
	if(calcSum() != g_info.sum) return false; // Something has overwritten us.

	u32 *const code = (u32*)header[HEADER_ARM7];
	const u32 size  = header[HEADER_ARM7SIZE];
	if(((u32)code & 3) != 0 || (u32)code < 0x02000000 || (u32)code >= 0x03810000 || size < 0x1000 || size > 0x50000) return false;

	const u32 words = size / 4;
	g_code       = code;
	g_vblankHook = findVblank(code, words, &g_toRuntime);
	if(g_vblankHook == NULL) return false;
	g_sdk5 = usesSdk5(code, words);
	if(!g_sdk5) g_mirrorCheck = patchMirrorCheck(code, words);

	DswHostConfig config =
	{
		.sdk5   = g_sdk5,
		.vblank = vblank,
		.keys   = writeKeys
	};
	hostInit(&config);
	if(!hostHasNetworks()) return false;

	launcherNewKeys = config.newKeys;
	g_newVblank     = config.newVblank;
	g_vblank        = (void (*)(void))*g_vblankHook;
	*g_vblankHook   = (u32)g_newVblank;
	// Not needed for most buttons, see vblank().
	g_keysHook      = patchKeys(code, words, g_toRuntime);
	return true;
}

// Called by launcher.s after a soft reset, when the original code was loaded again and before it starts. Returns its
// address. The memory and the connection are still there.
u32 launcherRestart(void)
{
	*entryInHeader() = g_entry;
	g_frames      = 0;
	g_keysWritten = false;
	hostReset();

	if(*g_vblankHook == (u32)g_vblank) // Not another game.
	{
		*g_vblankHook = (u32)g_newVblank;
		// Only look at the known position: These start at word 16.
		u32 *const keys = g_code + g_keysHook - 16;
		if(g_keysHook != 0)       patchKeys(keys, 18, g_toRuntime);
		if(g_mirrorCheck != NULL) writeMirrorCheck(g_mirrorCheck); // The original code is back.
	}
	return g_entry;
}

static void enableWifi(void)
{
	REG_SCFG_WL   = 1;
	REG_SCFG_CLK |= CLK_SDIO;
	waitLines(160);
}

// Called by launcher.s before Nintendo's program starts anything that isn't a DS game. Returns the new value for SCFG_EXT.
// DSi titles start without us: DSi-enhanced games have WPA2 themselves in DSi mode. We stay in memory for nds-bootstrap.
u32 launcherTitle(const u32 ext, const u32 flags)
{
	(void)flags;
	return ext;
}

// Called by launcher.s instead of the game. ext and flags come from Nintendo's program, see there. newExt is set by the
// caller when nobody needs our memory anymore. Returns LAUNCHER_OK or LAUNCHER_FAILED.
u32 launcherMain(u32 *const newExt, const u32 ext, const u32 flags)
{
	const u32 oldExt = REG_SCFG_EXT;
	const u32 ourExt = ext | EXT_RAM | EXT_OPEN | EXT_SDIO | EXT_I2C | EXT_GPIO;
	REG_SCFG_EXT = ourExt;
	if(!prepare(HEADER))
	{
		REG_SCFG_EXT = oldExt;
		*newExt = (flags & BIT(31)) != 0 ? oldExt : ext & ~EXT_RAM; // Like without us.
		return LAUNCHER_FAILED;
	}

	enableWifi();
	*newExt = ourExt;
	return LAUNCHER_OK;
}
