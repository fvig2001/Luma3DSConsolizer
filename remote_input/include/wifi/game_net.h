// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "types.h"
#include "wifi/ar6k_wmi.h"

#ifdef __cplusplus
extern "C"
{
#endif

// Frames between our connection and the game's own network code (Nintendo Wi-Fi Connection). The game sends and
// receives through its wireless library, which game_wm.c answers. This part only queues the frames, so it can be
// tested on a PC. Only one side may add to a queue and only one side may take from it.

#define GAME_NET_MAX_DATA  (1500u) // Without the ethernet header. The game uses at most this, like ethernet.
#define GAME_NET_RX_SLOTS  (4u)    // Must be powers of 2.
#define GAME_NET_TX_SLOTS  (4u)

typedef struct
{
	u8 dst[6];
	u8 src[6];
	u16 type;       // Ethernet type.
	u16 size;
	u8 data[GAME_NET_MAX_DATA];
} GameFrame;

typedef struct
{
	u32 received;   // Given to the game.
	u32 sent;       // From the game.
	u32 rxDropped;  // The game didn't take them fast enough.
	u32 txDropped;
} GameNetStats;

// Turns the queues on or off. Off empties them. Called by game_wm.c when the game connects or disconnects.
void gameNetEnable(const bool on);
bool gameNetEnabled(void);

// Core side, see wifiUpdate(). Copies a received packet for the game unless it's ours (remote input).
void gameNetHandle(const Ar6kEthPacket *const packet);

// Core side. Sends what the game wants to send. Returns an error of AR6K_wmiSend().
u32 gameNetSend(void);

// Game side. Copies a frame for sending. False if the queue is full or the frame is too big.
bool gameNetQueue(const u8 dst[6], const u16 type, const void *const data, const u32 size);

// Game side. The oldest received frame or NULL. Valid until gameNetPop().
const GameFrame* gameNetPeek(void);
void gameNetPop(void);

const GameNetStats* gameNetGetStats(void);

// ARM7 only, see game_wm.c. Called by the host once per frame and after each run(), see DsrShared.netCheck.
void gameNetCheck(void);

// Debugging: Off by default because sending is slow (lag in games). If on, once a second the core broadcasts what fill() puts into 128 words, to UDP port GAME_NET_DEBUG_PORT.
#ifndef GAME_NET_DEBUG_REPORTS
#define GAME_NET_DEBUG_REPORTS (0)  // make GAME_NET_DEBUG_REPORTS=1
#endif
#define GAME_NET_DEBUG_PORT  (4951u)
#define GAME_NET_DEBUG_WORDS (256u)
typedef void (*GameNetDebugFunc)(u32 *const out);
void gameNetSetDebug(const GameNetDebugFunc fill);        // By our host (DSi mode).
void gameNetSetDebugDefault(const GameNetDebugFunc fill); // Without it, for example with nds-bootstrap's host.
void gameNetDebugTick(const u32 ms); // Core side, after netTick().

// ARM7 only, see game_wm.c. Fills 4 words.
void gameWmDebug(u32 *const out);

// True for packets that belong to us, not to the game: UDP for the remote input port.
bool gameNetIsOurs(const u16 type, const u8 *const data, const u32 size);

#ifdef __cplusplus
} // extern "C"
#endif
