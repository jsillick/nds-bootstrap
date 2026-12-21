// SPDX-License-Identifier: GPL-3.0-or-later
/*
    Queues between our connection and the game's network code. The core adds received frames and takes the game's frames
    in run(). game_wm.c adds the game's frames in the game's wireless thread and gives received ones to the game in the
    interrupt handler of the host. Both queues have only one writer and one reader, so moving the index is enough.
*/

#include <string.h>
#include "types.h"
#include "wifi/game_net.h"
#include "wifi/net.h"

#define ETH_TYPE_IPV4     (0x0800u)
#define IP_PROTO_UDP      (17u)
#define MAX_SENDS         (2u) // Per update. Each one takes a while because it's written byte by byte.

static GameFrame g_rx[GAME_NET_RX_SLOTS];
static GameFrame g_tx[GAME_NET_TX_SLOTS];
static volatile u32 g_rxIn, g_rxOut, g_txIn, g_txOut; // Only ever increased.
static volatile bool g_enabled = false;

static_assert((GAME_NET_RX_SLOTS & (GAME_NET_RX_SLOTS - 1)) == 0, "Error: GAME_NET_RX_SLOTS must be a power of 2!");
static_assert((GAME_NET_TX_SLOTS & (GAME_NET_TX_SLOTS - 1)) == 0, "Error: GAME_NET_TX_SLOTS must be a power of 2!");

void gameNetEnable(const bool on)
{
	// The readers check this first, so they never see the half emptied queues.
	g_enabled = false;
	g_rxOut = g_rxIn;
	g_txOut = g_txIn;
	g_enabled = on;
}

bool gameNetEnabled(void)
{
	return g_enabled;
}

void gameNetHandle(const Ar6kEthPacket *const packet)
{
	if(!g_enabled || packet->kind != AR6K_PACKET_DATA) return;
	if(packet->size > GAME_NET_MAX_DATA) return;

	if(g_rxIn - g_rxOut >= GAME_NET_RX_SLOTS)
		return;

	GameFrame *const frame = &g_rx[g_rxIn % GAME_NET_RX_SLOTS];
	memcpy(frame->dst, packet->dst, 6);
	memcpy(frame->src, packet->src, 6);
	frame->type = packet->type;
	frame->size = packet->size;
	memcpy(frame->data, packet->data, packet->size);
	g_rxIn++;
}

u32 gameNetSend(void)
{
	for(u32 i = 0; i < MAX_SENDS && g_enabled && g_txOut != g_txIn; i++)
	{
		const GameFrame *const frame = &g_tx[g_txOut % GAME_NET_TX_SLOTS];
		const u32 res = AR6K_wmiSend(frame->dst, frame->type, frame->data, frame->size);
		g_txOut++;
		if(res != 0) return res;
	}

	return 0;
}

bool gameNetQueue(const u8 dst[6], const u16 type, const void *const data, const u32 size)
{
	if(!g_enabled || size > GAME_NET_MAX_DATA || g_txIn - g_txOut >= GAME_NET_TX_SLOTS)
		return false;

	GameFrame *const frame = &g_tx[g_txIn % GAME_NET_TX_SLOTS];
	memcpy(frame->dst, dst, 6);
	frame->type = type;
	frame->size = size;
	memcpy(frame->data, data, size);
	g_txIn++;

	return true;
}

const GameFrame* gameNetPeek(void)
{
	return (g_enabled && g_rxOut != g_rxIn ? &g_rx[g_rxOut % GAME_NET_RX_SLOTS] : NULL);
}

void gameNetPop(void)
{
	if(g_rxOut == g_rxIn) return;
	g_rxOut++;
}
