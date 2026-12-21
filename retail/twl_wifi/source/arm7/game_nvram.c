// SPDX-License-Identifier: GPL-3.0-or-later AND Apache-2.0
// SPDX-FileCopyrightText: John Adler (gen4-wpa, https://github.com/adlerjohn/gen4-wpa)
// Parts are based on gen4-wpa under the Apache License 2.0 (LICENSES/Apache-2.0.txt) and were changed for the 3DS.
/*
    The networks of System Settings as the game's Nintendo WFC connections 1-3.

    DS games only know the 3 DS connection slots in the firmware flash, which hold open or WEP networks. The networks
    of the 3DS (and connections 4-6 of the DSi) are in 3 other slots next to them, where we read them for our
    connection (see loadNetworks() in host.c). The game reads its slots on the ARM7 with the NitroSDK functions for the
    flash, so we put our own functions in front of them:

    - Reads of the 3 DS slots return made up ("virtual") ones: connection n of the game is always connection n of
      System Settings, empty where that one is. The game's own DS connections aren't shown, so networks are only
      managed in System Settings. Everything else comes from there too: IP address, gateway, subnet, DNS servers and
      MTU. The WEP keys are always empty and every network appears as an open one. The game only uses them to find the
      network by name, the security is done by us.
    - Bytes 0xF0-0xFD (the WFC user ID: friend codes) always come from the real slot.
    - Writes change the virtual slots, so the game's check after writing works. Only the WFC user ID goes to the real
      DS slot, so the networks of System Settings never change. Other changes made in the game's Nintendo WFC Settings
      last until the game is restarted.
    - Without any network in System Settings nothing changes.

    The functions are found by the command they send to the flash. All games we looked at have them in this form:
    Pokemon Diamond, Pearl, Platinum, HeartGold, SoulSilver, Black, White, Black 2 and White 2.

    The slots and the virtual view are based on apcfg.c of gen4-wpa, which does
    the same with a patch of the game.
*/

#include <string.h>
#include "types.h"
#include "platform.h"
#include "wifi/game_nvram.h"

#ifndef GN_TEST
typedef u32 GnWord;
#define REG_IME            (*(vu32*)0x04000208)
#define GN_ADDR(ptr)       ((u32)(ptr))
#define GN_PTR(addr)       ((void*)(addr))
#endif

#define PAGE_SIZE        (0x100u)
#define TWL_SLOT_SIZE    (0x200u)
#define NUM_SLOTS        (3u)

// In a slot.
#define AP_SSID          (0x40u)
#define AP_WEP_KEYS      (0x80u)
#define AP_IP            (0xC0u)  // IP address, gateway, then 0: automatic.
#define AP_DNS           (0xC8u)  // Primary and secondary DNS server, 0: automatic.
#define AP_SUBNET        (0xD0u)  // Subnet mask as number of bits.
#define AP_IP_END        (0xD1u)
#define AP_WEP_MODE      (0xE6u)
#define AP_STATUS        (0xE7u)  // DS: 00 normal, 01 AOSS, FF unused. DSi: 00 open/WEP, 10 WPA, 13 WPS+WPA, FF unused.
#define AP_SSID_LENGTH   (0xE8u)  // DSi only.
#define AP_MTU           (0xEAu)
#define AP_CONFIGURED    (0xEFu)
#define AP_UID_START     (0xF0u)  // WFC user ID.
#define AP_UID_END       (0xFEu)
#define AP_CRC           (0xFEu)
#define AP_TWL_WPA_TYPE  (0x181u) // 4-7: WPA/WPA2 with TKIP/AES.

// SPI commands of the flash.
#define CMD_READ         (0x03u)
#define CMD_FAST_READ    (0x0Bu)
#define CMD_PAGE_WRITE   (0x0Au)
#define CMD_PAGE_PROGRAM (0x02u)

#define SCAN_WORDS       (2048u) // Per call.
#define LDR_R12          (0xE59FC000u) // ldr r12, [pc]
#define BX_R12           (0xE12FFF1Cu)
#define LDR_PC           (0xE51FF004u) // ldr pc, [pc, #-4]

typedef void (*FlashFunc)(u32 addr, u32 size, u8 *buf);

enum { F_READ, F_FAST_READ, F_WRITE, F_PROGRAM, F_COUNT };
static const u8 g_cmds[F_COUNT] = {CMD_READ, CMD_FAST_READ, CMD_PAGE_WRITE, CMD_PAGE_PROGRAM};

// The replaced instructions of each function, then a jump behind them, then a literal for a moved "ldr rX, [pc, #n]".
static u32 g_trampoline[F_COUNT][6];
static u32 *g_entry[F_COUNT];

// The virtual view. Static, not on the stack, which is small (see game_nvram_stack.s).
static struct
{
	bool loaded, virtualize;
	u32 dsBase;                       // First DS slot.
	u8 page[NUM_SLOTS][PAGE_SIZE];
} g_view;
static u8 g_buf[TWL_SLOT_SIZE];
static u8 g_real[NUM_SLOTS][PAGE_SIZE];

// Scanning.
static u32 g_range = 0, g_pos = 0;
static bool g_done = false;

// ---------------------------------------------------------------------------------------------------------------------
// Finding and patching the functions.
// ---------------------------------------------------------------------------------------------------------------------

// The start of the function that sends cmd: "mov rX, #0x8900" (SPI on, hold chip select, flash, 4 MHz), then within 4
// instructions "mov rY, #cmd". Returns its index or -1.
s32 gameNvramFind(const u32 *const code, const u32 words, const u32 cmd)
{
	for(u32 i = 0; i < words; i++)
	{
		if((code[i] & 0xFFF0FFFFu) != 0xE3A00C89u) continue;
		bool found = false;
		for(u32 j = 1; j <= 4 && i + j < words && !found; j++) found = (code[i + j] & 0xFFF0FFFFu) == (0xE3A00000u | cmd);
		if(!found) continue;
		// The start: stmdb sp!, {..., lr}.
		for(u32 k = 0; k < 48 && k <= i; k++)
			if((code[i - k] & 0xFFFF4000u) == 0xE92D4000u) return (s32)(i - k);
		return -1;
	}
	return -1;
}

static bool isPcRelativeLdr(const u32 instr)
{
	return (instr & 0x0F7F0000u) == 0x051F0000u && (instr>>28) == 0xE; // ldr rX, [pc, #+-n]
}

// Instructions that can be moved: Nothing that reads pc except "ldr rX, [pc, #n]", no branches.
static bool canMove(const u32 instr)
{
	if((instr & 0x0E000000u) == 0x0A000000u) return false;              // b, bl
	if((instr & 0x0FFFFFF0u) == 0x012FFF10u) return false;              // bx
	if(isPcRelativeLdr(instr)) return true;
	return ((instr>>16) & 0xF) != 15 && (instr & 0xF) != 15 && ((instr>>12) & 0xF) != 15;
}

// Fills the trampoline for the function at code. Only one of the 3 may be a pc relative load.
bool gameNvramMakeTrampoline(u32 *const t, const u32 *const code)
{
	if((code[0] & 0xFFFF4000u) != 0xE92D4000u) return false;
	u32 literals = 0;
	for(u32 i = 0; i < 3; i++)
	{
		if(!canMove(code[i])) return false;
		if(!isPcRelativeLdr(code[i]))
		{
			t[i] = code[i];
			continue;
		}
		if(++literals > 1) return false;
		const u32 offset = code[i] & 0xFFF;
		const GnWord literal = GN_ADDR(&code[i]) + 8 + ((code[i] & BIT(23)) ? offset : -offset);
		t[5] = *(const u32*)GN_PTR(literal);
		t[i] = 0xE59F0000u | (code[i] & 0xF000u) | (20 - (i * 4 + 8)); // ldr rX, [pc, #n] to t[5]
	}
	t[3] = LDR_PC;
	t[4] = GN_ADDR(&code[3]);
	return true;
}

static void patch(const u32 index, u32 *const code, const GnWord hook)
{
	const u32 ime = REG_IME;
	REG_IME = 0;
	code[0] = LDR_R12;
	code[1] = BX_R12;
	code[2] = hook;
	REG_IME = ime;
	g_entry[index] = code;
}

// ---------------------------------------------------------------------------------------------------------------------
// The virtual slots.
// ---------------------------------------------------------------------------------------------------------------------

static u16 crc16(const u8 *data, u32 size)
{
	u32 crc = 0;
	while(size-- > 0)
	{
		crc ^= *data++;
		for(u32 i = 0; i < 8; i++) crc = crc>>1 ^ (crc & 1 ? 0xA001 : 0);
	}
	return crc;
}

static void setCrc(u8 *const page)
{
	const u16 crc = crc16(page, AP_CRC);
	page[AP_CRC]     = crc;
	page[AP_CRC + 1] = crc>>8;
}

static bool crcOk(const u8 *const page)
{
	return crc16(page, AP_CRC) == (page[AP_CRC] | page[AP_CRC + 1]<<8);
}

static bool allBytes(const u8 *p, u32 size, const u8 val)
{
	while(size-- > 0) if(*p++ != val) return false;
	return true;
}

// The same check as loadNetworks() in host.c: WPA2 (5, 7) and WPA (4, 6) with a finished key, or open/WEP.
static bool isTwlSlot(const u8 *const p)
{
	if(allBytes(p, TWL_SLOT_SIZE, 0) || allBytes(p, TWL_SLOT_SIZE, 0xFF) || !crcOk(p) || !crcOk(p + PAGE_SIZE)) return false;
	if(p[AP_STATUS] == 0xFF || p[AP_CONFIGURED] == 0 || p[AP_WEP_MODE] > 7) return false;
	const u32 len = p[AP_SSID_LENGTH];
	return len > 0 && len <= 32;
}

// The virtual DS slot from a slot of System Settings: Its IP settings, DNS servers and MTU as they are, always as an open
// network (WEP keys and mode empty), and the WFC user ID of the real DS slot.
static void makePage(u8 *const out, const u8 *const src, const u32 index, const u8 *const real)
{
	memset(out, 0, PAGE_SIZE);
	memcpy(out + AP_SSID, src + AP_SSID, src[AP_SSID_LENGTH]);
	memcpy(out + AP_IP, src + AP_IP, AP_IP_END - AP_IP);
	out[AP_MTU]        = src[AP_MTU];
	out[AP_MTU + 1]    = src[AP_MTU + 1];
	out[AP_STATUS]     = 0;
	out[AP_CONFIGURED] = BIT(index);
	memcpy(out + AP_UID_START, real + AP_UID_START, AP_UID_END - AP_UID_START);
	setCrc(out);
}

static void emptyPage(u8 *const out, const u8 *const real)
{
	memset(out, 0, PAGE_SIZE);
	out[AP_STATUS] = 0xFF;
	memcpy(out + AP_UID_START, real + AP_UID_START, AP_UID_END - AP_UID_START);
	setCrc(out);
}

void gameNvramLoad(const GameNvramRead read)
{
	g_view.loaded = true;
	g_view.virtualize = false;

	u8 ptr[2];
	read(0x20, 2, ptr);
	const u32 user = (ptr[0] | ptr[1]<<8) * 8;
	// 3DS and DSi: 128 KB flash, user settings at 0x1FE00. Anything else is left alone.
	if(user < 0xA00 || user >= 0x20000) return;
	g_view.dsBase = user - 0x400;
	const u32 twlBase = user - 0xA00;

	read(g_view.dsBase, sizeof(g_real), &g_real[0][0]);
	// Connection n of the game is connection n of System Settings (4-6 on the DSi), empty if that one is.
	u32 num = 0;
	for(u32 i = 0; i < NUM_SLOTS; i++)
	{
		read(twlBase + i * TWL_SLOT_SIZE, TWL_SLOT_SIZE, g_buf);
		if(isTwlSlot(g_buf))
		{
			makePage(g_view.page[i], g_buf, i, g_real[i]);
			num++;
		}
		else emptyPage(g_view.page[i], g_real[i]);
	}
	memset(g_buf, 0, sizeof(g_buf)); // Holds a key.
	if(num == 0) return;
	g_view.virtualize = true;
}

void gameNvramPatchRead(const u32 addr, u8 *const buf, const u32 size)
{
	if(!g_view.virtualize) return;
	const u32 start = g_view.dsBase, end = start + NUM_SLOTS * PAGE_SIZE;
	if(addr + size <= start || addr >= end) return;

	const u32 from = addr > start ? addr : start;
	const u32 to = addr + size < end ? addr + size : end;
	memcpy(buf + (from - addr), &g_view.page[0][0] + (from - start), to - from);
}

u32 gameNvramFilterWrite(const GameNvramRead read, const u32 addr, const u8 *const data, u32 size, u8 *const merged,
                         u32 *const pageAddr)
{
	if(!g_view.virtualize) return GAME_NVRAM_PASS;
	const u32 start = g_view.dsBase, end = start + NUM_SLOTS * PAGE_SIZE;
	if(addr + size <= start || addr >= end) return GAME_NVRAM_PASS;
	if(addr < start) return GAME_NVRAM_PASS; // Writes never cross a page, so this isn't the game's WFC settings.

	const u32 page = (addr - start) / PAGE_SIZE;
	const u32 offset = addr - start - page * PAGE_SIZE;
	if(offset + size > PAGE_SIZE) size = PAGE_SIZE - offset;

	// The game checks what it wrote, so the view must show it.
	memcpy(g_view.page[page] + offset, data, size);

	// Only the WFC user ID is kept in the real slot.
	const u32 from = offset > AP_UID_START ? offset : AP_UID_START;
	const u32 to = offset + size < AP_UID_END ? offset + size : AP_UID_END;
	if(from >= to) return GAME_NVRAM_DROP;
	*pageAddr = start + page * PAGE_SIZE;
	read(*pageAddr, PAGE_SIZE, merged);
	// The game writes the whole slot each time. Only write the flash if something really changes.
	if(memcmp(merged + from, g_view.page[page] + from, to - from) == 0) return GAME_NVRAM_DROP;
	memcpy(merged + from, g_view.page[page] + from, to - from);
	setCrc(merged);
	return GAME_NVRAM_MERGED;
}

// ---------------------------------------------------------------------------------------------------------------------
// Our functions in front of the game's ones. In its SPI thread, which has a small stack.
// ---------------------------------------------------------------------------------------------------------------------

#ifndef GN_TEST
// The trampolines are ARM code in a data array. Called directly, gcc turns the call into a "bl g_trampoline", which
// stays in Thumb from our Thumb functions. Hiding the address makes it an indirect call with bx, which switches to ARM.
static inline FlashFunc orig(const u32 index)
{
	u32 addr = (u32)g_trampoline[index];
	__asm__("" : "+r"(addr));
	return (FlashFunc)addr;
}
#define ORIG(index)  orig(index)
#define HOOK_ATTR    __attribute__((target("arm"), noinline, used))
#else
static FlashFunc g_testFuncs[F_COUNT];
#define ORIG(index)  g_testFuncs[index]
#define HOOK_ATTR    static
#endif

// The real DS slots as read by gameNvramCheck(), for merging the WFC user ID. Anything else isn't needed.
static void readReal(const u32 addr, const u32 size, u8 *const buf)
{
	const u32 start = g_view.dsBase;
	if(addr >= start && addr + size <= start + sizeof(g_real)) memcpy(buf, &g_real[0][0] + (addr - start), size);
	else memset(buf, 0xFF, size);
}

// No flash access of our own here: More than the game's own one in its SPI thread froze Platinum on the console (the
// next read of the game never finished). The view is made before the functions are changed, see gameNvramCheck().
HOOK_ATTR void hookRead(const u32 addr, const u32 size, u8 *const buf)
{
	ORIG(F_READ)(addr, size, buf);
	gameNvramPatchRead(addr, buf, size);
}

HOOK_ATTR void hookFastRead(const u32 addr, const u32 size, u8 *const buf)
{
	ORIG(F_FAST_READ)(addr, size, buf);
	gameNvramPatchRead(addr, buf, size);
}

// Page program only works on an erased page. These games have no erase, so both write the whole page. The merged page
// is written with page write, which erases first. Both are started after "write enable", like the original.
static void write(const u32 index, const u32 addr, const u32 size, u8 *const data)
{
	static u8 merged[PAGE_SIZE];
	u32 pageAddr = 0;
	switch(gameNvramFilterWrite(readReal, addr, data, size, merged, &pageAddr))
	{
		case GAME_NVRAM_PASS:
			ORIG(index)(addr, size, data);
			break;
		case GAME_NVRAM_MERGED:
			ORIG(g_entry[F_WRITE] != NULL ? F_WRITE : index)(pageAddr, PAGE_SIZE, merged);
			memcpy(g_real[(pageAddr - g_view.dsBase) / PAGE_SIZE], merged, PAGE_SIZE);
			break;
		default: // Only the view changes.
			break;
	}
}

HOOK_ATTR void hookWrite(const u32 addr, const u32 size, u8 *const data)
{
	write(F_WRITE, addr, size, data);
}

HOOK_ATTR void hookProgram(const u32 addr, const u32 size, u8 *const data)
{
	write(F_PROGRAM, addr, size, data);
}

// ---------------------------------------------------------------------------------------------------------------------
// Called by the host through gameNetCheck().
// ---------------------------------------------------------------------------------------------------------------------

#ifndef GN_TEST
// In game_nvram_stack.s: they call the hooks above on our own stack.
void gameNvramEntryRead(u32 addr, u32 size, u8 *buf);
void gameNvramEntryFastRead(u32 addr, u32 size, u8 *buf);
void gameNvramEntryWrite(u32 addr, u32 size, u8 *buf);
void gameNvramEntryProgram(u32 addr, u32 size, u8 *buf);
u32 g_gameNvramGameSp;
u8 g_gameNvramStack[GAME_NVRAM_STACK_SIZE] __attribute__((aligned(8)));

static GnWord hookFor(const u32 index)
{
	static const FlashFunc entries[F_COUNT] = {gameNvramEntryRead, gameNvramEntryFastRead, gameNvramEntryWrite,
	                                           gameNvramEntryProgram};
	return GN_ADDR(entries[index]);
}

static void findRange(GnWord *const start, GnWord *const end)
{
	if(g_range == 0)
	{
		// The game's ARM7 code in WRAM.
		*start = 0x037F8000u;
		*end   = 0x0380F000u;
		return;
	}
	// Its main part in RAM, from the header.
	const u32 header = (*(vu32*)0x027FFE38 >= 0x02000000u && *(vu32*)0x027FFE38 < 0x02400000u) ? 0x027FFE00u : 0x02FFFE00u;
	*start = *(vu32*)(header + 0x38) & ~3u;
	*end   = *start + (*(vu32*)(header + 0x3C) & 0x7FFFCu);
	if(*start < 0x02000000u || *end > 0x03000000u) *start = *end = 0;
}

// Finds all 4 functions in one range, a part per call.
static void scan(void)
{
	GnWord start, end;
	findRange(&start, &end);
	if(g_pos < start) g_pos = start;
	if(start + 64 < end && g_pos < end)
	{
		// Parts overlap so that a function at the border is found. Its start is at most 48 words before the command.
		const GnWord from = g_pos - start >= 64 * 4 ? g_pos - 64 * 4 : start;
		const GnWord to = end - g_pos > SCAN_WORDS * 4 ? g_pos + SCAN_WORDS * 4 : end;
		const s32 read = gameNvramFind((const u32*)GN_PTR(from), (to - from) / 4, CMD_READ);
		if(read >= 0)
		{
			// The others are within 2 KB of it.
			const GnWord readAddr = from + (u32)read * 4;
			const GnWord nearFrom = readAddr - start > 0x800 ? readAddr - 0x800 : start;
			const GnWord nearTo = end - readAddr > 0x800 ? readAddr + 0x800 : end;
			u32 *found[F_COUNT] = {(u32*)GN_PTR(readAddr), NULL, NULL, NULL};
			for(u32 i = 1; i < F_COUNT; i++)
			{
				const s32 at = gameNvramFind((const u32*)GN_PTR(nearFrom), (nearTo - nearFrom) / 4, g_cmds[i]);
				if(at >= 0) found[i] = (u32*)GN_PTR(nearFrom + (u32)at * 4);
			}
			// Read and page write are needed. Without page write the user ID couldn't be saved.
			if(found[F_WRITE] != NULL)
			{
				for(u32 i = 0; i < F_COUNT; i++)
				{
					if(found[i] == NULL || !gameNvramMakeTrampoline(g_trampoline[i], found[i])) continue;
					patch(i, found[i], hookFor(i));
				}
				g_done = true;
				return;
			}
		}
		g_pos = to;
		if(g_pos < end) return;
	}
	g_pos = 0;
	if(++g_range >= 2)
	{
		g_done = true;
	}
}

// Our own flash access, in the interrupt handler of the host. Only while the game's SPI thread isn't in the middle of
// a transfer (chip select held or busy), and SPICNT is put back, like loadNetworks() in host.c.
#define REG_SPICNT   (*(vu16*)0x040001C0)
#define REG_SPIDATA  (*(vu16*)0x040001C2)
#define SPI_BUSY     BIT(7)
#define SPI_HOLD     BIT(11)

static u8 spi(const u8 val)
{
	REG_SPIDATA = val;
	while(REG_SPICNT & SPI_BUSY);
	return REG_SPIDATA;
}

static void spiRead(const u32 addr, const u32 size, u8 *buf)
{
	REG_SPICNT = BIT(15) | SPI_HOLD | BIT(8); // Enable, hold chip select, firmware chip, 4 MHz.
	spi(CMD_READ);
	spi(addr>>16);
	spi(addr>>8);
	spi(addr);
	for(u32 i = 0; i + 1 < size; i++) buf[i] = spi(0);
	REG_SPICNT = BIT(15) | BIT(8);
	buf[size - 1] = spi(0);
}

void gameNvramCheck(const bool haveNetworks)
{
	if(!haveNetworks) return;
	if(!g_view.loaded)
	{
		const u16 cnt = REG_SPICNT;
		if(cnt & (SPI_BUSY | SPI_HOLD)) return;
		gameNvramLoad(spiRead);
		REG_SPICNT = cnt;
		return;
	}
	if(!g_view.virtualize) return; // Nothing to show.
	if(!g_done)
	{
		scan();
		return;
	}
	// After a soft reset the original code is back. The view stays: Only the WFC user ID was really written.
	for(u32 i = 0; i < F_COUNT; i++)
	{
		u32 *const code = g_entry[i];
		if(code == NULL || code[0] == LDR_R12) continue;
		if(!gameNvramMakeTrampoline(g_trampoline[i], code)) continue;
		patch(i, code, hookFor(i));
	}
}
#endif
