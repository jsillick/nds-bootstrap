// SPDX-License-Identifier: GPL-3.0-or-later
/*
    Modern Wi-Fi (WPA/WPA2) for Nintendo WFC of DS games. Runs on the ARM7 next to the game.

    There are no threads and we must not use any of the game's hardware (timers, DMA, interrupts). So everything runs on
    a separate stack that gets a bit of time once per frame. The LCD's line counter is the only clock.
*/

#include <string.h>
#include "types.h"
#include "platform.h"
#include "wifi/wifi.h"
#include "wifi/game_net.h"

#define REG_VCOUNT     (*(vu16*)0x04000006)
#define LINES          (263u)
#define STACK_WORDS    (0x2000u / 4)
#define RETRY_MS       (5000u)
#define STABLE_MS      (60000u)
#define RESTART_MS     (5000u)

void coSwitch(void **oldSp, void *newSp);

// Per frame before we are connected. The sound of most games is updated every 82 lines so never stop it for longer.
#define CONNECT_LINES  (64u)
#define CONNECTED_MAX_LINES (80u) // See above. The host may still give the time for connecting.
#define URGENT_LINES   (190u) // For the key exchange if it failed before. The router repeats its messages after a short time.

DswShared g_shared = {0};

alignas(8) static u32 g_stack[STACK_WORDS];
static void *g_sp = NULL, *g_hostSp;
static u32 g_startLine, g_budget;

static u32 elapsedLines(void)
{
	const u32 line = REG_VCOUNT;
	return (line >= g_startLine ? line - g_startLine : line + LINES - g_startLine);
}

static void publish(void)
{
	const u8 *const ip = wifiGetIp();
	if(ip != NULL) for(u32 i = 0; i < 4; i++) g_shared.ip[i] = ip[i];
	g_shared.connected = ip != NULL;
}

void coYield(void)
{
	publish();
	coSwitch(&g_sp, g_hostSp);
}

static bool g_blocking = false;
static u32 g_lastLine;

// Nobody calls run() in a block so we have to count the frames ourselves.
static void countFrames(void)
{
	const u32 line = REG_VCOUNT;
	if(line < g_lastLine)
	{
		g_shared.frames++;
	}
	g_lastLine = line;
}

void coBlock(const bool block)
{
	if(block == g_blocking) return;

	if(block) coYield(); // Start with a full frame.
	g_lastLine = REG_VCOUNT;
	g_blocking = block;
}

void coPoll(void)
{
	if(g_blocking)                         countFrames();
	else if(elapsedLines() >= g_budget) coYield();
}

static bool g_keysFailed = false;

static bool isKeyExchange(void)
{
	const WifiStep step = wifiGetStatus()->step;
	return step == WIFI_STEP_MSG1 || step == WIFI_STEP_MSG3;
}

static bool isUrgent(void)
{
	return g_keysFailed && isKeyExchange();
}

void coWait(void)
{
	if(g_blocking || g_shared.connected || isUrgent()) coPoll();
	else                                               coYield(); // Leave the time to the game.
}

u32 getMs(void)
{
	return g_shared.frames * 67 / 4; // 59.83 frames per second.
}

void TIMER_sleepMs(const u32 ms)
{
	if(g_blocking)
	{
		// 15.7 lines per ms.
		u32 last = REG_VCOUNT;
		for(u32 lines = ms * 16 + 1; lines > 0;)
		{
			countFrames();
			const u32 line = REG_VCOUNT;
			if(line == last) continue;
			last = line;
			lines--;
		}
		return;
	}

	const u32 start = getMs();
	do coYield(); while(getMs() - start < ms);
}

void TIMER_sleepUs(const u32 us)
{
	TIMER_sleepMs(us / 1000);
}

static u32 getRandom(void)
{
	// The WiFi code hashes this. The counters only make sure that numbers are different when they are used again.
	static u32 pos = 0;
	const u32 val = g_shared.random[pos % 16];
	pos++;

	return val ^ g_shared.frames ^ (u32)REG_VCOUNT<<16 ^ pos<<25;
}

u32 PRNG_GetRand0(void)
{
	return getRandom();
}

u32 PRNG_GetRand1(void)
{
	return getRandom();
}

static void stopIfRequested(void)
{
	if(g_shared.stop == 0) return;

	wifiStop();
	publish();
	g_shared.stopped = 1;
	while(true) coYield();
}

// Only connected while the game uses Nintendo WFC (see DswShared.offline). The chip isn't touched before that, so the
// game's own wireless works as usual until then.
static bool waitWhileOffline(void)
{
	if(g_shared.offline == 0) return false;
	while(g_shared.offline != 0 && g_shared.stop == 0) coYield();
	return true;
}

static bool isConfigured(void)
{
	for(u32 i = 0; i < DSW_MAX_NETWORKS; i++)
		if(g_shared.networks[i].ssidSize != 0) return true;

	return false;
}

// See wifiVariant().
static u32 g_variant = 0;

u32 wifiVariant(void)
{
	return g_variant;
}

static void coMain(void)
{
	bool worked = false;
	// After losing the connection. The game gets slower during each try, so wait longer each time.
	static const u8 retrySeconds[5] = {0, 5, 15, 30, 60};
	u32 retries = 0;

	while(true)
	{
		stopIfRequested();
		if(waitWhileOffline())
		{
			retries = 0; // A new session of Nintendo WFC.
			continue;
		}
		if(!isConfigured())
		{
			coYield();
			continue;
		}

		bool broken = false;
		u32 res = wifiStart();
		if(res == 0)
		{
			worked = true;

			const u32 connected = getMs();
			u32 last = connected;
			bool offline = false;
			while(res == 0)
			{
				coYield();
				stopIfRequested();
				if(g_shared.offline != 0)
				{
					wifiStop();
					offline = true;
					break;
				}

				const u32 now = getMs();
				res = wifiUpdate(now - last);
				last = now;
			}
			if(offline)
			{
				publish();
				continue; // Not a failure, see waitWhileOffline().
			}
			if(last - connected >= STABLE_MS) retries = 0;
			// The chip doesn't answer anymore. Most likely a soft reset: The game has set up the hardware again.
			broken = res != WIFI_ERR_DISCONNECTED && res != WIFI_ERR_LOST;
		}

		coBlock(false);

		// wifiStart() and wifiUpdate() already turned everything off.
		if(isKeyExchange()) g_keysFailed = true;
		if(!worked) g_variant = (g_variant + 1) % 4;
		g_shared.failures++;

		u32 delay = RETRY_MS;
		if(broken) delay = RESTART_MS; // Don't use the hardware before the game has finished its startup. Not counted.
		else if(worked)
		{
			delay = retrySeconds[retries] * 1000u;
			if(retries < sizeof(retrySeconds) - 1) retries++;
		}
		const u32 failed = getMs();
		while(getMs() - failed < delay && g_shared.stop == 0) coYield();
	}
}

void run(uint32_t lines)
{
	const u32 frames = (lines>>16 == 0 ? 1 : (lines>>16) - 1); // See DSW_RUN().
	lines &= 0xFFFF;

	g_startLine = REG_VCOUNT;
	// The host may still give the time for connecting in the first frame after the connection is up.
	if(g_shared.connected) g_budget = (lines < CONNECTED_MAX_LINES ? lines : CONNECTED_MAX_LINES);
	else                   g_budget = (isUrgent() ? URGENT_LINES : CONNECT_LINES);
	g_shared.frames += frames;

	if(g_sp == NULL)
	{
		g_shared.netCheck = gameNetCheck;
		g_shared.netMagic = DSW_NET_MAGIC;

		// What coSwitch() expects: r4-r11 and the address to continue at.
		u32 *const sp = &g_stack[STACK_WORDS - 9];
		memset(sp, 0, 8 * 4);
		sp[8] = (u32)coMain;
		g_sp = sp;
	}
	coSwitch(&g_hostSp, g_sp);
}
