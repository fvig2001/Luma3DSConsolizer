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

// Command and event formats are based on DSiWifi by Max Thomas (MIT).

#include <string.h>
#include "types.h"
#include "wifi/ar6k_wmi.h"
#include "wifi/ar6k_boot.h"
#include "wifi/ar6k_htc.h"
#include "wifi/ar6k_sdio.h"
#include "platform.h"


// Commands.
#define CMD_CONNECT             (0x0001u)
#define CMD_DISCONNECT          (0x0003u)
#define CMD_SYNCHRONIZE         (0x0004u)
#define CMD_CREATE_PSTREAM      (0x0005u)
#define CMD_START_SCAN          (0x0007u)
#define CMD_SET_SCAN_PARAMS     (0x0008u)
#define CMD_SET_BSS_FILTER      (0x0009u)
#define CMD_SET_DISC_TIMEOUT    (0x000Du)
#define CMD_GET_CHANNEL_LIST    (0x000Eu) // Also the ID of the response.
#define CMD_SET_CHANNEL_PARAMS  (0x0011u)
#define CMD_SET_POWER_MODE      (0x0012u)
#define CMD_ADD_CIPHER_KEY      (0x0016u)
#define CMD_EXTENSION           (0x002Eu)
#define CMD_SET_KEEPALIVE       (0x003Du)
#define CMD_SET_WSC_STATUS      (0x0041u)
#define CMD_SET_HEARTBEAT       (0x0047u)

// Extension commands.
#define EXT_DBGLOG_CONFIG       (0x2009u)

// Events.
#define EVENT_READY             (0x1001u)
#define EVENT_CONNECT           (0x1002u)
#define EVENT_DISCONNECT        (0x1003u)
#define EVENT_BSS_INFO          (0x1004u)
#define EVENT_CMD_ERROR         (0x1005u)
#define EVENT_REG_DOMAIN        (0x1006u)
#define EVENT_SCAN_COMPLETE     (0x100Au)

#define BSS_FILTER_NONE         (0u)
#define BSS_FILTER_ALL          (1u)
#define BSS_FILTER_CURRENT      (4u)

#define POWER_MODE_MAX_PERF     (2u)

#define KEY_USAGE_PAIRWISE      (0u)
#define KEY_USAGE_GROUP         (1u)

// Data packet types.
#define DATA_INFO_NORMAL        (0u)
#define DATA_INFO_SYNC          (2u)
#define DATA_INFO_PRIORITY(p)   ((p)<<2)

#define MAX_CHANNELS            (32u)
#define LISTEN_TIME_MS          (120u) // Most APs send a beacon every ~102 ms.

#define CHIP_RAM_START          (0x520000u)
#define CHIP_RAM_END            (0x540000u)

// Beacon contents.
#define CAP_PRIVACY             (1u<<4)
#define IE_SSID                 (0u)
#define IE_RSN                  (48u)
#define IE_VENDOR               (221u)

typedef struct
{
	u16 channel;
	u8 frameType;
	u8 snr;
	s16 rssi;
	u8 bssid[6];
	u32 ieMask;
	// Beacon or probe response body.
	u8 timestamp[8];
	u16 interval;
	u16 capability;
	u8 elements[];
} __attribute__((packed)) BssInfo;
static_assert(sizeof(BssInfo) == 28, "Error: BssInfo has the wrong size!");

typedef struct
{
	u16 fgStartPeriod;   // In seconds. 0xFFFF = disabled.
	u16 fgEndPeriod;
	u16 bgPeriod;
	u16 maxActiveTime;   // In ms.
	u16 passiveTime;     // In ms.
	u8 shortScanRatio;
	u8 flags;            // Bit 0: Scan on connect. Bit 2 (active scan) is off so we only listen.
	u16 minActiveTime;
	u16 maxActivePerSsid;
	u32 maxDfsActiveTime;
} ScanParams;
static_assert(sizeof(ScanParams) == 20, "Error: ScanParams has the wrong size!");

typedef struct
{
	u8 reserved;
	u8 scanParam;
	u8 phyMode;          // 3 = 802.11a/b/g.
	u8 numChannels;
	u16 channel;
} ChannelParams;
static_assert(sizeof(ChannelParams) == 6, "Error: ChannelParams has the wrong size!");

typedef struct
{
	u32 forceFgScan;
	u32 isLegacy;
	u32 homeDwellTime;   // In ms.
	u32 forceScanInterval;
	u8 scanType;
	u8 numChannels;      // 0 = use the channel params.
	u16 channel;
} StartScan;
static_assert(sizeof(StartScan) == 20, "Error: StartScan has the wrong size!");

typedef struct
{
	u8 networkType;      // 1 = infrastructure.
	u8 dot11AuthMode;    // 1 = open.
	u8 authMode;         // 5 = WPA2-PSK.
	u8 pairwiseCipher;
	u8 pairwiseKeySize;  // 0 = default.
	u8 groupCipher;
	u8 groupKeySize;
	u8 ssidSize;
	char ssid[32];
	u16 channel;
	u8 bssid[6];
	u32 flags;
} Connect;
static_assert(sizeof(Connect) == 52, "Error: Connect has the wrong size!");

typedef struct
{
	u32 minServiceInterval;
	u32 maxServiceInterval;
	u32 inactivityInterval;
	u32 suspensionInterval;
	u32 serviceStartTime;
	u32 minDataRate;
	u32 meanDataRate;
	u32 peakDataRate;
	u32 maxBurstSize;
	u32 delayBound;
	u32 minPhyRate;
	u32 surplusBandwidth;
	u32 mediumTime;
	u16 nominalSize;
	u16 maxSize;
	u8 trafficClass;     // 0 = best effort.
	u8 direction;        // 2 = both.
	u8 rxQueue;
	u8 trafficType;
	u8 powerSave;
	u8 streamId;
	u8 userPriority;
} __attribute__((packed)) CreatePstream;
static_assert(sizeof(CreatePstream) == 63, "Error: CreatePstream has the wrong size!");

typedef struct
{
	u8 index;
	u8 cipher;
	u8 usage;
	u8 keySize;
	u8 rsc[8];
	u8 key[32];
	u8 flags;            // Bit 0 and 1: Initialize the send and receive packet numbers.
	u8 mac[6];           // Not in DSiWifi. The firmware of the 3DS wants this bigger size.
} AddKey;
static_assert(sizeof(AddKey) == 51, "Error: AddKey has the wrong size!");

typedef struct
{
	u16 channel;
	u8 bssid[6];
	u16 listenInterval;
	u16 beaconInterval;
	u32 networkType;
	u8 beaconIeSize;
	u8 requestSize;
	u8 responseSize;
	u8 data[];           // Elements of the beacon, association request and response.
} __attribute__((packed)) ConnectEvent;
static_assert(sizeof(ConnectEvent) == 19, "Error: ConnectEvent has the wrong size!");

typedef struct
{
	s8 rssi;             // Receive only.
	u8 info;
	u8 dst[6];
	u8 src[6];
	u8 size[2];          // Big endian. Everything after this.
	u8 snap[6];
	u8 type[2];          // Big endian.
	u8 data[];
} DataHeader;
static_assert(sizeof(DataHeader) == 24, "Error: DataHeader has the wrong size!");

#define TRY(expr)  do {const u32 tryRes = (expr); if(tryRes != 0) return tryRes;} while(0)


static u8 g_mac[6] = {0};
static u16 g_lastEvent = 0;

static const u8 g_snapHeader[6] = {0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00};



static u32 sendCmd(const u16 id, const void *const data, const u32 size)
{
	return AR6K_htcSend(AR6K_htcGetEndpoint(AR6K_SVC_WMI), &id, 2, data, size);
}

// Returns the next event. Packets from other endpoints are dropped.
static u32 nextEvent(u16 *const id, const u8 **const data, u32 *const size, const u32 timeoutMs)
{
	Ar6kPacket packet;
	do
	{
		TRY(AR6K_htcReceive(&packet, timeoutMs));
	} while(packet.endpoint != AR6K_htcGetEndpoint(AR6K_SVC_WMI) || packet.size < 2);

	*id   = *(const u16*)packet.data;
	*data = packet.data + 2;
	*size = packet.size - 2;
	g_lastEvent = *id;

	return 0;
}

// Drops all other events. The limit prevents an endless loop if it never comes.
static u32 waitEvent(const u16 id, const u8 **const data, u32 *const size)
{
	for(u32 i = 0; i < 100; i++)
	{
		u16 curId;
		TRY(nextEvent(&curId, data, size, 2000));
		if(curId == id) return 0;
	}

	return AR6K_ERR_TIMEOUT;
}

u32 AR6K_wmiStart(void)
{
	const u8 *data;
	u32 size;
	g_lastEvent = 0;
	TRY(waitEvent(EVENT_READY, &data, &size));
	if(size < sizeof(g_mac)) return AR6K_ERR_PROTOCOL;
	memcpy(g_mac, data, sizeof(g_mac));

	TRY(waitEvent(EVENT_REG_DOMAIN, &data, &size));

	// Tell the firmware our protocol version. Without this it doesn't accept all commands.
	u32 appArea;
	TRY(AR6K_diagRead32(AR6K_HOST_INTEREST, &appArea));
	if(appArea < CHIP_RAM_START || appArea >= CHIP_RAM_END) return AR6K_ERR_PROTOCOL;
	TRY(AR6K_diagWrite32(appArea, (curTry()->variant & 2u ? 2 : 3)));

	const u32 dbgLogOff[3] = {EXT_DBGLOG_CONFIG, 0xFFFFFFFFu, 0};
	TRY(sendCmd(CMD_EXTENSION, dbgLogOff, sizeof(dbgLogOff)));

	const u32 heartbeat = 0;
	return sendCmd(CMD_SET_HEARTBEAT, &heartbeat, sizeof(heartbeat));
}

const u8* AR6K_wmiGetMac(void)
{
	return g_mac;
}

u16 AR6K_wmiGetLastEvent(void)
{
	return g_lastEvent;
}

static u32 setBssFilter(const u8 filter)
{
	const u32 params[2] = {filter, 0};
	return sendCmd(CMD_SET_BSS_FILTER, params, sizeof(params));
}

static void parseBssInfo(const u8 *const data, const u32 size, Ar6kAp *const ap)
{
	const BssInfo *const info = (const BssInfo*)data;
	memset(ap, 0, sizeof(Ar6kAp));
	memcpy(ap->bssid, info->bssid, 6);
	ap->channel  = info->channel;
	ap->snr      = info->snr;
	ap->security = (info->capability & CAP_PRIVACY ? AR6K_SEC_WEP : AR6K_SEC_OPEN);

	const u8 *ie = info->elements;
	u32 left = size - sizeof(BssInfo);
	while(left >= 2)
	{
		const u32 ieSize = ie[1];
		const u8 *const ieData = ie + 2;
		if(ieSize > left - 2) break;

		static const u8 wpaId[4] = {0x00, 0x50, 0xF2, 0x01};
		if(ie[0] == IE_SSID && ieSize < sizeof(ap->ssid))
		{
			memcpy(ap->ssid, ieData, ieSize);
			ap->ssid[ieSize] = '\0';
		}
		else if(ie[0] == IE_RSN)
		{
			ap->security = AR6K_SEC_WPA2;
			if(ieSize + 2 <= sizeof(ap->rsnIe)) memcpy(ap->rsnIe, ie, ieSize + 2);
		}
		else if(ie[0] == IE_VENDOR && ieSize >= 4 && memcmp(ieData, wpaId, 4) == 0 && ap->security != AR6K_SEC_WPA2)
		{
			ap->security = AR6K_SEC_WPA;
		}

		ie   += 2 + ieSize;
		left -= 2 + ieSize;
	}
}

static void addAp(Ar6kAp *const aps, const u32 maxAps, u32 *const numAps, const Ar6kAp *const ap)
{
	for(u32 i = 0; i < *numAps; i++)
	{
		if(memcmp(aps[i].bssid, ap->bssid, 6) == 0)
		{
			// Beacons can be picked up on neighboring channels. Keep the strongest.
			if(ap->snr > aps[i].snr) aps[i] = *ap;
			return;
		}
	}

	if(*numAps < maxAps)
	{
		aps[(*numAps)++] = *ap;
		return;
	}

	// Full. Replace the weakest.
	u32 weakest = 0;
	for(u32 i = 1; i < maxAps; i++)
		if(aps[i].snr < aps[weakest].snr) weakest = i;
	if(ap->snr > aps[weakest].snr) aps[weakest] = *ap;
}

static u32 setScanParams(const u16 activeTime, const u16 passiveTime, const u8 flags)
{
	const ScanParams params = {0xFFFF, 0xFFFF, 0xFFFF, activeTime, passiveTime, 3, flags, 0, 0, 0};
	return sendCmd(CMD_SET_SCAN_PARAMS, &params, sizeof(params));
}

static u32 setChannel(const u16 channel)
{
	const ChannelParams params = {0, 0, 3, 1, channel};
	return sendCmd(CMD_SET_CHANNEL_PARAMS, &params, sizeof(params));
}

static u32 scanChannel(const u16 channel, Ar6kAp *const aps, const u32 maxAps, u32 *const numAps)
{
	TRY(setChannel(channel));
	TRY(setScanParams(20, LISTEN_TIME_MS, 1));

	// The filter is reset after each scan.
	TRY(setBssFilter(BSS_FILTER_ALL));

	const StartScan startScan = {0, 0, 20, 0, 0, 0, 0};
	TRY(sendCmd(CMD_START_SCAN, &startScan, sizeof(startScan)));

	for(u32 i = 0; i < 500; i++)
	{
		u16 id;
		const u8 *data;
		u32 size;
		TRY(nextEvent(&id, &data, &size, 2000));

		if(id == EVENT_SCAN_COMPLETE) return 0;
		if(id == EVENT_BSS_INFO && size >= sizeof(BssInfo))
		{
			Ar6kAp ap;
			parseBssInfo(data, size, &ap);
			addAp(aps, maxAps, numAps, &ap);
		}
	}

	return AR6K_ERR_TIMEOUT;
}

u32 AR6K_wmiScan(Ar6kAp *const aps, u32 *const numAps)
{
	const u32 maxAps = *numAps;
	*numAps = 0;

	// Reserved, number of channels, channels (2 each).
	const u8 *data;
	u32 size;
	TRY(sendCmd(CMD_GET_CHANNEL_LIST, NULL, 0));
	TRY(waitEvent(CMD_GET_CHANNEL_LIST, &data, &size));
	if(size < 2 || data[1] == 0 || data[1] > MAX_CHANNELS || size < 2u + data[1] * 2u) return AR6K_ERR_PROTOCOL;

	// The packet buffer gets reused so copy the list.
	u16 channels[MAX_CHANNELS];
	const u32 numChannels = data[1];
	memcpy(channels, data + 2, numChannels * 2);

	for(u32 i = 0; i < numChannels; i++) TRY(scanChannel(channels[i], aps, maxAps, numAps));

	return setBssFilter(BSS_FILTER_NONE);
}

u32 AR6K_wmiScanChannel(const u16 channel, Ar6kAp *const aps, u32 *const numAps)
{
	const u32 maxAps = *numAps;
	*numAps = 0;
	TRY(scanChannel(channel, aps, maxAps, numAps));

	return setBssFilter(BSS_FILTER_NONE);
}

static u32 sendCmd8(const u16 id, const u8 val)
{
	return sendCmd(id, &val, 1);
}

u32 AR6K_wmiConnect(const Ar6kAp *const ap)
{
	const RsnInfo rsn = wpaParseRsn(ap->rsnIe);
	if(!rsn.usable) return AR6K_ERR_PROTOCOL;

	TRY(setBssFilter(BSS_FILTER_CURRENT));
	TRY(setScanParams(200, 200, 5)); // Active scan on connect.
	TRY(setChannel(ap->channel));
	TRY(sendCmd8(CMD_SET_POWER_MODE, POWER_MODE_MAX_PERF));

	const CreatePstream stream = {20, 20, 9999999, 0xFFFFFFFFu, 0, 83200, 83200, 83200, 0, 0, 6000000, 8192, 0,
	                              0x80D0, 0x0D0, 0, 2, 0xFF, 1, 0, 5, 0};
	TRY(sendCmd(CMD_CREATE_PSTREAM, &stream, sizeof(stream)));
	TRY(sendCmd8(CMD_SET_WSC_STATUS, 0));
	TRY(sendCmd8(CMD_SET_DISC_TIMEOUT, 5));
	TRY(sendCmd8(CMD_SET_KEEPALIVE, 0));

	Connect params = {1, 1, 5, WPA_CIPHER_AES, 0, rsn.groupCipher, 0, strlen(ap->ssid), {0}, ap->channel, {0}, 0};
	memcpy(params.ssid, ap->ssid, params.ssidSize);
	memcpy(params.bssid, ap->bssid, 6);
	return sendCmd(CMD_CONNECT, &params, sizeof(params));
}

u32 AR6K_wmiDisconnect(void)
{
	return sendCmd(CMD_DISCONNECT, NULL, 0);
}

// Returns the RSN element from the association request. The AP compares it with the one in the key exchange.
static const u8* findSentRsn(const ConnectEvent *const event, const u32 size)
{
	const u32 start = event->beaconIeSize + 4u; // Skip capabilities and listen interval.
	const u32 end   = event->beaconIeSize + event->requestSize;
	if(sizeof(ConnectEvent) + end > size) return NULL;

	u32 pos = start;
	while(pos + 2 <= end)
	{
		const u8 *const ie = &event->data[pos];
		if(ie[1] > end - pos - 2) break;
		if(ie[0] == IE_RSN && ie[1] + 2u <= WPA_MAX_IE_SIZE) return ie;
		pos += 2u + ie[1];
	}

	return NULL;
}

static void parseEvent(const u8 *const data, const u32 size, Ar6kEthPacket *const out)
{
	const u16 id = *(const u16*)data;
	const u8 *const params = data + 2;
	const u32 paramsSize = size - 2;
	g_lastEvent = id;

	if(id == EVENT_CONNECT && paramsSize >= sizeof(ConnectEvent))
	{
		out->kind = AR6K_PACKET_CONNECTED;
		out->data = findSentRsn((const ConnectEvent*)params, paramsSize);
	}
	else if(id == EVENT_DISCONNECT && paramsSize >= 9)
	{
		// Protocol reason (2), BSSID (6), reason.
		out->kind = AR6K_PACKET_DISCONNECTED;
		out->type = (u32)params[8]<<8 | params[0];
	}
	else if(id == EVENT_CMD_ERROR && paramsSize >= 2)
	{
		out->kind = AR6K_PACKET_ERROR;
		out->type = *(const u16*)params;

		DsrTry *const t = curTry();
		if(t->numRejected < 2) t->rejected[t->numRejected] = out->type | (paramsSize > 2 ? (u32)params[2]<<16 : 0);
		t->numRejected++;
	}
}

u32 AR6K_wmiReceive(Ar6kEthPacket *const packet, const u32 timeoutMs)
{
	Ar6kPacket raw;
	TRY(AR6K_htcReceive(&raw, timeoutMs));

	memset(packet, 0, sizeof(Ar6kEthPacket));
	if(raw.endpoint == AR6K_htcGetEndpoint(AR6K_SVC_WMI))
	{
		if(raw.size >= 2) parseEvent(raw.data, raw.size, packet);
		return 0;
	}

	const DataHeader *const header = (const DataHeader*)raw.data;
	if(raw.endpoint == 0 || raw.size < sizeof(DataHeader) || (header->info & 3u) != DATA_INFO_NORMAL ||
	   memcmp(header->snap, g_snapHeader, sizeof(g_snapHeader)) != 0) return 0;

	packet->kind = AR6K_PACKET_DATA;
	packet->type = (u32)header->type[0]<<8 | header->type[1];
	memcpy(packet->dst, header->dst, 6);
	memcpy(packet->src, header->src, 6);
	packet->data = header->data;
	packet->size = raw.size - sizeof(DataHeader);

	return 0;
}

u32 AR6K_wmiSend(const u8 dst[6], const u16 type, const void *const data, const u32 size)
{
	DataHeader header;
	header.rssi = 0;
	// The highest priority like DSiWifi does for the key exchange.
	header.info = DATA_INFO_NORMAL | DATA_INFO_PRIORITY(type == 0x888E ? 7u : 0u);
	memcpy(header.dst, dst, 6);
	memcpy(header.src, g_mac, 6);
	const u32 fullSize = sizeof(header.snap) + sizeof(header.type) + size;
	header.size[0] = fullSize>>8;
	header.size[1] = fullSize;
	memcpy(header.snap, g_snapHeader, sizeof(g_snapHeader));
	header.type[0] = type>>8;
	header.type[1] = type;

	return AR6K_htcSend(AR6K_htcGetEndpoint(AR6K_SVC_BE), &header, sizeof(header), data, size);
}

u32 AR6K_wmiSync(void)
{
	// The firmware waits until it gets the marker on all endpoints in the bit mask.
	TRY(sendCmd8(CMD_SYNCHRONIZE, 1u<<0)); // Best effort.
	const u8 marker[2] = {0, DATA_INFO_SYNC};
	return AR6K_htcSend(AR6K_htcGetEndpoint(AR6K_SVC_BE), marker, sizeof(marker), NULL, 0);
}

static u32 sendKey(const AddKey *const params)
{
	return sendCmd(CMD_ADD_CIPHER_KEY, params, (curTry()->variant & 1u ? offsetof(AddKey, mac) : sizeof(AddKey)));
}

u32 AR6K_wmiSetPairwiseKey(const u8 key[16])
{
	AddKey params = {0, WPA_CIPHER_AES, KEY_USAGE_PAIRWISE, 16, {0}, {0}, 3, {0}};
	memcpy(params.key, key, 16);
	return sendKey(&params);
}

u32 AR6K_wmiSetGroupKey(const u8 index, const u8 *const key, const u8 keySize, const u8 rsc[8])
{
	AddKey params = {index, WPA_CIPHER_AES, KEY_USAGE_GROUP, keySize, {0}, {0}, 3, {0}};
	if(keySize > sizeof(params.key)) return AR6K_ERR_PROTOCOL;

	memcpy(params.rsc, rsc, 8);
	memcpy(params.key, key, keySize);
	if(keySize == 32)
	{
		// The chip wants the 2 signature keys of TKIP in the opposite order.
		params.cipher = WPA_CIPHER_TKIP;
		memcpy(&params.key[16], &key[24], 8);
		memcpy(&params.key[24], &key[16], 8);
	}

	return sendKey(&params);
}
