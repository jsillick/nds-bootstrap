// SPDX-License-Identifier: GPL-3.0-or-later
// DS games and the WiFi core can't use the radio at the same time. Many games start their wireless communication without
// being asked and show an error if that fails. All versions of the game's wireless library (WM) talk to the radio
// driver (WL) through a single function. We replace it and answer everything ourselves as if there were no other DS.
// With the tunnel for local wireless (DswShared.wlRequest) the requests go to it first. Includers that host the core
// define DSW_WL_SHARED as the pointer to its DswShared, or NULL.

typedef u32 (*DswQueueFunc)(void* queue, void* msg, u32 block);

static struct {
	u32 entry;      // Address of the replaced function.
	u16 state;      // WL station state: 0x10 idle, 0x20 class 1, 0x40 parent.
	u16 mode;
} dswWl;

static DswQueueFunc dswWlSend, dswWlReceive;
static void* dswWlQueue;
static u16* volatile dswWlPending = NULL;
static vu32 dswWlDueFrame;
static u8 dswMac[6];
static u32 dswWlStart, dswWlEnd; // Where the driver's code is, see dswWlScan().

// For reports to the ARM9, see dswWlBeacon().
static u32* dswWlMutex = NULL;
static vu16* dswWlBusy;
static u32* dswWlBuffer;        // Address of the pointer to a structure with the pointer to the buffer.
static vu32 dswWlBeaconFrame;
static u32 dswWlBeaconTime;

// Runs in the game's WM thread. msg: 6 halfwords header, command, number of parameters, parameters, then the space for
// the answer: command, size, result, data. The caller has already set the first 2 of them.
__attribute__((target("arm"), noinline, used)) static u16* dswWlRequest(u16* msg) {
	u16* answer = msg + 8 + msg[7];
	u32 delay = 0;

	answer[2] = 0; // Success.
#ifdef DSW_WL_SHARED
	DswShared* const dswShared = DSW_WL_SHARED;
	const u32 taken = (dswShared != NULL && dswShared->wlRequest != NULL) ? dswShared->wlRequest(msg) : 0;
	if (taken != 0) {
		delay = taken - 1;
	} else
#endif
	switch (msg[6]) {
		case 0x000: // MLME_Reset
			if (dswWl.state > 0x20) dswWl.state = 0x20;
			break;
		case 0x002: // MLME_Scan
			answer[4] = 0; // Nothing found.
			delay = msg[37] / 16 + 2; // Max. time per channel.
			break;
		case 0x003: // MLME_Join
		case 0x004: // MLME_Auth
		case 0x006: // MLME_Ass
			answer[2] = 12; // Timeout.
			delay = 10;
			break;
		case 0x009: // MLME_Start
			dswWlBeaconTime = msg[25] / 16; // About ms to frames.
			if (dswWlBeaconTime < 2 || dswWlBeaconTime > 60) dswWlBeaconTime = 12;
			dswWlBeaconFrame = dswFrame + dswWlBeaconTime;
			dswWl.state = 0x40;
			break;
		case 0x00A: // MLME_MeasChannel
			answer[4] = msg[12] & 0xFF; // Channel, not busy.
			delay = msg[11] / 16 + 2;
			break;
		case 0x200: // PARAMSET_All
			dswWl.mode = msg[14];
			break;
		case 0x281: // PARAMGET_MacAddress
			for (int i = 0; i < 3; i++) answer[3 + i] = dswMac[i * 2] | dswMac[i * 2 + 1] << 8;
			break;
		case 0x283: // PARAMGET_EnableChannel
			answer[3] = 0x3FFE; // 1-13, like a DS. Nintendo WFC searches all of them and a missing one is a fatal error.
			answer[4] = 1;
			break;
		case 0x284: // PARAMGET_Mode
			answer[3] = dswWl.mode;
			break;
		case 0x301: // DEV_Shutdown
			dswWl.state = 0;
			break;
		case 0x302: // DEV_Idle
		case 0x304: // DEV_Restart
			dswWl.state = 0x10;
			break;
		case 0x303: // DEV_Class1
			dswWl.state = 0x20;
			break;
		case 0x306: // DEV_GetVersion
			for (int i = 0; i < 8; i++) answer[3 + i] = 0;
			break;
		case 0x307: // DEV_GetWirelessCounter
			for (int i = 1; i < answer[1]; i++) answer[2 + i] = 0;
			break;
		case 0x308: // DEV_GetStateInfo
			answer[3] = dswWl.state;
			break;
	}

	if (delay > 0) {
		// The VBlank handler wakes us up. Other threads can run until then.
		if (delay > 30) delay = 30;
		void* out;
		dswWlDueFrame = dswFrame + delay;
		dswWlPending = msg;
		dswWlReceive(dswWlQueue, &out, 1);
	}
	return msg;
}

#define DSW_IPC_FIFO_CNT  (*(vu16*)0x04000184)
#define DSW_IPC_FIFO_SEND (*(vu32*)0x04000188)

// The radio reports each beacon it has sent while the game waits for other players. Before GoldenEye 007 stops that, it
// waits until 2 beacons have told everybody. So send the same message to the ARM9 as the game's WM library would.
static void dswWlBeacon(void) {
	if (dswWl.state != 0x40 || dswWlMutex == NULL || (s32)(dswFrame - dswWlBeaconFrame) < 0) return;

	// Is somebody using the buffer or the FIFO? Try again in the next frame.
	if (dswWlMutex[2] != 0 || (*dswWlBusy & BIT(0)) || (DSW_IPC_FIFO_CNT & BIT(1))) return;
	const u32 wm = *dswWlBuffer;
	if (wm < 0x02000000 || wm >= 0x03000000 || (wm & 3)) return;
	const u32 buffer = ((u32*)wm)[2];
	if (buffer < 0x02000000 || buffer >= 0x03000000 || (buffer & 3)) return;

	*dswWlBusy |= BIT(0); // The ARM9 clears it.
	((vu16*)buffer)[0] = 8; // WM_StartParent
	((vu16*)buffer)[1] = 0; // Success.
	((vu16*)buffer)[4] = 2; // Beacon sent.
	DSW_IPC_FIFO_SEND = buffer << 6 | 10; // Channel of the WM library.
	dswWlBeaconFrame = dswFrame + dswWlBeaconTime;
}

static void dswWlFixAgain(void);

static void dswWlVBlank(void) {
	dswWlFixAgain();
	dswWlBeacon();
	u16* msg = dswWlPending;
	if (msg != NULL && (s32)(dswFrame - dswWlDueFrame) >= 0) {
		dswWlPending = NULL;
		dswWlSend(dswWlQueue, msg, 0);
	}
}

// We may be looking at a copy of the code so follow the veneers to the real functions.
static u32 dswBranchTarget(const u32* instr) {
	const u32* target = (u32*)((u32)instr + 8 + ((s32)(*instr << 8) >> 6));
	return *target == 0xE51FF004 ? target[1] : (u32)target; // ldr pc, [pc, #-4]
}

// get: The function which waits for the buffer for reports to the ARM9. The addresses we need are behind it.
static void dswWlFindBuffer(const u32* get) {
	dswWlMutex = NULL;
	for (int i = 2; i < 24; i++) {
		if (get[i] != 0xE12FFF1E) continue; // bx lr
		for (int j = 2; j < i; j++) {
			// ldr r0, [r0, #x]; ldr r0, [r0, #8]
			if (get[j] != 0xE5900008 || (get[j - 1] & 0xFFFFF000) != 0xE5900000 || (get[i + 2] & 0xFF7FFFFF) != 0x027FFF96) continue;
			dswWlBusy   = (vu16*)get[i + 2];
			dswWlBuffer = (u32*)(get[i + 3] + (get[j - 1] & 0xFFF));
			dswWlMutex  = (u32*)get[i + 1];
		}
		return;
	}
}

// p: ldrh r0, [r1, #14]. 11 instructions before are the start or 1 instruction before the start of the function.
static bool dswWlPatchAt(u32* p) {
	if (p[0] != 0xE1D100BE || p[1] != 0xE0810080 || p[2] != 0xE1D001B4 || p[3] != 0xE350000E) return false;

	const u32* send    = &p[-6];
	const u32* queue   = &p[-5]; // ldr r0, [pc, #x]
	const u32* receive = &p[-2];
	u32* entry = &p[-11];
	if (entry[0] == 0xE59FC000 || entry[1] == 0xE59FC000) return true; // A copy of the patched code.
	if ((*entry & 0xFFFF0000) != 0xE92D0000) entry++;
	if ((*entry & 0xFFFF0000) != 0xE92D0000 || (*send >> 24) != 0xEB || (*receive >> 24) != 0xEB
	 || (*queue & 0xFFFFF000) != 0xE59F0000) return false;

	dswWlSend    = (DswQueueFunc)dswBranchTarget(send);
	dswWlReceive = (DswQueueFunc)dswBranchTarget(receive);
	dswWlQueue   = *(void**)((u32)queue + 8 + (*queue & 0xFFF));

	if ((p[5] >> 24) == 0xEB) dswWlFindBuffer((u32*)dswBranchTarget(&p[5]));

	const int lock = enterCriticalSection();
	entry[0] = 0xE59FC000; // ldr r12, [pc]
	entry[1] = 0xE12FFF1C; // bx r12
	entry[2] = (u32)dswWlRequest;
	leaveCriticalSection(lock);
	dswWl.entry = (u32)entry;
	return true;
}

// After a soft reset the original code is back. Nobody waits for our answer anymore.
static void dswWlFixAgain(void) {
	u32* entry = (u32*)dswWl.entry;
	if (entry == NULL || entry[0] == 0xE59FC000) return;
	if (dswWl.state == 0x40) dswWl.state = 0x20; // No more beacons.
	if (dswWlPatchAt(entry + 10) || dswWlPatchAt(entry + 11)) dswWlPending = NULL;
}

static bool dswWlScan(const u32 start, const u32 end) {
	for (u32 p = start + 44; p < end - 16; p += 4) {
		if (*(u32*)p == 0xE1D100BE && dswWlPatchAt((u32*)p)) {
			dswWlStart = start;
			dswWlEnd = end;
			return true;
		}
	}
	return false;
}

// Some games leave the library in main RAM. The address depends on the SDK and on whether they have extra DSi features.
static void dswWlScanRam(void) {
	if ((valueBits & isSdk5) && *(vu8*)0x02FFFE12 != 0) { // Unit code in the header.
		dswWlScan(0x02FE0000, 0x02FFB000); // Pokemon Black/White.
	} else if (!dswWlScan(0x027C0000, 0x027D8000)) { // Super Mario 64 DS.
		dswWlScan(0x027E0000, 0x027FB000); // GoldenEye 007, Pokemon Ranger.
	}
}

#define REG_VRAMSTAT (*(vu8*)0x04000240)

static bool dswWlVramChecked = false;
static u32 dswWlVramTries = 0, dswWlVramFrame = 0;
static u8 dswWlVramStat = 0;

// Scanning VRAM costs the game time on the bus to the RAM, because our code runs there. Doing it in each frame disturbed
// the graphics of games that keep their own wireless code there (Pokemon Diamond). So only a few times after the game
// has given VRAM to the ARM7, while it copies its code there.
#define DSW_WL_VRAM_TRIES 8
#define DSW_WL_VRAM_DELAY 30 // Frames.

// Games with an ARM7 wireless library that runs in VRAM copy it there each time they start wireless communication.
// nds-bootstrap moves the original to the DSi WRAM.
static void dswWlPatch(void) {
#ifndef ALTERNATIVE
	if (dswWlScan(0x037C0000, 0x037DC000)) return;
#else
	if (dswWlScan(0x03000000, 0x0301C000)) return;
#endif
	if (dswWlScan(0x037F8000, 0x0380F000)) return;
	dswWlScanRam();
}

// In case the game has loaded the original code again. The function is at the start of the code.
static void dswWlCheck(void) {
	const u8 stat = REG_VRAMSTAT;
	if (stat != dswWlVramStat) {
		dswWlVramStat = stat;
		dswWlVramChecked = false;
		dswWlVramTries = 0;
		dswWlVramFrame = dswFrame;
	}
	if (stat == 0 || dswWlVramChecked || dswWlVramTries >= DSW_WL_VRAM_TRIES || (s32)(dswFrame - dswWlVramFrame) < 0) return;
	dswWlVramTries++;
	dswWlVramFrame = dswFrame + DSW_WL_VRAM_DELAY;
	dswWlVramChecked = dswWlScan(0x06000000, 0x06001800);
}
