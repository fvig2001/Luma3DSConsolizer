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
#include "wifi/input_redirection.h"

#define ETH_TYPE_IPV4     (0x0800u)
#define IP_PROTO_UDP      (17u)
#define MAX_SENDS         (2u) // Per update. Each one takes a while because it's written byte by byte.

static GameFrame g_rx[GAME_NET_RX_SLOTS];
static GameFrame g_tx[GAME_NET_TX_SLOTS];
static volatile u32 g_rxIn, g_rxOut, g_txIn, g_txOut; // Only ever increased.
static volatile bool g_enabled = false;
static GameNetStats g_stats;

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

bool gameNetIsOurs(const u16 type, const u8 *const data, const u32 size)
{
	if(type != ETH_TYPE_IPV4 || size < 20 || data[9] != IP_PROTO_UDP) return false;

	const u32 headerSize = (data[0] & 0xFu) * 4;
	if(headerSize < 20 || size < headerSize + 8) return false;
	if((((u32)data[6] & 0x1Fu)<<8 | data[7]) != 0) return false; // Not the first fragment: Only the game sends those.

	const u32 port = (u32)data[headerSize + 2]<<8 | data[headerSize + 3];
	return port == INPUT_REDIRECTION_PORT;
}

// Debugging: The last frames of the game, see gameNetDebugTick().
#define LOG_FRAMES 16u
#define LOG_WORDS  5u
static u32 g_frameLog[LOG_FRAMES][LOG_WORDS], g_frameLogCount;

static u32 getBe32(const u8 *const p)
{
	return (u32)p[0]<<24 | (u32)p[1]<<16 | (u32)p[2]<<8 | p[3];
}

static void logFrame(const bool tx, const u16 type, const u8 *const data, const u32 size)
{
	u32 *const out = g_frameLog[g_frameLogCount++ % LOG_FRAMES];
	memset(out, 0, LOG_WORDS * 4);
	out[0] = (u32)tx<<31 | (u32)type<<12 | (size & 0xFFFu);
	if(type == ETH_TYPE_IPV4 && size >= 20)
	{
		const u32 headerSize = (data[0] & 0xFu) * 4;
		out[1] = data[9];
		out[2] = getBe32(data + 12);
		out[3] = getBe32(data + 16);
		if(size >= headerSize + 14 && (data[9] == 6 || data[9] == 17))
		{
			out[4] = getBe32(data + headerSize);                          // Ports.
			if(data[9] == 6) out[1] |= (u32)data[headerSize + 13]<<8;     // TCP flags.
			else             out[1] |= (u32)data[headerSize + 8 + 2]<<8;  // DNS flags (or other UDP data).
		}
	}
	else if(type == 0x0806u && size >= 28)
	{
		out[1] = 0xA00u | data[7]; // Operation.
		out[2] = getBe32(data + 14);
		out[3] = getBe32(data + 24);
	}
}

void gameNetHandle(const Ar6kEthPacket *const packet)
{
	if(!g_enabled || packet->kind != AR6K_PACKET_DATA) return;
	if(packet->size > GAME_NET_MAX_DATA || gameNetIsOurs(packet->type, packet->data, packet->size)) return;

	if(g_rxIn - g_rxOut >= GAME_NET_RX_SLOTS)
	{
		g_stats.rxDropped++;
		return;
	}

	GameFrame *const frame = &g_rx[g_rxIn % GAME_NET_RX_SLOTS];
	memcpy(frame->dst, packet->dst, 6);
	memcpy(frame->src, packet->src, 6);
	frame->type = packet->type;
	frame->size = packet->size;
	memcpy(frame->data, packet->data, packet->size);
	g_rxIn++;
	logFrame(false, packet->type, packet->data, packet->size);
}

u32 gameNetSend(void)
{
	for(u32 i = 0; i < MAX_SENDS && g_enabled && g_txOut != g_txIn; i++)
	{
		const GameFrame *const frame = &g_tx[g_txOut % GAME_NET_TX_SLOTS];
		const u32 res = AR6K_wmiSend(frame->dst, frame->type, frame->data, frame->size);
		g_txOut++;
		if(res != 0) return res;
		g_stats.sent++;
	}

	return 0;
}

bool gameNetQueue(const u8 dst[6], const u16 type, const void *const data, const u32 size)
{
	if(!g_enabled || size > GAME_NET_MAX_DATA || g_txIn - g_txOut >= GAME_NET_TX_SLOTS)
	{
		g_stats.txDropped++;
		return false;
	}

	GameFrame *const frame = &g_tx[g_txIn % GAME_NET_TX_SLOTS];
	memcpy(frame->dst, dst, 6);
	frame->type = type;
	frame->size = size;
	memcpy(frame->data, data, size);
	g_txIn++;
	logFrame(true, type, data, size);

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
	g_stats.received++;
}

const GameNetStats* gameNetGetStats(void)
{
	return &g_stats;
}

static GameNetDebugFunc g_debugFill, g_debugDefault;
static u32 g_debugMs, g_debugSeq;

void gameNetSetDebug(const GameNetDebugFunc fill)
{
	g_debugFill = fill;
}

void gameNetSetDebugDefault(const GameNetDebugFunc fill)
{
	g_debugDefault = fill;
}

void gameNetDebugTick(const u32 ms)
{
	if(!GAME_NET_DEBUG_REPORTS) return;
	g_debugMs += ms;
	if(g_debugMs < 1000) return;
	g_debugMs = 0;

	static u32 out[GAME_NET_DEBUG_WORDS]; // Not on the small stack.
	memset(out, 0, sizeof(out));
	out[0] = 0x53525344u; // "DSRS"
	out[1] = g_debugSeq++;
	if(g_debugFill != NULL)         g_debugFill(out);
	else if(g_debugDefault != NULL) g_debugDefault(out);
	// Words 128-208: The last frames of the game, oldest first.
	// Only when there are new ones because sending is slow.
	static u32 lastCount;
	const u32 count = g_frameLogCount, first = count > LOG_FRAMES ? count - LOG_FRAMES : 0;
	for(u32 i = first; i < count; i++) memcpy(&out[128 + (i - first) * LOG_WORDS], g_frameLog[i % LOG_FRAMES], LOG_WORDS * 4);
	out[208] = count;
	const u32 words = count != lastCount ? 209 : 128;
	lastCount = count;
	netBroadcastUdp(GAME_NET_DEBUG_PORT, out, words * 4);
}
