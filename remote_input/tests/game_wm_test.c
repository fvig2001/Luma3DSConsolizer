// SPDX-License-Identifier: GPL-3.0-or-later
// Native test of game_wm.c: The game's requests for Nintendo WFC with a made up WMStatus and request table. The game's
// memory is mapped at its real address because the code checks the addresses.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "types.h"
#include "platform.h"
#include "wifi/game_net.h"
#include "wifi/wifi.h"
#include "wifi/input_redirection.h"

#define GN_TEST
typedef uintptr_t GnWord;
static u8 vramStat = 0; // So it doesn't look for the functions in the made up code.
static u32 regIme = 1, fifoSend, fifoSends;
static u16 fifoCnt;
#define REG_VRAMSTAT       vramStat
#define REG_IME            regIme
#define REG_IPC_FIFO_CNT   fifoCnt
#define REG_IPC_FIFO_SEND  fifoSend
#define GN_ADDR(ptr)       ((GnWord)(ptr))
#define GN_PTR(addr)       ((void*)(GnWord)(addr))
static u32 origCalls[46];
#define GN_CALL_ORIG(id, msg)  (origCalls[id]++, (void)(msg))

DsrShared g_shared;
static bool g_apValid;
static Ar6kAp g_ap = {{0xD8, 9, 8, 7, 6, 5}, 2437, 30, AR6K_SEC_WPA2, "Home", {0}};
static const u8 MAC[6] = {0x34, 1, 2, 3, 4, 5};
bool wifiGetAp(Ar6kAp *const out) { if(g_apValid) *out = g_ap; return g_apValid; }
const u8* wifiGetMac(void) { return MAC; }
void netBroadcastUdp(const u16 port, const void *const data, const u32 size) { (void)port; (void)data; (void)size; }
static u8 sentDst[6], sentData[1600]; static u32 sentType, sentSize, sends;
u32 AR6K_wmiSend(const u8 dst[6], const u16 type, const void *const data, const u32 size)
{
	memcpy(sentDst, dst, 6); sentType = type; sentSize = size; memcpy(sentData, data, size); sends++; return 0;
}

#include "../source/arm7/game_wm.c"

#define CHECK(x) do { if(!(x)) { printf("check failed: %s (line %d)\n", #x, __LINE__); exit(1); } } while(0)

// The game's memory.
#define RAM        ((u8*)0x02000000)
#define STATUS     (RAM + 0x1000)
#define WM7BUF     (RAM + 0x2000)
#define CB         (RAM + 0x3000)
#define SCANBUF    (RAM + 0x4000)
#define RECV0      (RAM + 0x5000)
#define RECV1      (RAM + 0x6000)
#define MSG        (RAM + 0x7000)
#define WMBUF      (RAM + 0x7800)
#define DATA       (RAM + 0x8000)
static u32 mutex[3]; static u16 busy; static u8 bufferPtr[4];

static u8 results[16][0x80]; static u32 numResults;
static void* getBuffer(void) { return CB; }
static void returnResult(void *buf) { CHECK(buf == CB && numResults < 16); memcpy(results[numResults++], buf, 0x80); }
static u32 r16(const u8 *p) { return p[0] | p[1]<<8; }
static u32 r32(const u8 *p) { return r16(p) | r16(p + 2)<<16; }

static void msgWords(u32 a, u32 b, u32 c, u32 d, u32 e)
{
	memset(MSG, 0, 0x80); put32(MSG, a); put32(MSG + 4, b); put32(MSG + 8, c); put32(MSG + 12, d); put32(MSG + 16, e);
}

static void scanEx(u32 channels, const char *ssid)
{
	memset(MSG, 0, 0x80); put16(MSG, WM_APIID_START_SCAN_EX); put16(MSG + SCANEX_channelList, channels);
	put32(MSG + SCANEX_scanBuf, (u32)(GnWord)SCANBUF); put16(MSG + SCANEX_scanBufSize, 0x400);
	memset(MSG + SCANEX_bssid, 0xFF, 6); put16(MSG + SCANEX_ssidLength, strlen(ssid)); memcpy(MSG + SCANEX_ssid, ssid, strlen(ssid));
	numResults = 0; hStartScanEx(MSG);
}

static void receive(u16 port, const char *text)
{
	u8 ip[40] = {0x45, 0, 0, 28 + (u8)strlen(text), 0, 0, 0, 0, 64, 17, 0, 0, 192, 168, 1, 1, 192, 168, 1, 77, 0, 53, port>>8, port};
	memcpy(ip + 28, text, strlen(text));
	const Ar6kEthPacket packet = {AR6K_PACKET_DATA, 0x800, {0x34, 1, 2, 3, 4, 5}, {0xD8, 9, 8, 7, 6, 5}, ip, 28 + strlen(text)};
	gameNetHandle(&packet);
}

int main(void)
{
	if(mmap(RAM, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
	{
		printf("mmap failed\n");
		return 1;
	}

	// The table: All entries in the code in VRAM, 21-23 the same.
	static GnWord table[46], other[46];
	for(u32 i = 0; i < 46; i++) table[i] = EXT_START + 0x100 + i * 0x40;
	table[22] = table[23] = table[21];
	memcpy(other, table, sizeof(table));
	CHECK(isOriginalTable(table));
	other[30] = 0x02001000; CHECK(!isOriginalTable(other));
	memcpy(other, table, sizeof(table)); other[22] = other[21] + 4; CHECK(!isOriginalTable(other));
	for(u32 i = 0; i < 46; i++) other[i] = EXT_START; CHECK(!isOriginalTable(other)); // Not different enough.
	useTable(table);
	CHECK(table[WM_APIID_START_SCAN_EX] == GN_ADDR(hStartScanEx) && table[WM_APIID_DISABLE] == g_orig[WM_APIID_DISABLE]);
	CHECK(isOurTable(table)); useTable(table); CHECK(table[WM_APIID_RESET] == GN_ADDR(hReset));
	memcpy(table, g_orig, sizeof(table)); CHECK(isOurTable(table)); patchTable(table); // After a soft reset.
	CHECK(table[WM_APIID_SET_DCF_DATA] == GN_ADDR(hSetDcfData));
	other[0] = 0; CHECK(!isOurTable(other));

	// Without the functions for answering, everything goes to the original.
	msgWords(WM_APIID_INITIALIZE, (u32)(GnWord)WM7BUF, (u32)(GnWord)STATUS, 0, 0);
	hInitialize(MSG); CHECK(origCalls[WM_APIID_INITIALIZE] == 1 && g_status == STATUS && g_wm7buf == WM7BUF);
	CHECK(memcmp(STATUS + WMST_MacAddress, MAC, 6) == 0); // The one of the Wi-Fi chip.
	g_apValid = true; scanEx(1<<5, ""); CHECK(origCalls[WM_APIID_START_SCAN_EX] == 1 && numResults == 0);
	g_getBuffer = getBuffer; g_returnResult = returnResult;

	// Not connected yet: The original says nobody is there.
	g_apValid = false; scanEx(1<<5, ""); CHECK(origCalls[WM_APIID_START_SCAN_EX] == 2 && numResults == 0);
	g_apValid = true;

	// Our network on its channel.
	put16(STATUS + WMST_enableChannel, 0x3FFE); put16(STATUS + WMST_state, WM_STATE_IDLE);
	scanEx(1<<0, ""); CHECK(numResults == 1 && r16(results[0]) == WM_APIID_START_SCAN_EX && r16(results[0] + 2) == 0);
	CHECK(r16(results[0] + 8) == WM_STATECODE_PARENT_NOT_FOUND && r16(results[0] + 14) == 0);
	scanEx(1<<5, "Hom"); CHECK(numResults == 1 && r16(results[0] + 8) == WM_STATECODE_PARENT_FOUND && r16(results[0] + 14) == 1);
	CHECK(r32(results[0] + 16) == (u32)(GnWord)SCANBUF && r16(results[0] + 80) == 3);
	CHECK(memcmp(SCANBUF + BSS_bssid, g_ap.bssid, 6) == 0 && r16(SCANBUF + BSS_ssidLength) == 4 && memcmp(SCANBUF + BSS_ssid, "Home", 4) == 0);
	CHECK(r16(SCANBUF + BSS_channel) == 6 && r16(SCANBUF + BSS_capaInfo) == 1 && r16(SCANBUF + BSS_gameInfoLength) == 0);
	CHECK(r16(STATUS + WMST_state) == WM_STATE_SCAN);
	scanEx(1<<5, "Other"); CHECK(r16(results[0] + 8) == WM_STATECODE_PARENT_NOT_FOUND);
	numResults = 0; hEndScan(MSG); CHECK(numResults == 1 && r16(results[0]) == WM_APIID_END_SCAN && r16(results[0] + 2) == 0);
	CHECK(r16(STATUS + WMST_state) == WM_STATE_IDLE && origCalls[WM_APIID_END_SCAN] == 0);
	hEndScan(MSG); CHECK(origCalls[WM_APIID_END_SCAN] == 1); // Not ours anymore.

	// Another DS goes to the original.
	scanEx(1<<5, ""); hEndScan(MSG); numResults = 0;
	static u8 ds[192]; memcpy(ds, SCANBUF, 192); put16(ds + BSS_gameInfoLength, 16);
	memcpy(RAM + 0x9000, ds, 192); msgWords(WM_APIID_START_CONNECT, 0x02009000, 0, 0, 0);
	hStartConnect(MSG); CHECK(origCalls[WM_APIID_START_CONNECT] == 1 && numResults == 0 && !gameNetEnabled());

	// Our network.
	msgWords(WM_APIID_START_CONNECT, (u32)(GnWord)SCANBUF, 0, 0, 0);
	hStartConnect(MSG); CHECK(origCalls[WM_APIID_START_CONNECT] == 1 && numResults == 2);
	CHECK(r16(results[0] + 8) == WM_STATECODE_CONNECT_START && r16(results[1] + 8) == WM_STATECODE_CONNECTED);
	CHECK(memcmp(results[1] + 16, g_ap.bssid, 6) == 0 && r16(STATUS + WMST_state) == WM_STATE_CHILD && gameNetEnabled());
	CHECK(memcmp(WM7BUF + WM7BUF_connectPInfo, SCANBUF, 192) == 0 && memcmp(STATUS + WMST_parentMacAddress, g_ap.bssid, 6) == 0);

	// What the original StartDCF does.
	put16(STATUS + WMST_state, WM_STATE_DCF_CHILD); put32(STATUS + WMST_dcf_flag, 1);
	put32(STATUS + WMST_dcf_recvBuf, (u32)(GnWord)RECV0); put32(STATUS + WMST_dcf_recvBuf + 4, (u32)(GnWord)RECV1);
	put16(STATUS + WMST_dcf_recvBufSize, 0x620);

	// Sending: LLC header, then IP.
	static const u8 llc[12] = {0xAA, 0xAA, 3, 0, 0, 0, 8, 0, 0x45, 1, 2, 3};
	memcpy(DATA, llc, sizeof(llc)); msgWords(WM_APIID_SET_DCF_DATA, 0, 0, (u32)(GnWord)DATA, sizeof(llc));
	memcpy(MSG + DCFDATA_destAdr, g_ap.bssid, 6); numResults = 0; hSetDcfData(MSG);
	CHECK(numResults == 1 && r16(results[0]) == WM_APIID_SET_DCF_DATA && r16(results[0] + 2) == 0);
	CHECK(gameNetSend() == 0 && sends == 1 && sentType == 0x800 && sentSize == 4 && memcmp(sentData, llc + 8, 4) == 0);
	CHECK(memcmp(sentDst, g_ap.bssid, 6) == 0);
	DATA[0] = 0; hSetDcfData(MSG); CHECK(gameNetSend() == 0 && sends == 1); // Not LLC: Dropped.

	// Receiving: Through the buffer for reports, only if it's free.
	static u8 wm[12]; put32(wm + 8, (u32)(GnWord)CB);
	memcpy(WMBUF, wm, 12); put32(bufferPtr, (u32)(GnWord)WMBUF);
	g_mutex = mutex; g_busy = &busy; g_bufferPtr = bufferPtr;
	receive(INPUT_REDIRECTION_PORT, "keys"); receive(80, "hello"); receive(80, "again");
	mutex[2] = 1; gameNetCheck(); CHECK(fifoSends == 0); mutex[2] = 0;
	fifoCnt = 2; gameNetCheck(); CHECK(fifoSends == 0); fifoCnt = 0;
	memset(CB, 0, 0x80); gameNetCheck(); fifoSends += fifoSend != 0;
	CHECK(fifoSend == ((u32)(GnWord)CB<<6 | 10) && (busy & 1) && r16(CB) == WM_APIID_START_DCF && r16(CB + 4) == WM_STATECODE_DCF_IND);
	CHECK(r32(CB + 8) == (u32)(GnWord)RECV1 && r16(STATUS + WMST_dcf_recvBufSel) == 1);
	CHECK(r16(RECV1 + DCF_length) == 8 + 33 && memcmp(RECV1 + DCF_data, llc, 8) == 0 && memcmp(RECV1 + DCF_data + 8 + 28, "hello", 5) == 0);
	CHECK(memcmp(RECV1 + DCF_srcAdrs, g_ap.bssid, 6) == 0 && memcmp(RECV1 + DCF_destAdrs, MAC, 6) == 0);
	fifoSend = 0; gameNetCheck(); CHECK(fifoSend == 0); // The ARM9 hasn't taken it yet.
	busy = 0; gameNetCheck(); CHECK(fifoSend != 0 && r32(CB + 8) == (u32)(GnWord)RECV0 && memcmp(RECV0 + DCF_data + 36, "again", 5) == 0);
	busy = 0; fifoSend = 0; gameNetCheck(); CHECK(fifoSend == 0 && g_shared.net[GN_STAT_RECEIVED] == 2); // Remote input stays ours.

	// Disconnecting.
	msgWords(WM_APIID_DISCONNECT, 1, 0, 0, 0); numResults = 0; hDisconnect(MSG);
	CHECK(numResults == 2 && r16(results[0] + 8) == WM_STATECODE_DISCONNECTED_FROM_MYSELF && r16(results[1]) == WM_APIID_DISCONNECT);
	CHECK(r16(STATUS + WMST_state) == WM_STATE_IDLE && !gameNetEnabled() && origCalls[WM_APIID_DISCONNECT] == 0);
	receive(80, "late"); gameNetCheck(); CHECK(fifoSend == 0);
	hDisconnect(MSG); hSetDcfData(MSG); hEndDcf(MSG); hReset(MSG);
	CHECK(origCalls[WM_APIID_DISCONNECT] == 1 && origCalls[WM_APIID_SET_DCF_DATA] == 1 && origCalls[WM_APIID_END_DCF] == 1);
	CHECK(origCalls[WM_APIID_RESET] == 1);

	// A reset ends our connection, too.
	put16(STATUS + WMST_state, WM_STATE_IDLE); msgWords(WM_APIID_START_CONNECT, (u32)(GnWord)SCANBUF, 0, 0, 0);
	hStartConnect(MSG); CHECK(gameNetEnabled()); hReset(MSG); CHECK(!gameNetEnabled() && origCalls[WM_APIID_RESET] == 2);

	printf("OK\n");
	return 0;
}
