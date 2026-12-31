/*
 *   This file is part of Luma3DS
 *   Copyright (C) 2026 Luma3DS contributors
 *
 *   This program is free software: you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation, either version 3 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <string.h>
#include "types.h"
#include "wifi/wifi.h"
#include "wifi/ar6k_boot.h"
#include "wifi/ar6k_htc.h"
#include "wifi/ar6k_sdio.h"
#include "wifi/ar6k_wmi.h"
#include "wifi/game_net.h"
#include "wifi/input_redirection.h"
#include "wifi/net.h"
#include "wifi/wpa.h"
#include "wifi/wpa_crypto.h"
#include "platform.h"


#define ETH_TYPE_EAPOL  (0x888Eu)
#define MAX_APS         (24u)
#define TIMEOUT_MS      (10000u)
#define IP_TIMEOUT_MS   (7000u)
#define MAX_PACKETS     (32u) // Per update. The host limits the time per frame. Don't leave any behind or the input lags.

#define TRY(expr)  do {const u32 tryRes = (expr); if(tryRes != 0) return tryRes;} while(0)


static Wpa g_wpa = {0};
static WifiStatus g_status = {0};
static bool g_running = false;
static u32 g_sendError = 0;
static bool g_chipReady = false; // Only the connection was lost. The chip still works.
static u16 g_lastChannel = 0;
static Ar6kAp g_ap;              // The one we are connected to, for the game.
static bool g_macValid = false;



// Prevents the compiler from removing it.
static void wipe(void *const data, const u32 size)
{
	volatile u8 *const data8 = (volatile u8*)data;
	for(u32 i = 0; i < size; i++) data8[i] = 0;
}

static void makeNonce(u8 nonce[32])
{
	// Don't rely on the quality of the hardware generator alone.
	u32 seed[16];
	for(u32 i = 0; i < 16; i += 2)
	{
		seed[i]     = PRNG_GetRand0();
		seed[i + 1] = PRNG_GetRand1();
		TIMER_sleepUs(50);
	}
	wpaPrf(seed, sizeof(seed), "Init Counter", AR6K_wmiGetMac(), 6, nonce, 32);
	wipe(seed, sizeof(seed));
}

static const DsrNetwork* findNetwork(const Ar6kAp *const ap)
{
	const u32 size = strlen(ap->ssid);
	for(u32 i = 0; i < DSR_MAX_NETWORKS; i++)
	{
		const DsrNetwork *const network = &g_shared.networks[i];
		if(size != 0 && network->ssidSize == size && memcmp(network->ssid, ap->ssid, size) == 0) return network;
	}

	return NULL;
}

// Channel 0: All.
static u32 findAp(const u16 channel, Ar6kAp *const ap, const DsrNetwork **const networkOut)
{
	static Ar6kAp aps[MAX_APS];
	u32 numAps = MAX_APS;
	if(channel != 0) TRY(AR6K_wmiScanChannel(channel, aps, &numAps));
	else             TRY(AR6K_wmiScan(aps, &numAps));

	// Strongest usable one we have a key for.
	u32 res = WIFI_ERR_NOT_FOUND;
	for(u32 i = 0; i < numAps; i++)
	{
		const DsrNetwork *const network = findNetwork(&aps[i]);
		if(network == NULL) continue;

		if(!wpaParseRsn(aps[i].rsnIe).usable)
		{
			if(res != 0) res = WIFI_ERR_SECURITY;
		}
		else if(res != 0 || aps[i].snr > ap->snr)
		{
			*ap = aps[i];
			*networkOut = network;
			res = 0;
		}
	}

	return res;
}

static u32 handleEapol(const Ar6kEthPacket *const packet)
{
	// The packet must come from the AP. Copy it because sending may overwrite it.
	u8 data[512];
	if(memcmp(packet->src, g_wpa.apMac, 6) != 0 || packet->size > sizeof(data)) return 0;
	memcpy(data, packet->data, packet->size);

	u8 reply[WPA_MAX_REPLY_SIZE];
	u32 replySize;
	const WpaResult res = wpaHandle(&g_wpa, data, packet->size, reply, &replySize);
	if(res == WPA_IGNORED) return 0;
	if(res != WPA_SEND_REPLY && res != WPA_NEW_KEYS) return WIFI_ERR_HANDSHAKE;

	TRY(AR6K_wmiSend(g_wpa.apMac, ETH_TYPE_EAPOL, reply, replySize));
	if(res == WPA_SEND_REPLY)
	{
		g_status.step = WIFI_STEP_MSG3;
		return 0;
	}

	// The reply must go out before it would be encrypted with the new key.
	if(g_wpa.newPairwiseKey || g_wpa.newGroupKey)
	{
		TRY(AR6K_wmiSync());
		if(g_wpa.newPairwiseKey) TRY(AR6K_wmiSetPairwiseKey(g_wpa.pairwiseKey));
		if(g_wpa.newGroupKey)
			TRY(AR6K_wmiSetGroupKey(g_wpa.groupKeyIndex, g_wpa.groupKey, g_wpa.groupKeySize, g_wpa.groupKeyRsc));
		TRY(AR6K_wmiSync());
	}
	// The AP may repeat the last message later.
	if(g_status.step < WIFI_STEP_CONNECTED)
	{
		g_status.step = WIFI_STEP_CONNECTED;
		curTry()->keyFrames += g_shared.frames;
	}

	return 0;
}

u32 wifiReceive(Ar6kEthPacket *const packet, const u32 timeoutMs)
{
	TRY(AR6K_wmiReceive(packet, timeoutMs));

	switch(packet->kind)
	{
		case AR6K_PACKET_CONNECTED:
			// Otherwise we keep the default one made in wifiConnect().
			g_status.sentRsnFound = packet->data != NULL;
			if(packet->data != NULL) memcpy(g_wpa.ownIe, packet->data, packet->data[1] + 2u);
			if(g_status.step == WIFI_STEP_CONNECT)
			{
				g_status.step = WIFI_STEP_MSG1;
				curTry()->keyFrames = 0u - g_shared.frames;
			}
			break;
		case AR6K_PACKET_DISCONNECTED:
			g_status.disconnectReason = packet->type;
			return WIFI_ERR_DISCONNECTED;
		case AR6K_PACKET_ERROR:
			g_status.rejectedCmd = packet->type;
			break;
		case AR6K_PACKET_DATA:
			if(packet->type == ETH_TYPE_EAPOL)
			{
				curTry()->keyMessages++;
				const u32 res = handleEapol(packet);
				packet->kind = AR6K_PACKET_OTHER;
				return res;
			}
			break;
		default:
			break;
	}

	return 0;
}

// Looks for the network on the given channel first if it's not 0.
static u32 connectFrom(const u16 channel)
{
	memset(&g_status, 0, sizeof(g_status));
	g_status.step = WIFI_STEP_SCAN;
	Ar6kAp ap = {0};
	const DsrNetwork *network = NULL;
	u32 found = WIFI_ERR_NOT_FOUND;
	if(channel != 0) found = findAp(channel, &ap, &network);
	if(found == WIFI_ERR_NOT_FOUND || found == WIFI_ERR_SECURITY) found = findAp(0, &ap, &network);
	TRY(found);
	g_lastChannel    = ap.channel;
	g_status.channel = ap.channel;
	g_ap = ap;
	g_status.snr     = ap.snr;

	aesPrepare();
	u8 nonce[32], ownIe[22];
	makeNonce(nonce);
	wpaMakeRsn(wpaParseRsn(ap.rsnIe).groupCipher, ownIe);
	wpaInit(&g_wpa, network->pmk, AR6K_wmiGetMac(), ap.bssid, nonce, ownIe, ap.rsnIe);

	g_status.step = WIFI_STEP_CONNECT;
	TRY(AR6K_wmiConnect(&ap));

	// The packet limit is for very busy networks where we would never run into the timeout.
	const u32 start = getMs();
	for(u32 packets = 0; packets < 2000 && getMs() - start < TIMEOUT_MS; packets++)
	{
		Ar6kEthPacket packet;
		const u32 res = wifiReceive(&packet, 100);
		if(res != 0 && res != AR6K_ERR_TIMEOUT) return res;

		if(g_status.step == WIFI_STEP_CONNECTED) return 0;
	}

	return AR6K_ERR_TIMEOUT;
}

u32 wifiConnect(void)
{
	return connectFrom(0);
}

void wifiDisconnect(void)
{
	if(AR6K_wmiDisconnect() != 0) return;

	// The chip needs some time to send it. Skip everything received before the confirmation.
	u32 waited = 0;
	for(u32 packets = 0; packets < 100 && waited < 300; packets++)
	{
		Ar6kEthPacket packet;
		const u32 res = AR6K_wmiReceive(&packet, 10);
		if(res == AR6K_ERR_TIMEOUT) waited += 10;
		else if(res != 0 || packet.kind == AR6K_PACKET_DISCONNECTED) break;
	}
	TIMER_sleepMs(20);
}

const WifiStatus* wifiGetStatus(void)
{
	return &g_status;
}

static void turnOff(void)
{
	g_running   = false;
	g_chipReady = false;
	inputRedirectionReset(); // Prevents stuck buttons.
	AR6K_powerOff();
}

static void netSend(const u8 dst[6], const u16 type, const void *const data, const u32 size)
{
	const u32 res = AR6K_wmiSend(dst, type, data, size);
	if(res != 0) g_sendError = res;
}

static void netUdp(const u16 port, const u8 *const data, const u32 size)
{
	if(port == INPUT_REDIRECTION_PORT) inputRedirectionHandle(data, size);
}

u32 wifiStartNetwork(void)
{
	g_status.step = WIFI_STEP_IP;
	g_running   = true;
	g_sendError = 0;
	inputRedirectionReset();
	netInit(AR6K_wmiGetMac(), PRNG_GetRand0(), netSend, netUdp);

	const u32 start = getMs();
	for(u32 last = start; last - start < IP_TIMEOUT_MS;)
	{
		coYield();
		const u32 now = getMs();
		TRY(wifiUpdate(now - last));
		curTry()->dhcpState = netGetState();
		last = now;
		if(netGetIp() != NULL) return 0;
	}

	return AR6K_ERR_TIMEOUT;
}

static u32 startAll(void)
{
	// Don't report the state of the last connection.
	memset(&g_status, 0, sizeof(g_status));
	g_status.step = WIFI_STEP_POWER;
	TRY(AR6K_powerOn());
	TRY(AR6K_sdioInit());
#ifdef __ARM11__
	TRY(AR6K_sdioEnableFunc1());
	TRY(AR6K_sdioSetupBus());
#else
	TRY(AR6K_sdioSetupBus());
	TRY(AR6K_sdioEnableFunc1());
#endif

	g_status.step = WIFI_STEP_FIRMWARE;
	Ar6kBootInfo info;
	const u32 res = AR6K_restartFirmware(&info);
	g_status.bootStep = info.step;
	g_shared.chipId = info.chipId;
	TRY(res);

	g_status.step = WIFI_STEP_SERVICES;
	TRY(AR6K_htcStart());
	g_status.step = WIFI_STEP_WMI;
	TRY(AR6K_wmiStart());
	g_macValid = true;
	TRY(wifiConnect());
	return wifiStartNetwork();
}

// Much faster than starting the chip again and doesn't stop the host.
static u32 reconnect(void)
{
	g_chipReady = false;
	// Otherwise the chip keeps trying to connect by itself.
	wifiDisconnect();
	TRY(connectFrom(g_lastChannel));
	return wifiStartNetwork();
}

u32 wifiStart(void)
{
	const u32 res = (g_chipReady ? reconnect() : startAll());
	if(res != 0)
	{
		// Nothing to disconnect if the chip didn't start or wifiUpdate() already turned it off.
		const WifiStep step = g_status.step;
		const bool joining = step >= WIFI_STEP_CONNECT && step <= WIFI_STEP_CONNECTED;
		if(g_running || (joining && res != WIFI_ERR_DISCONNECTED)) wifiDisconnect();
		turnOff();
	}

	return res;
}

u32 wifiUpdate(const u32 ms)
{
	if(!g_running) return 0;

	u32 res = 0, i;
	inputRedirectionNewFrame();
	for(i = 0; i < MAX_PACKETS; i++)
	{
		Ar6kEthPacket packet;
		res = wifiReceive(&packet, 0);
		if(res != 0) break;

		if(packet.kind == AR6K_PACKET_DATA) curTry()->dataPackets++;
		if(packet.kind == AR6K_PACKET_DATA) netHandle(packet.src, packet.type, packet.data, packet.size);
#ifndef __ARM11__
		gameNetHandle(&packet);
#endif
	}
	if(res == AR6K_ERR_TIMEOUT) res = 0; // No more packets.
	g_shared.burst[i < 7 ? i : 7]++;

	if(res == 0)
	{
		netTick(ms);
		inputRedirectionTick(ms);
		res = g_sendError;
#ifndef __ARM11__
		if(res == 0 && netGetIp() != NULL) res = gameNetSend();
		if(res == 0) gameNetDebugTick(ms);
#endif
		if(res == 0 && netIsLost()) res = WIFI_ERR_LOST;
	}
#ifndef __ARM11__ // It waits too long before the next try. Nobody would empty the mailbox of the chip.
	if(res == WIFI_ERR_DISCONNECTED || res == WIFI_ERR_LOST)
	{
		g_running   = false;
		g_chipReady = true; // The next wifiStart() only has to connect.
		inputRedirectionReset();
		return res;
	}
#endif
	if(res != 0) turnOff(); // Don't wait for a broken connection.

	return res;
}

void wifiStop(void)
{
	if(g_chipReady) turnOff();
	if(!g_running) return;

	wifiDisconnect();
	turnOff();
}

const u8* wifiGetIp(void)
{
	return (g_running ? netGetIp() : NULL);
}

bool wifiGetAp(Ar6kAp *const out)
{
	if(wifiGetIp() == NULL) return false;
	*out = g_ap;
	return true;
}

const u8* wifiGetMac(void)
{
	return (g_macValid ? AR6K_wmiGetMac() : NULL);
}
