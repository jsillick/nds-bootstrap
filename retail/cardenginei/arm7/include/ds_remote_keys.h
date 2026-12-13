// SPDX-License-Identifier: GPL-3.0-or-later
// The game's ARM9 code must read the buttons from the RAM where patchKeyInputs() puts them instead of from REG_KEYINPUT.
// nds-bootstrap only finds places where the addresses of both button registers are at most 2 words apart. In Pokemon
// Diamond they are 3 words apart in the most important one.

#define DSR_KEYS_MAX       12
#define DSR_KEYS_DISTANCE  8          // Words.
#define DSR_KEYS_SIZE      0x180000   // Bytes to search. The code may have been compressed so the header doesn't help.
#define DSR_KEYS_PER_FRAME 0x8000

static struct {
	u32 count;
	u32 everPressed; // All buttons received so far.
	u32 fixedAgain;
	u32 addr[DSR_KEYS_MAX];
} dsrKeys;

static u32 dsrKeysPos = 0;

static void dsrKeysVBlank(void) {
	const u32 xyAddr  = (valueBits & isSdk5) ? 0x02FFFFA8 : 0x027FFFA8;
	const u32 newAddr = xyAddr - 0x30;

	// After a soft reset the original code is back.
	for (u32 i = 0; i < dsrKeys.count; i++) {
		vu32* ptr = (vu32*)dsrKeys.addr[i];
		if (*ptr == 0x04000130) {
			*ptr = newAddr;
			dsrKeys.fixedAgain++;
		}
	}

	if (dsrKeysPos >= DSR_KEYS_SIZE) return;
	const u32* start = (u32*)ndsHeader->arm9destination;
	const u32* ptr = start + dsrKeysPos / 4;
	const u32* end = ptr + DSR_KEYS_PER_FRAME / 4;
	dsrKeysPos += DSR_KEYS_PER_FRAME;
	for (; ptr < end; ptr++) {
		if (*ptr != 0x04000130) continue;
		for (int i = -DSR_KEYS_DISTANCE; i <= DSR_KEYS_DISTANCE; i++) {
			if (ptr + i < start || ptr[i] != xyAddr || dsrKeys.count >= DSR_KEYS_MAX) continue;
			dsrKeys.addr[dsrKeys.count++] = (u32)ptr;
			*(vu32*)ptr = newAddr;
			break;
		}
	}
}
