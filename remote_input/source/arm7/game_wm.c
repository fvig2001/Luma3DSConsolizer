// SPDX-License-Identifier: GPL-3.0-or-later
/*
    Nintendo Wi-Fi Connection for DS games while remote input uses the Wi-Fi chip.

    The game's ARM7 wireless manager (WM) only knows the radio of the DS, which remote input has taken away (see
    ds_remote_wl.h). For Nintendo WFC the game only needs to find an access point, join it and send and receive data
    frames ("DCF"). We are already connected to one, so we answer exactly these requests ourselves and carry the frames
    over our connection (game_net.c). The game sees an open network, whatever security the real one has. Everything
    else, for example local wireless with other DS consoles, still goes to the original code and finds nobody.

    The requests come from the ARM9 and are dispatched on the ARM7 through a table of 46 functions, indexed by the API
    ID. The table is in the part of the game's code that runs in VRAM. A copy of it stays in RAM ("shelter") and is
    copied to VRAM each time the game starts its wireless library. We replace entries in both.

    The handlers run in the game's WM thread, like the originals. Nothing here waits: the game's frames are only put
    into a queue and our core sends them in its next run. Received frames are given to the game in the interrupt
    handler of the host, the same way as ds_remote_wl.h reports sent beacons.

    Based on wm_twl.c of gen4-wpa (Apache-2.0, see gen4wpa_license.txt), which does the same with the Wi-Fi chip of the
    DSi. The structures were taken from there. Only the games that it was tested with are changed: Pokemon Diamond,
    Pearl, Platinum, HeartGold and SoulSilver.
*/

#include <string.h>
#include "types.h"
#include "platform.h"
#include "wifi/game_net.h"
#include "wifi/wifi.h"

#ifndef GN_TEST
typedef u32 GnWord; // A word in the game's memory, for example an address.
#define REG_VRAMSTAT       (*(vu8*)0x04000240)
#define REG_IME            (*(vu32*)0x04000208)
#define REG_IPC_FIFO_CNT   (*(vu16*)0x04000184)
#define REG_IPC_FIFO_SEND  (*(vu32*)0x04000188)
#define GAME_CODE          (*(vu32*)0x027FFE0C)
#define UNIT_CODE          (*(vu8*)0x027FFE12)
#define GN_ADDR(ptr)       ((u32)(ptr))
#define GN_PTR(addr)       ((void*)(addr))
#endif

#define WM_API_COUNT       (46u)
#define EXT_START          (0x06000000u)
#define EXT_END            (0x06040000u)
#define VRAM_SCAN_END      (0x06020000u)
#define SCAN_WORDS         (2048u)  // Per call, so finding the table doesn't stop the game.
#define VRAM_SCAN_WORDS    (4096u)  // VRAM is faster.
#define FIND_TRIES         (8u)
#define FIND_DELAY         (120u)   // Calls between tries.

// WM API IDs.
enum
{
	WM_APIID_INITIALIZE    = 0,
	WM_APIID_RESET         = 1,
	WM_APIID_END           = 2,
	WM_APIID_ENABLE        = 3,
	WM_APIID_DISABLE       = 4,
	WM_APIID_POWER_OFF     = 6,
	WM_APIID_END_SCAN      = 11,
	WM_APIID_START_CONNECT = 12,
	WM_APIID_DISCONNECT    = 13,
	WM_APIID_START_DCF     = 17,
	WM_APIID_SET_DCF_DATA  = 18,
	WM_APIID_END_DCF       = 19,
	WM_APIID_START_SCAN_EX = 38
};

enum
{
	WM_ERRCODE_SUCCESS       = 0,
	WM_ERRCODE_FAILED        = 1,
	WM_ERRCODE_ILLEGAL_STATE = 3,
	WM_ERRCODE_INVALID_PARAM = 6
};

enum
{
	WM_STATECODE_PARENT_NOT_FOUND         = 4,
	WM_STATECODE_PARENT_FOUND             = 5,
	WM_STATECODE_CONNECT_START            = 6,
	WM_STATECODE_CONNECTED                = 7,
	WM_STATECODE_DCF_IND                  = 15,
	WM_STATECODE_DISCONNECTED_FROM_MYSELF = 26
};

enum
{
	WM_STATE_IDLE      = 2,
	WM_STATE_CLASS1    = 3,
	WM_STATE_SCAN      = 5,
	WM_STATE_CHILD     = 8,
	WM_STATE_DCF_CHILD = 11
};

// WMStatus.
#define WMST_state              0x000
#define WMST_dcf_flag           0x010
#define WMST_ks_flag            0x014
#define WMST_VSyncFlag          0x01C
#define WMST_mp_parentSize      0x030
#define WMST_mp_childSize       0x032
#define WMST_mp_readyBitmap     0x086
#define WMST_dcf_destAdr        0x0A2
#define WMST_dcf_recvBufSel     0x0AE
#define WMST_dcf_recvBuf        0x0B0
#define WMST_dcf_recvBufSize    0x0B8
#define WMST_curr_tgid          0x0BA
#define WMST_linkLevel          0x0BC
#define WMST_beaconIndicateFlag 0x0C2
#define WMST_MacAddress         0x0E0
#define WMST_child_bitmap       0x182
#define WMST_pInfoBuf           0x184
#define WMST_aid                0x188
#define WMST_parentMacAddress   0x18A
#define WMST_scan_channel       0x190
#define WMST_wepMode            0x196
#define WMST_wep_flag           0x198
#define WMST_wepKey             0x19C
#define WMST_enableChannel      0x1F4

// WMArm7Buf.
#define WM7BUF_connectPInfo     0x10
#define WM_BSS_DESC_SIZE        192u

// WMBssDesc.
#define BSS_length              0x00
#define BSS_rssi                0x02
#define BSS_bssid               0x04
#define BSS_ssidLength          0x0A
#define BSS_ssid                0x0C
#define BSS_capaInfo            0x2C
#define BSS_rateBasic           0x2E
#define BSS_rateSupport         0x30
#define BSS_beaconPeriod        0x32
#define BSS_dtimPeriod          0x34
#define BSS_channel             0x36
#define BSS_gameInfoLength      0x3C
#define BSS_FIXED_SIZE          0x40u

// WMDcfRecvBuf.
#define DCF_length              0x06
#define DCF_rate_rssi           0x0E
#define DCF_destAdrs            0x18
#define DCF_srcAdrs             0x1E
#define DCF_data                0x2C
#define WM_DCF_MAX_SIZE         1508u

// WMStartScanExReq.
#define SCANEX_channelList      0x02
#define SCANEX_scanBuf          0x04
#define SCANEX_scanBufSize      0x08
#define SCANEX_bssid            0x0C
#define SCANEX_scanType         0x12
#define SCANEX_ssidLength       0x14
#define SCANEX_ssid             0x16
#define SCANEX_ssidMatchLength  0x36

// WMStartConnectReq.
#define CONN_pInfo              0x04

// WMSetDCFDataReq.
#define DCFDATA_destAdr         0x04
#define DCFDATA_data            0x0C
#define DCFDATA_size            0x10

#define LLC_SIZE                8u  // AA AA 03 00 00 00 and the ethernet type.

#define ST16(off)  (*(vu16*)(g_status + (off)))
#define ST32(off)  (*(vu32*)(g_status + (off)))

// What g_shared.net[] contains.
typedef enum
{
	GN_STAT_FLAGS    = 0, // See GN_FLAG_*.
	GN_STAT_SCANS    = 1, // Scans we answered with our network.
	GN_STAT_CONNECTS = 2,
	GN_STAT_RECEIVED = 3,
	GN_STAT_SENT     = 4,
	GN_STAT_DROPPED  = 5, // Bits 0-15: received, 16-31: sent.
	GN_STAT_REQUESTS = 6, // Requests that reached our functions.
	GN_STAT_LAST     = 7  // Bits 0-7: Last API ID, 8-15: last error code we returned.
} GnStat;

#define GN_FLAG_GAME      BIT(0) // One of the tested games.
#define GN_FLAG_TABLE     BIT(1) // Found in RAM.
#define GN_FLAG_VRAM      BIT(2) // Found in VRAM.
#define GN_FLAG_FUNCS     BIT(3) // Found the functions for answering the ARM9.
#define GN_FLAG_REPORTS   BIT(4) // Found the buffer for reports in interrupts.
#define GN_FLAG_SCANNED   BIT(5)
#define GN_FLAG_CONNECTED BIT(6)
#define GN_FLAG_GAVE_UP   BIT(7) // No table found.

typedef void (*WmRequestFunc)(void *msg);
typedef void* (*GetBufferFunc)(void);
typedef void (*ReturnResultFunc)(void *buf);

static GnWord *g_ramTable, *g_vramTable;
static GnWord g_orig[WM_API_COUNT];
static bool g_haveOrig, g_vramChecked;
static u8 g_lastVramStat;
static GnWord g_vramPos;

static u8 *g_status;   // WMStatus of the game.
static u8 *g_wm7buf;   // WMArm7Buf.
static bool g_scanned; // We answered the last scan, so the end of it is ours too.
static bool g_connected;

static GetBufferFunc g_getBuffer;
static ReturnResultFunc g_returnResult;
static const vu32 *g_mutex;   // For reports in interrupts, like in ds_remote_wl.h.
static vu16 *g_busy;
static const u8 *g_bufferPtr;

static u32 g_game = 0;   // 0: Not checked yet, 1: Yes, 2: No.
static u32 g_findTries, g_findDelay, g_scanRange;
static GnWord g_scanPos;

static void put16(u8 *const p, const u32 val)
{
	p[0] = val;
	p[1] = val>>8;
}

static void put32(u8 *const p, const u32 val)
{
	put16(p, val);
	put16(p + 2, val>>16);
}

static u32 get16(const u8 *const p)
{
	return p[0] | (u32)p[1]<<8;
}

static u32 get32(const u8 *const p)
{
	return get16(p) | get16(p + 2)<<16;
}

static bool isMainRam(const GnWord addr)
{
	return addr >= 0x02000000u && addr < 0x03000000u && (addr & 3) == 0;
}

#ifndef GN_CALL_ORIG
#define GN_CALL_ORIG(id, msg)  ((WmRequestFunc)GN_PTR(g_orig[id]))(msg)
#endif

static void callOrig(const u32 id, void *const msg)
{
	GN_CALL_ORIG(id, msg);
}

static void stat(const GnStat index, const u32 add)
{
	g_shared.net[index] += add;
}

static void setFlag(const u32 flag)
{
	g_shared.net[GN_STAT_FLAGS] |= flag;
}

static void clearFlag(const u32 flag)
{
	g_shared.net[GN_STAT_FLAGS] &= ~flag;
}

// ---------------------------------------------------------------------------------------------------------------------
// Answers to the ARM9.
// ---------------------------------------------------------------------------------------------------------------------

static u8* cbBegin(const u32 apiId, const u32 error)
{
	u8 *const cb = (u8*)g_getBuffer();
	memset(cb, 0, 0x80);
	put16(cb, apiId);
	put16(cb + 2, error);
	g_shared.net[GN_STAT_LAST] = apiId | error<<8;
	return cb;
}

static void cbSimple(const u32 apiId, const u32 error)
{
	g_returnResult(cbBegin(apiId, error));
}

static u32 linkLevel(const u32 snr)
{
	if(snr >= 20) return 3;
	if(snr >= 14) return 2;
	if(snr >= 8)  return 1;
	return 0;
}

static u32 channelOf(const Ar6kAp *const ap)
{
	if(ap->channel == 2484) return 14;
	return (ap->channel - 2407) / 5;
}

static void sendConnectInd(const u32 state, const u8 mac[6])
{
	u8 *const cb = cbBegin(WM_APIID_START_CONNECT, WM_ERRCODE_SUCCESS);
	put16(cb + 8, state);
	put16(cb + 10, ST16(WMST_aid));
	memcpy(cb + 16, mac, 6);
	put16(cb + 22, ST16(WMST_mp_parentSize));
	put16(cb + 24, ST16(WMST_mp_childSize));
	g_returnResult(cb);
}

static void clearChildState(const u32 newState)
{
	const u32 ime = REG_IME;
	REG_IME = 0;
	ST16(WMST_child_bitmap)       = 0;
	ST16(WMST_mp_readyBitmap)     = 0;
	ST32(WMST_ks_flag)            = 0;
	ST32(WMST_dcf_flag)           = 0;
	ST32(WMST_VSyncFlag)          = 0;
	ST32(WMST_wep_flag)           = 0;
	ST16(WMST_wepMode)            = 0;
	memset(g_status + WMST_wepKey, 0, 80);
	ST16(WMST_beaconIndicateFlag) = 0;
	ST16(WMST_state)              = newState;
	REG_IME = ime;
}

// The game should use the address of the Wi-Fi chip, which the router knows. The original Initialize and Enable get the
// one of the DS from ds_remote_wl.h.
static void fixMac(void)
{
	const u8 *const mac = wifiGetMac();
	if(g_status != NULL && mac != NULL) memcpy(g_status + WMST_MacAddress, mac, 6);
}

static void endConnection(void)
{
	g_scanned = false;
	if(!g_connected) return;
	g_connected = false;
	gameNetEnable(false);
	clearFlag(GN_FLAG_CONNECTED);
}

// ---------------------------------------------------------------------------------------------------------------------
// The functions in the table. They run in the game's WM thread.
// ---------------------------------------------------------------------------------------------------------------------

static void findFunctions(void);

static bool ready(void)
{
	if(g_getBuffer == NULL) findFunctions();
	return g_status != NULL && g_wm7buf != NULL && g_getBuffer != NULL;
}

static void captureBuffers(void *const msg)
{
	const u8 *const req = (const u8*)msg;
	if(isMainRam(get32(req + 4))) g_wm7buf = (u8*)GN_PTR(get32(req + 4));
	if(isMainRam(get32(req + 8))) g_status = (u8*)GN_PTR(get32(req + 8));
}

static void hInitialize(void *const msg)
{
	stat(GN_STAT_REQUESTS, 1);
	captureBuffers(msg);
	endConnection();
	callOrig(WM_APIID_INITIALIZE, msg);
	fixMac();
}

static void hEnable(void *const msg)
{
	stat(GN_STAT_REQUESTS, 1);
	captureBuffers(msg);
	endConnection();
	callOrig(WM_APIID_ENABLE, msg);
	fixMac();
}

static void hReset(void *const msg)
{
	stat(GN_STAT_REQUESTS, 1);
	endConnection();
	callOrig(WM_APIID_RESET, msg);
}

static void hEnd(void *const msg)
{
	stat(GN_STAT_REQUESTS, 1);
	endConnection();
	callOrig(WM_APIID_END, msg);
}

static void hPowerOff(void *const msg)
{
	stat(GN_STAT_REQUESTS, 1);
	endConnection();
	callOrig(WM_APIID_POWER_OFF, msg);
}

static void writeBssDesc(u8 *const d, const Ar6kAp *const ap, const u32 ssidSize)
{
	memset(d, 0, BSS_FIXED_SIZE);
	put16(d + BSS_length, BSS_FIXED_SIZE / 2);
	put16(d + BSS_rssi, (ap->snr > 63 ? 63 : ap->snr)<<2 | 2);
	memcpy(d + BSS_bssid, ap->bssid, 6);
	put16(d + BSS_ssidLength, ssidSize);
	memcpy(d + BSS_ssid, ap->ssid, ssidSize);
	put16(d + BSS_capaInfo, 0x0001);   // An access point without security. We do the security.
	put16(d + BSS_rateBasic, 0x0003);  // 1 and 2 MBit/s like the DS.
	put16(d + BSS_rateSupport, 0x0003);
	put16(d + BSS_beaconPeriod, 100);
	put16(d + BSS_dtimPeriod, 1);
	put16(d + BSS_channel, channelOf(ap));
}

// Nintendo WFC searches one channel after the other. Our network is the only one it finds, on its channel.
static void hStartScanEx(void *const msg)
{
	stat(GN_STAT_REQUESTS, 1);
	Ar6kAp ap;
	if(!ready() || !wifiGetAp(&ap))
	{
		callOrig(WM_APIID_START_SCAN_EX, msg);
		return;
	}
	fixMac();

	const u8 *const req = (const u8*)msg;
	const u32 state = ST16(WMST_state);
	u32 channels = get16(req + SCANEX_channelList);
	u8 *const scanBuf = (u8*)GN_PTR(get32(req + SCANEX_scanBuf));
	const u32 bufSize = get16(req + SCANEX_scanBufSize);

	if(state != WM_STATE_IDLE && state != WM_STATE_CLASS1 && state != WM_STATE_SCAN)
	{
		u8 *const cb = cbBegin(WM_APIID_START_SCAN_EX, WM_ERRCODE_ILLEGAL_STATE);
		put16(cb + 8, WM_STATECODE_PARENT_NOT_FOUND);
		g_returnResult(cb);
		return;
	}

	channels &= ST16(WMST_enableChannel)>>1;
	if(channels == 0 || !isMainRam(GN_ADDR(scanBuf)) || bufSize < BSS_FIXED_SIZE)
	{
		u8 *const cb = cbBegin(WM_APIID_START_SCAN_EX, WM_ERRCODE_INVALID_PARAM);
		put16(cb + 8, WM_STATECODE_PARENT_NOT_FOUND);
		g_returnResult(cb);
		return;
	}

	ST32(WMST_pInfoBuf)     = GN_ADDR(scanBuf);
	ST16(WMST_scan_channel) = get16(req + SCANEX_channelList);
	ST16(WMST_state)        = WM_STATE_SCAN;
	g_scanned = true;
	setFlag(GN_FLAG_SCANNED);

	u32 ssidSize = get16(req + SCANEX_ssidLength);
	if(ssidSize > 32) ssidSize = 32;
	u32 matchSize = (get16(req + SCANEX_scanType) >= 2 ? get16(req + SCANEX_ssidMatchLength) : ssidSize);
	if(matchSize > ssidSize) matchSize = ssidSize;

	static const u8 broadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
	const u8 *const bssid = req + SCANEX_bssid;
	const u32 apSsidSize = strlen(ap.ssid);
	const u32 channel = channelOf(&ap);
	const bool found = channel >= 1 && channel <= 14 && (channels & BIT(channel - 1)) != 0 && apSsidSize > 0
	                && (memcmp(bssid, broadcast, 6) == 0 || memcmp(bssid, ap.bssid, 6) == 0)
	                && (matchSize == 0 || (apSsidSize >= matchSize && memcmp(ap.ssid, req + SCANEX_ssid, matchSize) == 0));

	u8 *const cb = cbBegin(WM_APIID_START_SCAN_EX, WM_ERRCODE_SUCCESS);
	memset(scanBuf, 0, bufSize);
	if(found)
	{
		writeBssDesc(scanBuf, &ap, apSsidSize);
		put32(cb + 16, GN_ADDR(scanBuf));
		put16(cb + 80, linkLevel(ap.snr));
		stat(GN_STAT_SCANS, 1);
	}
	put16(cb + 8, found ? WM_STATECODE_PARENT_FOUND : WM_STATECODE_PARENT_NOT_FOUND);
	put16(cb + 10, get16(req + SCANEX_channelList) & channels);
	put16(cb + 14, found ? 1 : 0);
	g_returnResult(cb);
}

static void hEndScan(void *const msg)
{
	stat(GN_STAT_REQUESTS, 1);
	if(!g_scanned)
	{
		callOrig(WM_APIID_END_SCAN, msg);
		return;
	}
	g_scanned = false;
	if(ST16(WMST_state) != WM_STATE_SCAN)
	{
		cbSimple(WM_APIID_END_SCAN, WM_ERRCODE_ILLEGAL_STATE);
		return;
	}
	ST16(WMST_state) = WM_STATE_IDLE;
	cbSimple(WM_APIID_END_SCAN, WM_ERRCODE_SUCCESS);
}

// Our network: We are already connected. Anything else, for example another DS, goes to the original.
static void hStartConnect(void *const msg)
{
	stat(GN_STAT_REQUESTS, 1);
	const u8 *const req = (const u8*)msg;
	const GnWord pinfoAddr = get32(req + CONN_pInfo);
	const u8 *const pinfo = (const u8*)GN_PTR(pinfoAddr);
	Ar6kAp ap;
	if(!ready() || !isMainRam(pinfoAddr) || !wifiGetAp(&ap) || get16(pinfo + BSS_gameInfoLength) != 0
	|| memcmp(pinfo + BSS_bssid, ap.bssid, 6) != 0)
	{
		callOrig(WM_APIID_START_CONNECT, msg);
		return;
	}
	fixMac();

	if(ST16(WMST_state) != WM_STATE_IDLE)
	{
		u8 *const cb = cbBegin(WM_APIID_START_CONNECT, WM_ERRCODE_ILLEGAL_STATE);
		put16(cb + 8, WM_STATECODE_CONNECT_START);
		g_returnResult(cb);
		return;
	}

	memcpy(g_wm7buf + WM7BUF_connectPInfo, pinfo, WM_BSS_DESC_SIZE);
	{
		u8 *const cb = cbBegin(WM_APIID_START_CONNECT, WM_ERRCODE_SUCCESS);
		put16(cb + 8, WM_STATECODE_CONNECT_START);
		g_returnResult(cb);
	}

	const u32 ime = REG_IME;
	REG_IME = 0;
	ST16(WMST_aid) = 1;
	memcpy(g_status + WMST_parentMacAddress, ap.bssid, 6);
	ST16(WMST_curr_tgid)          = 0;
	ST16(WMST_linkLevel)          = linkLevel(ap.snr);
	ST16(WMST_child_bitmap)       = 1;
	ST16(WMST_mp_readyBitmap)     = 1;
	ST16(WMST_state)              = WM_STATE_CHILD;
	ST16(WMST_beaconIndicateFlag) = 1;
	REG_IME = ime;

	g_connected = true;
	gameNetEnable(true);
	setFlag(GN_FLAG_CONNECTED);
	stat(GN_STAT_CONNECTS, 1);
	sendConnectInd(WM_STATECODE_CONNECTED, ap.bssid);
}

static void hDisconnect(void *const msg)
{
	stat(GN_STAT_REQUESTS, 1);
	if(!g_connected)
	{
		callOrig(WM_APIID_DISCONNECT, msg);
		return;
	}

	const u32 tryBitmap = get32((const u8*)msg + 4) & 0xFFFFu;
	const u32 state = ST16(WMST_state);
	if((state != WM_STATE_CHILD && state != WM_STATE_DCF_CHILD) || ST16(WMST_child_bitmap) == 0)
	{
		u8 *const cb = cbBegin(WM_APIID_DISCONNECT, WM_ERRCODE_ILLEGAL_STATE);
		put16(cb + 8, tryBitmap);
		g_returnResult(cb);
		return;
	}

	u8 mac[6];
	memcpy(mac, g_status + WMST_parentMacAddress, 6);
	endConnection();
	clearChildState(WM_STATE_IDLE);
	sendConnectInd(WM_STATECODE_DISCONNECTED_FROM_MYSELF, mac);

	u8 *const cb = cbBegin(WM_APIID_DISCONNECT, WM_ERRCODE_SUCCESS);
	put16(cb + 8, tryBitmap);
	put16(cb + 10, 1);
	g_returnResult(cb);
}

// The data starts with an LLC header. It is dropped if the queue is full, like on a busy radio.
static void hSetDcfData(void *const msg)
{
	stat(GN_STAT_REQUESTS, 1);
	if(!g_connected)
	{
		callOrig(WM_APIID_SET_DCF_DATA, msg);
		return;
	}

	const u8 *const req  = (const u8*)msg;
	const GnWord addr    = get32(req + DCFDATA_data);
	const u32 size       = get32(req + DCFDATA_size);
	const u8 *const data = (const u8*)GN_PTR(addr);
	memcpy(g_status + WMST_dcf_destAdr, req + DCFDATA_destAdr, 6);

	static const u8 llc[6] = {0xAA, 0xAA, 0x03, 0, 0, 0};
	if(size > LLC_SIZE && isMainRam(addr) && memcmp(data, llc, sizeof(llc)) == 0)
	{
		if(gameNetQueue(req + DCFDATA_destAdr, (u32)data[6]<<8 | data[7], data + LLC_SIZE, size - LLC_SIZE))
			stat(GN_STAT_SENT, 1);
	}
	cbSimple(WM_APIID_SET_DCF_DATA, WM_ERRCODE_SUCCESS);
}

static void hEndDcf(void *const msg)
{
	stat(GN_STAT_REQUESTS, 1);
	if(!g_connected)
	{
		callOrig(WM_APIID_END_DCF, msg);
		return;
	}

	const u32 ime = REG_IME;
	REG_IME = 0;
	if(ST16(WMST_state) != WM_STATE_DCF_CHILD)
	{
		REG_IME = ime;
		cbSimple(WM_APIID_END_DCF, WM_ERRCODE_ILLEGAL_STATE);
		return;
	}
	ST32(WMST_dcf_flag) = 0;
	ST16(WMST_state)    = WM_STATE_CHILD;
	REG_IME = ime;
	cbSimple(WM_APIID_END_DCF, WM_ERRCODE_SUCCESS);
}

static const struct
{
	u8 id;
	WmRequestFunc func;
} g_hooks[] =
{
	{WM_APIID_INITIALIZE,    hInitialize},
	{WM_APIID_RESET,         hReset},
	{WM_APIID_END,           hEnd},
	{WM_APIID_ENABLE,        hEnable},
	{WM_APIID_POWER_OFF,     hPowerOff},
	{WM_APIID_END_SCAN,      hEndScan},
	{WM_APIID_START_CONNECT, hStartConnect},
	{WM_APIID_DISCONNECT,    hDisconnect},
	{WM_APIID_SET_DCF_DATA,  hSetDcfData},
	{WM_APIID_END_DCF,       hEndDcf},
	{WM_APIID_START_SCAN_EX, hStartScanEx}
};

// ---------------------------------------------------------------------------------------------------------------------
// Finding and changing the table.
// ---------------------------------------------------------------------------------------------------------------------

static bool isExt(const GnWord word)
{
	return word >= EXT_START && word < EXT_END;
}

// All entries point into the code in VRAM. 21-23 are the same "not supported" function. Found by gen4-wpa.
static bool isOriginalTable(const GnWord *const table)
{
	for(u32 i = 0; i < WM_API_COUNT; i++) if(!isExt(table[i])) return false;
	if(table[21] != table[22] || table[22] != table[23]) return false;

	u32 same = 0;
	for(u32 i = 1; i < WM_API_COUNT; i++)
		for(u32 j = 0; j < i; j++) if(table[i] == table[j]) { same++; break; }
	return same <= WM_API_COUNT - 40;
}

static GnWord hookFor(const u32 id)
{
	for(u32 i = 0; i < sizeof(g_hooks) / sizeof(g_hooks[0]); i++)
		if(g_hooks[i].id == id) return GN_ADDR(g_hooks[i].func);
	return 0;
}

// The original or already changed by us.
static bool isOurTable(const GnWord *const table)
{
	for(u32 i = 0; i < WM_API_COUNT; i++)
		if(table[i] != g_orig[i] && table[i] != hookFor(i)) return false;
	return true;
}

static void patchTable(GnWord *const table)
{
	for(u32 i = 0; i < sizeof(g_hooks) / sizeof(g_hooks[0]); i++)
	{
		const u32 id = g_hooks[i].id;
		if(table[id] == g_orig[id]) table[id] = GN_ADDR(g_hooks[i].func);
	}
}

// Also after a soft reset, which loads the original again.
static void useTable(GnWord *const table)
{
	if(!g_haveOrig)
	{
		memcpy(g_orig, table, sizeof(g_orig));
		g_haveOrig = true;
	}
	patchTable(table);
}

// Branch targets. Calls between RAM and VRAM go through "ldr pc, [pc, #-4]".
static GnWord branchTarget(const GnWord addr)
{
	const u32 instr = *(const u32*)GN_PTR(addr);
	if(instr>>24 != 0xEB) return 0; // bl
	const GnWord target = addr + 8 + (GnWord)((s32)(instr<<8)>>6);
	const u32 *const code = (const u32*)GN_PTR(target);
	return (code[0] == 0xE51FF004 ? code[1] : target);
}

// The function that waits for the buffer for reports to the ARM9. The addresses we need are behind it. The same as
// dsrWlFindBuffer() in ds_remote_wl.h.
static void findReportBuffer(const u32 *const get)
{
	for(u32 i = 2; i < 24; i++)
	{
		if(get[i] != 0xE12FFF1E) continue; // bx lr
		for(u32 j = 2; j < i; j++)
		{
			// ldr r0, [r0, #x]; ldr r0, [r0, #8]
			if(get[j] != 0xE5900008 || (get[j - 1] & 0xFFFFF000) != 0xE5900000 || (get[i + 2] & 0xFF7FFFFF) != 0x027FFF96)
				continue;
			g_busy      = (vu16*)GN_PTR(get[i + 2]);
			g_bufferPtr = (const u8*)GN_PTR(get[i + 3] + (get[j - 1] & 0xFFF));
			g_mutex     = (const vu32*)GN_PTR(get[i + 1]);
			setFlag(GN_FLAG_REPORTS);
		}
		return;
	}
}

// The original Disable gets a buffer for its answer and sends it, which are the first 2 calls in it. Only when the code
// is in VRAM, so only once the game sends a request through the table (ready()). While the game is still copying its
// code to VRAM, the old contents there can look like calls to other places, and calling those freezes the game.
static void findFunctions(void)
{
	if(g_getBuffer != NULL || !g_haveOrig || (REG_VRAMSTAT & 3) == 0) return;

	const GnWord disable = g_orig[WM_APIID_DISABLE];
	if(disable & 1) return; // Thumb.
	GnWord found[2] = {0, 0};
	u32 numFound = 0;
	for(u32 i = 0; i < 24 && numFound < 2; i++)
	{
		const GnWord target = branchTarget(disable + i * 4);
		if(target != 0) found[numFound++] = target;
	}
	if(numFound < 2 || (found[0] & 3) != 0 || (found[1] & 1) != 0) return;
	for(u32 i = 0; i < 2; i++) if(!isExt(found[i]) && !isMainRam(found[i])) return;

	g_returnResult = (ReturnResultFunc)GN_PTR(found[1]);
	g_getBuffer    = (GetBufferFunc)GN_PTR(found[0]);
	setFlag(GN_FLAG_FUNCS);
	findReportBuffer((const u32*)GN_PTR(found[0]));
}

#ifndef GN_TEST
// Where the shelter can be. The same places as in ds_remote_wl.h, also the ones of nds-bootstrap.
static const GnWord g_ranges[][2] =
{
	{0x027E0000, 0x027FB000}, // Started by the 3DS.
	{0x037C0000, 0x037DC000}, // nds-bootstrap.
	{0x03000000, 0x0301C000}, // nds-bootstrap, ALTERNATIVE.
	{0x027C0000, 0x027D8000}
};

static bool isTestedGame(void)
{
	// Diamond, Pearl, Platinum, HeartGold, SoulSilver in all regions. The 4th letter is the region.
	static const u32 codes[] = {0x414441, 0x415041, 0x555043, 0x4B5049, 0x475049};
	const u32 code = GAME_CODE & 0xFFFFFFu;
	if(UNIT_CODE != 0) return false;
	for(u32 i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) if(code == codes[i]) return true;
	return false;
}

// A bit per call.
static void findTable(void)
{
	if(g_ramTable != NULL || g_findTries >= FIND_TRIES) return;
	if(g_findDelay > 0)
	{
		g_findDelay--;
		return;
	}

	const u32 numRanges = sizeof(g_ranges) / sizeof(g_ranges[0]);
	if(g_scanPos == 0) g_scanPos = g_ranges[g_scanRange][0];
	const GnWord end = g_ranges[g_scanRange][1] - WM_API_COUNT * 4;
	for(u32 i = 0; i < SCAN_WORDS && g_scanPos < end; i++, g_scanPos += 4)
	{
		GnWord *const table = (GnWord*)GN_PTR(g_scanPos);
		if(!isExt(table[0]) || !isExt(table[1])) continue;
		if(g_haveOrig ? isOurTable(table) : isOriginalTable(table))
		{
			g_ramTable = table;
			setFlag(GN_FLAG_TABLE);
			return;
		}
	}
	if(g_scanPos < end) return;

	g_scanPos = 0;
	if(++g_scanRange < numRanges) return;
	g_scanRange = 0;
	g_findDelay = FIND_DELAY;
	if(++g_findTries >= FIND_TRIES) setFlag(GN_FLAG_GAVE_UP);
}

// The copy that is used. Only there while the game's wireless library runs.
static void checkVram(void)
{
	const u8 vramStat = REG_VRAMSTAT & 3;
	if(vramStat != g_lastVramStat)
	{
		g_lastVramStat = vramStat;
		g_vramTable    = NULL;
		g_vramChecked  = false;
		g_vramPos      = EXT_START;
		clearFlag(GN_FLAG_VRAM);
	}
	if(vramStat == 0 || !g_haveOrig) return;

	if(g_vramTable == NULL && !g_vramChecked)
	{
		const GnWord first = g_orig[0], hooked = hookFor(0), end = VRAM_SCAN_END - WM_API_COUNT * 4;
		if(g_vramPos < EXT_START) g_vramPos = EXT_START;
		for(u32 i = 0; i < VRAM_SCAN_WORDS && g_vramPos < end; i++, g_vramPos += 4)
		{
			GnWord *const table = (GnWord*)GN_PTR(g_vramPos);
			if(table[0] != first && table[0] != hooked) continue;
			if(isOurTable(table))
			{
				g_vramTable = table;
				setFlag(GN_FLAG_VRAM);
				break;
			}
		}
		if(g_vramTable == NULL && g_vramPos >= end) g_vramChecked = true;
	}
	if(g_vramTable != NULL) patchTable(g_vramTable);
}
#endif

// ---------------------------------------------------------------------------------------------------------------------
// Received frames for the game. In the interrupt handler of the host.
// ---------------------------------------------------------------------------------------------------------------------

static void deliver(void)
{
	const GameFrame *const frame = gameNetPeek();
	if(frame == NULL) return;

	// Before the game is ready for them. Most of them are broadcasts for others anyway.
	if(!g_connected || ST16(WMST_state) != WM_STATE_DCF_CHILD || ST32(WMST_dcf_flag) == 0)
	{
		gameNetPop();
		return;
	}

	// Is somebody using the buffer or the FIFO? Try again next time.
	if(g_mutex == NULL || g_mutex[2] != 0 || (*g_busy & BIT(0)) || (REG_IPC_FIFO_CNT & BIT(1))) return;
	const GnWord wm = get32(g_bufferPtr);
	if(!isMainRam(wm)) return;
	const GnWord cbAddr = get32((const u8*)GN_PTR(wm) + 8);
	if(!isMainRam(cbAddr)) return;

	const u32 size = LLC_SIZE + frame->size;
	const u32 sel = ST16(WMST_dcf_recvBufSel) ^ 1;
	const GnWord bufAddr = ST32(WMST_dcf_recvBuf + 4 * sel);
	if(size > WM_DCF_MAX_SIZE || DCF_data + size > ST16(WMST_dcf_recvBufSize) || !isMainRam(bufAddr))
	{
		gameNetPop();
		return;
	}
	ST16(WMST_dcf_recvBufSel) = sel;

	u8 *const buf = (u8*)GN_PTR(bufAddr);
	memset(buf, 0, DCF_data);
	put16(buf + DCF_length, size);
	put16(buf + DCF_rate_rssi, 63<<2 | 2);
	memcpy(buf + DCF_destAdrs, frame->dst, 6);
	memcpy(buf + DCF_srcAdrs, frame->src, 6);
	u8 *const llc = buf + DCF_data;
	llc[0] = 0xAA;
	llc[1] = 0xAA;
	llc[2] = 0x03;
	llc[3] = llc[4] = llc[5] = 0;
	llc[6] = frame->type>>8;
	llc[7] = frame->type;
	memcpy(llc + LLC_SIZE, frame->data, frame->size);

	u8 *const cb = (u8*)GN_PTR(cbAddr);
	memset(cb, 0, 16);
	put16(cb, WM_APIID_START_DCF);
	put16(cb + 4, WM_STATECODE_DCF_IND);
	put32(cb + 8, bufAddr);

	*g_busy |= BIT(0); // The ARM9 clears it.
	REG_IPC_FIFO_SEND = cbAddr<<6 | 10; // Channel of the WM library.
	gameNetPop();
	stat(GN_STAT_RECEIVED, 1);
}

static void updateStats(void)
{
	const GameNetStats *const stats = gameNetGetStats();
	g_shared.net[GN_STAT_DROPPED] = (stats->rxDropped & 0xFFFFu) | stats->txDropped<<16;
}

void gameWmDebug(u32 *const out)
{
	out[0] = (u32)g_ramTable;
	out[1] = (u32)g_vramTable;
	out[2] = g_findTries | g_scanRange<<8 | g_game<<16 | (u32)g_haveOrig<<24 | (u32)g_lastVramStat<<28;
	out[3] = (u32)g_status;
}

void gameNetCheck(void)
{
#ifndef GN_TEST
	if(g_game == 0) g_game = (isTestedGame() ? 1 : 2);
	if(g_game != 1) return;
	setFlag(GN_FLAG_GAME);

	findTable();
	if(g_ramTable == NULL) return;
	// After a soft reset the original code is back.
	if(g_haveOrig && !isOurTable(g_ramTable))
	{
		g_ramTable = NULL;
		g_findTries = 0;
		clearFlag(GN_FLAG_TABLE);
		return;
	}
	useTable(g_ramTable);
	checkVram();
#endif
	if(g_status != NULL) deliver();
	updateStats();
}
