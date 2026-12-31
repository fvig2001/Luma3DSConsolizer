// SPDX-License-Identifier: GPL-3.0-or-later
// Runs the WiFi code on a PC against a simulated chip and access point. Replaces main.c, tmio.c and the hardware.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "types.h"
#include "platform.h"
#include "drivers/tmio.h"
#include "wifi/wifi.h"
#include "wifi/ar6k_boot.h"
#include "wifi/wpa.h"
#include "wifi/wpa_crypto.h"
#include "wifi/input_redirection.h"
#include "wifi/net.h"
#include "wifi/game_net.h"

#ifdef __ARM11__
u32 g_ioBase;
#endif
DsrShared g_shared;
static DsrTry simTry;
DsrTry* curTry(void) { return &simTry; }
static unsigned g_polls;
static bool simBlocking = false;
void coBlock(const bool block) { simBlocking = block; }
void coYield(void) { g_shared.frames++; }
void coWait(void);
void coPoll(void) { if(++g_polls % 40 == 0) coYield(); }
#ifdef __ARM11__
void coWait(void) { coPoll(); }
#else
void coWait(void) { g_polls++; const u32 s = wifiGetStatus()->step; if(s == WIFI_STEP_MSG1 || s == WIFI_STEP_MSG3) coPoll(); else coYield(); }
#endif
u32 getMs(void) { return g_shared.frames * 67 / 4; }
void TIMER_sleepMs(const u32 ms) { const u32 s = getMs(); do coYield(); while(getMs() - s < ms); }
void TIMER_sleepUs(const u32 us) { TIMER_sleepMs(us / 1000); }
u32 PRNG_GetRand0(void) { return rand(); }
u32 PRNG_GetRand1(void) { return rand(); }

#define FAIL(...) do { printf("SIM: " __VA_ARGS__); printf("\n"); exit(1); } while(0)

// ---- AES (encryption only, for wrapping the group key) ----
static u8 sbox[256];
static u8 x2(u8 a) { return a<<1 ^ (a>>7) * 0x1B; }
static void aesInit(void)
{
	u8 p = 1, q = 1;
	do
	{
		p ^= x2(p);
		q ^= q<<1; q ^= q<<2; q ^= q<<4; if(q & 0x80) q ^= 9;
		const u8 r = q ^ (q<<1 | q>>7) ^ (q<<2 | q>>6) ^ (q<<3 | q>>5) ^ (q<<4 | q>>4);
		sbox[p] = r ^ 0x63;
	} while(p != 1);
	sbox[0] = 0x63;
}
static void aesEnc(const u8 key[16], u8 b[16])
{
	u8 k[176]; memcpy(k, key, 16); u8 rc = 1;
	for(int i = 16; i < 176; i += 4)
	{
		u8 t[4]; memcpy(t, &k[i - 4], 4);
		if(i % 16 == 0) { const u8 f = t[0]; t[0] = sbox[t[1]] ^ rc; t[1] = sbox[t[2]]; t[2] = sbox[t[3]]; t[3] = sbox[f]; rc = x2(rc); }
		for(int j = 0; j < 4; j++) k[i + j] = k[i - 16 + j] ^ t[j];
	}
	for(int i = 0; i < 16; i++) b[i] ^= k[i];
	for(int r = 1; r <= 10; r++)
	{
		u8 t[16];
		for(int i = 0; i < 16; i++) t[i] = sbox[b[(i + i % 4 * 4) % 16]];
		for(int c = 0; c < 16 && r < 10; c += 4)
		{
			const u8 a0 = t[c], a1 = t[c+1], a2 = t[c+2], a3 = t[c+3], all = a0 ^ a1 ^ a2 ^ a3;
			t[c] ^= all ^ x2(a0 ^ a1); t[c+1] ^= all ^ x2(a1 ^ a2); t[c+2] ^= all ^ x2(a2 ^ a3); t[c+3] ^= all ^ x2(a3 ^ a0);
		}
		for(int i = 0; i < 16; i++) b[i] = t[i] ^ k[r * 16 + i];
	}
}
static void wrap(const u8 kek[16], const u8 *in, u32 size, u8 *out)
{
	const int n = size / 8; u8 a[8]; memset(a, 0xA6, 8); memcpy(out + 8, in, size);
	for(int j = 0; j < 6; j++) for(int i = 1; i <= n; i++)
	{
		u8 b[16]; memcpy(b, a, 8); memcpy(b + 8, out + 8 * i, 8); aesEnc(kek, b);
		memcpy(a, b, 8); a[7] ^= n * j + i; memcpy(out + 8 * i, b + 8, 8);
	}
	memcpy(out, a, 8);
}

// ---- Chip ----
static const u8 MAC[6] = {0x34, 1, 2, 3, 4, 5}, AP[6] = {0xD8, 9, 8, 7, 6, 5};
static const u8 RSN[22] = {48, 20, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 4, 1, 0, 0, 0x0F, 0xAC, 2, 0, 0};
static const u8 PMK[32] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
static const u8 ROUTER[4] = {192, 168, 1, 1}, OURS[4] = {192, 168, 1, 77};

static bool selected, running;
static u8 func0[0x20000], winData[4], winWrite[4], winRead[4];
static u32 appHost = 0x521000, appVersion, hostInterest[64], socCause;
static u8 bmiIn[600], chipRam[0x20000]; static u32 bmiSize; static u8 bmiOut[64]; static u32 bmiOutPos, bmiOutSize, scratch;
static u8 tx[4096];
static struct { u8 data[2048]; u32 size; } queue[512]; static u32 qHead, qTail;
static int keysSet; static u8 ptk[48], apNonce[32];
static u8 gtk[17] = "GROUPKEYGROUPKEY", gtkIndex = 1; static int groupReplies, renewals; static bool dhcpSilent;
static u32 credits;
// The firmware that the 3DS side left in the chip's RAM. Turning function 1 off and on with time in between damages it.
static bool ramFw = true, func1Off; static u32 uploads, ramBootFails;

static void bmiReply(const void *d, u32 s) { if(bmiOutPos == bmiOutSize) bmiOutPos = bmiOutSize = 0; memcpy(&bmiOut[bmiOutSize], d, s); bmiOutSize += s; }
static u32 diagRead(u32 a)
{
	if(a == 0x40EC) return 0x0D000001;
	if(a == 0x40C0) return socCause;
	if(a >= 0x520000 && a < 0x520100) return hostInterest[(a - 0x520000) / 4];
	if(a == 0x52F010) return 0x609C0202;
	if(a == 0x524C00 || a == 0x527000 || a == 0x53FE18) return 0x12345678; // Firmware.
	FAIL("diag read %X", a);
}
static void diagWrite(u32 a, u32 v)
{
	if(a == 0x4000 && v == 0x100) { socCause = 2; running = false; bmiSize = bmiOutPos = bmiOutSize = 0; memset(hostInterest, 0, sizeof(hostInterest)); }
	else if(a == appHost && running) appVersion = v;
	else FAIL("diag write %X=%X", a, v);
}
static void frame(u8 ep, const void *d, u32 s)
{
	u8 *const f = queue[qTail % 512].data; memset(f, 0xEE, 2048);
	// Returns the used credit in a trailer.
	f[0] = ep; f[1] = 2; f[2] = (s + 4); f[3] = (s + 4)>>8; f[4] = 4; f[5] = 0;
	memcpy(f + 6, d, s); const u8 trailer[4] = {1, 2, 1, (u8)credits}; memcpy(f + 6 + s, trailer, 4); credits = 0;
	queue[qTail++ % 512].size = (6 + s + 4 + 127) & ~127u;
}
static void event(u16 id, const void *d, u32 s) { u8 b[1900]; memcpy(b, &id, 2); memcpy(b + 2, d, s); frame(1, b, s + 2); }
static void ethFrom(const u8 src[6], const u8 dst[6], u16 type, const void *d, u32 s)
{
	u8 b[1900] = {20, 0}; memcpy(b + 2, dst, 6); memcpy(b + 8, src, 6); b[14] = (s + 8)>>8; b[15] = s + 8;
	b[16] = b[17] = 0xAA; b[18] = 3; b[22] = type>>8; b[23] = type; memcpy(b + 24, d, s); frame(2, b, s + 24);
}
static void eapol(u16 info, u8 counter, const u8 *nonce, const u8 *kd, u32 kdSize)
{
	u8 p[512] = {2, 3, (95 + kdSize)>>8, 95 + kdSize, 2, info>>8, info, 0, 16}; p[16] = counter;
	memcpy(p + 17, nonce, 32); p[97] = kdSize>>8; p[98] = kdSize; memcpy(p + 99, kd, kdSize);
	if(info & 0x100) { u8 m[20]; hmacSha1(ptk, 16, p, 99 + kdSize, m); memcpy(p + 81, m, 16); }
	ethFrom(AP, MAC, 0x888E, p, 99 + kdSize);
}
static u16 ipSum(const u8 *d, u32 s, u32 sum) { for(u32 i = 0; i < s; i++) sum += i & 1 ? d[i] : d[i]<<8; while(sum>>16) sum = (sum & 0xFFFF) + (sum>>16); return ~sum; }
static void udp(const u8 src[4], const u8 dst[4], const u8 dstMac[6], u16 sp, u16 dp, const void *d, u32 s, bool badSum)
{
	u8 p[1500] = {0x45, 0, (28 + s)>>8, 28 + s, 0, 1, 0, 0, 64, 17}; memcpy(p + 12, src, 4); memcpy(p + 16, dst, 4);
	const u16 c = ipSum(p, 20, 0); p[10] = c>>8; p[11] = c;
	u8 *const u = p + 20; u[0] = sp>>8; u[1] = sp; u[2] = dp>>8; u[3] = dp; u[4] = (8 + s)>>8; u[5] = 8 + s; memcpy(u + 8, d, s);
	u32 ps = 17 + 8 + s; for(int i = 0; i < 8; i += 2) ps += p[12 + i]<<8 | p[13 + i];
	const u16 k = ipSum(u, 8 + s, ps) ^ badSum; u[6] = k>>8; u[7] = k;
	ethFrom(AP, dstMac, 0x800, p, 28 + s);
}
static void dhcp(const u8 *req, u8 type)
{
	u8 d[300] = {2, 1, 6}; memcpy(d + 4, req + 4, 4); memcpy(d + 16, OURS, 4); memcpy(d + 28, MAC, 6);
	const u8 o[] = {0x63, 0x82, 0x53, 0x63, 53, 1, type, 54, 4, 192, 168, 1, 1, 51, 4, 0, 0, 14, 16, 255}; memcpy(d + 236, o, sizeof(o));
	static const u8 all[4] = {255, 255, 255, 255}, bc[6] = {255, 255, 255, 255, 255, 255};
	udp(ROUTER, all, bc, 67, 68, d, sizeof(d), false);
}
static u32 disconnects, boots, discovers[2], gameFrames, gameBytes;
static bool arpAnswers; static u32 questions;
static void fromHost(const u8 *f)
{
	const u8 ep = f[0], *const d = f + 6; const u32 s = f[2] | f[3]<<8; u16 id; memcpy(&id, d, 2);
	// Like the real one: Returned when half of them are used, even without anything to say.
	if((f[1] & 1) && ++credits >= 4) frame(1, NULL, 0);
	if(ep == 0)
	{
		if(id == 2) { const u8 svc = d[2]; const u8 r[10] = {3, 0, svc, 1, 0, svc + 1, 0, 6}; u8 b[16]; memcpy(b, r, 10); frame(0, b, 10); }
		else if(id == 4) { event(0x1001, MAC, 6); const u32 dom = 0x80000188; event(0x1006, &dom, 4); }
		else FAIL("control %d", id);
		return;
	}
	if(ep == 1)
	{
		if(id != 0x2E && id != 0x47 && appVersion != 3) FAIL("version not set before %X", id);
		static u16 channel; static u8 filter;
		switch(id)
		{
			case 0x0E: { const u8 r[8] = {0, 3, 0x6C, 9, 0x85, 9, 0x9E, 9}; event(0x0E, r, 8); break; }
			case 0x11: memcpy(&channel, d + 6, 2); break;
			case 0x09: filter = d[2]; break;
			case 0x07:
			{
				if(filter != 1) FAIL("filter");
				if(channel == 2437)
				{
					u8 b[100] = {0x85, 9, 0, 40}; memcpy(b + 6, AP, 6); b[26] = 0x10;
					u32 p = 28; b[p++] = 0; b[p++] = 4; memcpy(b + p, "Home", 4); p += 4; memcpy(b + p, RSN, 22); p += 22; event(0x1004, b, p);
					b[3] = 60; b[6] = 1; b[30] = 'X'; event(0x1004, b, p); // Stronger but unknown.
				}
				const u32 z = 0; event(0x100A, &z, 4); break;
			}
			case 0x01:
			{
				if(s != 54 || memcmp(d + 10, "Home", 4) != 0 || memcmp(d + 44, AP, 6) != 0) FAIL("connect %u", s);
				u8 b[100] = {0x85, 9}; memcpy(b + 2, AP, 6); b[17] = 4 + 22; memcpy(b + 19 + 4, RSN, 22); event(0x1002, b, 45);
				for(int i = 0; i < 32; i++) apNonce[i] = i * 3; eapol(0x008A, 1, apNonce, NULL, 0); break;
			}
			case 0x16: if(s != 53) FAIL("key size %u", s); keysSet++; if(memcmp(d + 14, d[4] == 0 ? ptk + 32 : gtk, 16) != 0) FAIL("wrong key %d", d[4]); if(d[4] != 0 && d[2] != gtkIndex) FAIL("key index %d", d[2]); if(groupReplies != 0 && d[4] == 0) FAIL("pairwise key set again"); break;
			case 0x03: disconnects++; { const u8 r[9] = {3, 0, 0xD8, 9, 8, 7, 6, 5, 3}; event(0x1003, r, 9); } break;
			case 0x04: case 0x05: case 0x08: case 0x0D: case 0x12: case 0x2E: case 0x3D: case 0x41: case 0x47: break;
			default: FAIL("command %X", id);
		}
		return;
	}
	if(d[1] & 2) return; // Sync marker.
	const u16 type = d[22]<<8 | d[23]; const u8 *const p = d + 24;
	if(type == 0x888E)
	{
		const u16 info = p[5]<<8 | p[6];
		if(info == 0x010A)
		{
			u8 x[76]; const bool m = memcmp(AP, MAC, 6) < 0; memcpy(x, m ? AP : MAC, 6); memcpy(x + 6, m ? MAC : AP, 6);
			const bool n = memcmp(apNonce, p + 17, 32) < 0; memcpy(x + 12, n ? apNonce : p + 17, 32); memcpy(x + 44, n ? p + 17 : apNonce, 32);
			wpaPrf(PMK, 32, "Pairwise key expansion", x, 76, ptk, 48);
			u8 kd[48] = {0}; memcpy(kd, RSN, 22); const u8 kde[8] = {0xDD, 22, 0, 0x0F, 0xAC, 1, gtkIndex, 0}; memcpy(kd + 22, kde, 8); memcpy(kd + 30, gtk, 16); kd[46] = 0xDD;
			u8 w[56]; wrap(ptk + 16, kd, 48, w); eapol(0x13CA, 2, apNonce, w, 56);
		}
		else if(info == 0x0302)
		{
			u8 m[512], mic[20]; const u32 size = (p[2]<<8 | p[3]) + 4; memcpy(m, p, size); memset(m + 81, 0, 16);
			hmacSha1(ptk, 16, m, size, mic); if(memcmp(mic, p + 81, 16) != 0) FAIL("group reply signature");
			groupReplies++;
		}
		else if(info != 0x030A) FAIL("eapol %X", info);
	}
	else if(type == 0x800 && p[20 + 2] == 0 && p[20 + 3] == 67)
	{
		if(keysSet < 2) FAIL("DHCP before keys");
		const u8 t = p[28 + 242];
		// Discover, request and renewal must look like the ones of the 3DS system.
		const u8 *o = p + 28 + 240, *cid = NULL, *name = NULL, *params = NULL, *req = NULL;
		for(; *o != 255; o += 2 + o[1]) { if(*o == 61) cid = o; if(*o == 12) name = o; if(*o == 55) params = o; if(*o == 50) req = o; }
		if(t == 1 && (g_netWantedIp.ip[0] == 0 ? req != NULL : req == NULL || req[1] != 4 || memcmp(req + 2, (u8*)g_netWantedIp.ip, 4) != 0)) FAIL("wanted address");
		if(t == 1) discovers[g_netWantedIp.ip[0] != 0]++;
		if(cid == NULL || cid[1] != 7 || cid[2] != 1 || memcmp(cid + 3, MAC, 6) != 0) FAIL("client ID");
		if(name == NULL || name[1] != 12 || memcmp(name + 2, "Nintendo 3DS", 12) != 0) FAIL("host name");
		if(params == NULL || params[1] != 6 || memcmp(params + 2, "\x01\x03\x06\x0F\x1C\x21", 6) != 0) FAIL("parameters");
		if(memcmp(p + 28 + 12, OURS, 4) == 0) { if(t != 3 || memcmp(p + 12, OURS, 4) != 0) FAIL("renewal"); renewals++; }
		if(!dhcpSilent) dhcp(p + 28, t == 1 ? 2 : 5);
	}
	else if(type == 0x800 && p[9] == 17 && p[22] == 0x13 && p[23] == 0x57) { if(memcmp(p + 28, "DSRS", 4) != 0) FAIL("debug"); } // gameNetDebugTick()
	else if(type == 0x800 && p[9] == 6) { gameFrames++; gameBytes += (d[14]<<8 | d[15]) - 8; } // TCP of the game.
	else if(type == 0x806)
	{
		if(p[7] == 1 && memcmp(p + 24, ROUTER, 4) == 0)
		{
			questions++;
			u8 a[28] = {0, 1, 8, 0, 6, 4, 0, 2}; memcpy(a + 8, AP, 6); memcpy(a + 14, ROUTER, 4); memcpy(a + 18, MAC, 6); memcpy(a + 24, OURS, 4);
			if(arpAnswers) ethFrom(AP, MAC, 0x806, a, 28);
		}
	}
	else FAIL("type %X", type);
}
static bool stubRan, lzDone; static u32 lzPos, lzWant;
static void bmi(void)
{
	u32 c[3]; memcpy(c, bmiIn, 12);
	const u32 need = c[0] == 8 || c[0] == 1 ? 4 : c[0] == 6 ? 8 : c[0] == 7 ? 12 : c[0] == 3 ? (bmiSize < 12 ? 12 : 12 + c[2]) : c[0] == 4 ? 12 : c[0] == 13 ? 8 : c[0] == 14 ? (bmiSize < 8 ? 8 : 8 + c[1]) : 0;
	if(need == 0) FAIL("bmi cmd %u", c[0]);
	if(bmiSize < need) return;
	bmiSize = 0;
	if(c[0] == 8) { const u32 r[4] = {0xFFFFFFFF, 12, 0x2300006F, 3}; bmiReply(r, 16); }
	else if(c[0] == 6) bmiReply(&scratch, 4);
	else if(c[0] == 3) { if(c[1] >= 0x524C00 && c[1] + c[2] <= 0x540000) { memcpy(&chipRam[c[1] - 0x520000], &bmiIn[12], c[2]); return; } if(c[2] != 4) FAIL("write size"); memcpy(&hostInterest[(c[1] - 0x520000) / 4], &bmiIn[12], 4); }
	else if(c[0] == 4) { if(c[1] != 0x927000 || memcmp(&chipRam[0x7000], "STUB", 4) != 0 || memcmp(&chipRam[0x4C00], "ARGS", 4) != 0) FAIL("stub"); stubRan = true; const u32 r = 0; bmiReply(&r, 4); }
	else if(c[0] == 13) { if(!stubRan) FAIL("lz before stub"); if(c[1] != 0) { if(c[1] != 0x524C00) FAIL("lz addr"); lzPos = 0; } else lzDone = true; }
	else if(c[0] == 14) { for(u32 i = 0; i < c[1]; i++) if(bmiIn[8 + i] != (u8)((lzPos + i) * 7)) FAIL("lz data"); lzPos += c[1]; }
	else if(c[0] == 1)
	{
		if(hostInterest[0] != 2 || hostInterest[0x6C / 4] != 128) FAIL("host interest");
		if(stubRan)
		{
			if(!lzDone || lzPos != lzWant || hostInterest[0x18 / 4] != 0x53FE18 || memcmp(&chipRam[0x1FE18], "DATA", 4) != 0) FAIL("firmware incomplete");
			uploads++; ramFw = true;
		}
		else if(!ramFw) { ramBootFails++; return; } // Hangs. HI_BOARD_DATA_INITED stays 0.
		boots++; stubRan = lzDone = false; running = true; hostInterest[0] = appHost; hostInterest[0x58 / 4] = 1; hostInterest[0x54 / 4] = 0x52F000; appVersion = 0;
		qHead = qTail = 0; keysSet = 0; const u16 r[3] = {1, 8, 2048}; credits = 0; frame(0, r, 6);
	}
}
static u8 rd(u32 a)
{
	const u8 *const q = queue[qHead % 512].data;
	if(a >= 0x474 && a < 0x478) return winData[a - 0x474];
	if(a == 0x402) return 0;
	if(a == 0x405) return running ? qHead != qTail : bmiOutPos < bmiOutSize;
	if(a == 0x450) return 1;
	if(a >= 0x408 && a < 0x40C) return q[a - 0x408];
	if(a == 0xFF && !running) return bmiOut[bmiOutPos++];
	FAIL("read %X", a);
}
static void wr(u32 a, u8 v)
{
	if(a >= 0x474 && a < 0x478) winData[a - 0x474] = v;
	else if(a >= 0x478 && a < 0x47C) { winWrite[a - 0x478] = v; if(a == 0x478) { u32 x, y; memcpy(&x, winWrite, 4); memcpy(&y, winData, 4); diagWrite(x, y); } }
	else if(a >= 0x47C && a < 0x480) { winRead[a - 0x47C] = v; if(a == 0x47C) { u32 x; memcpy(&x, winRead, 4); x = diagRead(x); memcpy(winData, &x, 4); } }
	else if(a == 0xFF && !running) { bmiIn[bmiSize++] = v; if(bmiSize >= 4) bmi(); }
	else if(a >= 0x800 && a < 0x1000 && running) { static u32 first = 0; if(first == 0) first = a; tx[a] = v; if(a == 0xFFF) { if(first % 128) FAIL("tx start %X", first); const u32 f = first; first = 0; fromHost(&tx[f]); } }
	else FAIL("write %X", a);
}
bool TMIO_present(void) { return true; }
#ifdef __ARM11__
// The chip was reset before this.
void TMIO_init(void)
{
	if(*(vu8*)(g_ioBase + 0x40180) != 1 || *(vu16*)(g_ioBase + 0x47014) != 0 || *(vu16*)(g_ioBase + 0x47028) != 1) FAIL("power");
	selected = running = stubRan = lzDone = false; bmiSize = bmiOutPos = bmiOutSize = 0; memset(hostInterest, 0, sizeof(hostInterest)); memset(func0, 0, sizeof(func0));
}
#else
void TMIO_init(void) {}
#endif
void TMIO_deinit(void) {}
void TMIO_initPort(TmioPort *const p, const u8 n) { memset(p, 0, sizeof(*p)); p->portNum = n; }
void TMIO_powerupSequence(TmioPort *const p) { (void)p; coYield(); }
#ifndef __ARM11__
// In DS mode the 3DS side leaves the antenna with the radio of the DS. The chip doesn't answer then. Switching it back
// doesn't touch the firmware in the RAM (test 18).
static bool dsRadio(void) { return (*(vu16*)0x4004C04 & 0x100) != 0; }
#else
static bool dsRadio(void) { return false; }
#endif
u32 TMIO_sendCommand(TmioPort *const port, const u16 cmd, const u32 arg)
{
	coPoll(); if(dsRadio()) return STATUS_ERR_CMD_TIMEOUT;
	const u32 a = arg>>9 & 0x1FFFF, func = arg>>28 & 7;
	switch(cmd & 63)
	{
		case 0: return 0;
		case 5: port->resp[0] = 0x80000000u | 1u<<20; return 0;
		case 3: port->resp[0] = 1u<<16; return 0;
		case 7: selected = true; return 0;
		case 52:
			if(!selected) return STATUS_ERR_CMD_TIMEOUT;
			if(arg>>31)
			{
				if(func == 0 && a == 2) { if((arg & 2) == 0) func1Off = true; else if(func1Off) { func1Off = false; ramFw = false; } }
				if(func == 0) func0[a] = arg; else wr(a, arg);
				port->resp[0] = 0x1000;
			}
			else port->resp[0] = 0x1000 | (func == 0 ? (a == 3 ? func0[2] : func0[a]) : rd(a));
			return 0;
		case 53:
			if(func0[7] != 0x82 || func0[0x110] != 128) FAIL("bus not set up");
			memcpy(port->buf, &queue[qHead % 512].data[a - (0x1000 - queue[qHead % 512].size)], 128);
			if(a == 0x1000 - 128) qHead++;
			port->resp[0] = 0x1000; return 0;
	}
	FAIL("cmd %d", cmd & 63);
}
#ifndef __ARM11__
// Only for turning function 1 off and on. Fast enough to keep the firmware in the RAM.
u32 TMIO_sendCommandTwice(TmioPort *const port, const u16 cmd, const u32 arg1, const u32 arg2)
{
	coPoll();
	if((cmd & 63) != 52 || arg1 != (1u<<31 | 2u<<9) || arg2 != (arg1 | 2)) FAIL("twice %X %X", arg1, arg2);
	if(!selected || dsRadio()) return STATUS_ERR_CMD_TIMEOUT;
	func0[2] = arg2; func1Off = false; port->resp[0] = 0x1000;
	return 0;
}
#endif
// The router changes the group key. Group message 1.
static void newGroupKey(u8 counter, u8 index, char fill)
{
	gtkIndex = index; memset(gtk, fill, 16);
	u8 kd[24] = {0xDD, 22, 0, 0x0F, 0xAC, 1, index, 0}, w[32]; memcpy(kd + 8, gtk, 16);
	static const u8 nonce[32]; wrap(ptk + 16, kd, 24, w); eapol(0x1382, counter, nonce, w, 32);
}
static void input(u32 keys, u32 touch, u32 cpad, bool bad)
{
	u32 d[5] = {keys, touch, cpad, 0, 0}; udp(ROUTER, OURS, MAC, 5000, 4950, d, 20, bad);
}
#define CHECK(x) do { if(!(x)) FAIL("check failed: %s (line %d)", #x, __LINE__); } while(0)
static void step(u32 n) { for(u32 i = 0; i < n; i++) { coYield(); const u32 r = wifiUpdate(17); CHECK(r == 0); } }
static void connectOk(void)
{
	const u32 s = g_shared.frames, p = g_polls; const u32 r = wifiStart(); const WifiStatus *const st = wifiGetStatus();
	printf("start: res %X step %u boot %u frames %u, polls %u, chip %X\n", r, st->step, st->bootStep, g_shared.frames - s, g_polls - p, g_shared.chipId);
	CHECK(r == 0); CHECK(memcmp(wifiGetIp(), OURS, 4) == 0);
}
static void setFirmware(void)
{
	static u32 fw[9 + 400]; const u32 parts[9] = {0x57463641, 0x524C00, 1203, 0x53FE18, 8, 0x527000, 10, 0x524C00, 4}; memcpy(fw, parts, 36);
	u8 *const fd = (u8*)&fw[9]; for(u32 i = 0; i < 1203; i++) fd[i] = i * 7; memcpy(&fd[1203], "DATA0000STUB000000ARGS", 22);
	g_shared.firmware = (const u8*)fw; g_shared.firmwareSize = 36 + 1203 + 22; lzWant = 1203;
}
int main(int argc, char **argv)
{
	aesInit();
	const char *const mode = argc > 1 ? argv[1] : "";
#ifdef __ARM11__
	g_ioBase = 0x10100000;
	if(mmap((void*)(uintptr_t)g_ioBase, 0x50000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) FAIL("mmap");
	*(vu16*)(g_ioBase + 0x47014) = 1;
	CHECK(wifiStart() == AR6K_ERR_FW_FILE);
#else
	// The register that selects the chip.
	if(mmap((void*)0x4004000, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) FAIL("mmap");
	*(vu16*)0x4004C04 = 0x101;
#endif
	memcpy(g_shared.networks[1].ssid, "Home", 4); g_shared.networks[1].ssidSize = 4; memcpy(g_shared.networks[1].pmk, PMK, 32);
#ifndef __ARM11__
	// Only the firmware in the chip gets started, also for later starts. The same in DSi mode and in DS mode (_ds), where
	// the antenna is still switched to the radio of the DS. If it is damaged, nothing gets uploaded and the start fails.
	if(strncmp(mode, "reuse", 5) == 0 || strncmp(mode, "damaged", 7) == 0)
	{
		const bool damaged = mode[0] == 'd', ds = strstr(mode, "_ds") != NULL;
		*(vu16*)0x4004C04 = (ds ? 0x101 : 0x001);
		ramFw = !damaged;
		if(damaged)
		{
			const u32 r = wifiStart();
			printf("damaged: res %u step %u boot %u\n", r, wifiGetStatus()->step, wifiGetStatus()->bootStep);
			CHECK(r == AR6K_ERR_NO_FW && wifiGetStatus()->step == WIFI_STEP_FIRMWARE && uploads == 0 && ramBootFails == 1);
			CHECK(*(vu16*)0x4004C04 == 1);
			printf("OK\n"); return 0;
		}
		connectOk();
		CHECK(*(vu16*)0x4004C04 == 1); // The chip belongs to us now.
		CHECK(uploads == 0 && ramBootFails == 0 && boots == 1);
		input(0xFFE, 0x2000000, 0x800800, false); step(1); CHECK(inputRedirectionGetPressed() == 1);
		wifiStop(); connectOk(); CHECK(uploads == 0 && ramBootFails == 0 && boots == 2); // Later starts restart it, too.
		printf("OK\n"); return 0;
	}
#endif
#ifndef __ARM11__
	// Frames of the game's own network code (Nintendo WFC) next to remote input.
	if(strcmp(mode, "game") == 0)
	{
		connectOk(); step(1);
		const u8 other[4] = {192, 168, 1, 99}, tcp[20] = {0x45, 0, 0, 20, 0, 0, 0, 0, 64, 6};
		udp(ROUTER, OURS, MAC, 5000, 5001, "x", 1, false); step(1); CHECK(gameNetPeek() == NULL); // Off by default.
		gameNetEnable(true);
		input(0xFFE, 0x2000000, 0x800800, false); step(1); CHECK(inputRedirectionGetPressed() == 1 && gameNetPeek() == NULL);
		udp(ROUTER, other, MAC, 53, 5001, "dns", 3, false); step(1);
		const GameFrame *f = gameNetPeek();
		CHECK(f != NULL && f->type == 0x800 && f->size == 31 && memcmp(f->src, AP, 6) == 0 && memcmp(f->dst, MAC, 6) == 0);
		CHECK(memcmp(f->data + 16, other, 4) == 0 && memcmp(f->data + 28, "dns", 3) == 0);
		gameNetPop(); CHECK(gameNetPeek() == NULL);
		for(int i = 0; i < 6; i++) udp(ROUTER, other, MAC, 80, 5001, "y", 1, false);
		step(1); CHECK(gameNetGetStats()->rxDropped == 2);
		for(int i = 0; i < 4; i++) { CHECK(gameNetPeek() != NULL); gameNetPop(); }
		CHECK(gameNetPeek() == NULL && gameNetGetStats()->received == 5);
		// Sending, also as big as ethernet allows. Byte by byte, so it takes some frames.
		static u8 big[1500]; memcpy(big, tcp, 20); big[2] = 1500>>8; big[3] = 1500 & 0xFF;
		CHECK(gameNetQueue(AP, 0x800, big, 1500)); CHECK(gameNetQueue(AP, 0x800, tcp, 20));
		CHECK(!gameNetQueue(AP, 0x800, big, 1501));
		step(3); CHECK(gameFrames == 2 && gameBytes == 1520 && gameNetGetStats()->sent == 2);
		input(0xFFD, 0x2000000, 0x800800, false); step(1); CHECK(inputRedirectionGetPressed() == 2);
		for(int i = 0; i < 5; i++) gameNetQueue(AP, 0x800, tcp, 20);
		CHECK(gameNetGetStats()->txDropped == 2); step(4); CHECK(gameFrames == 6);
		gameNetEnable(false); udp(ROUTER, other, MAC, 80, 5001, "z", 1, false); step(1); CHECK(gameNetPeek() == NULL);
		printf("OK\n"); return 0;
	}
#endif
#ifdef __ARM11__
	setFirmware();
#endif
	selected = false; connectOk();          // Chip not selected yet.
#ifndef __ARM11__
	CHECK(uploads == 0 && ramBootFails == 0); // The firmware in the RAM survived turning function 1 off and on.
#endif
	input(0xFFF & ~0x805u, 0x2000000, 0x800800, false); step(1);
	CHECK(inputRedirectionGetPressed() == 0x805); CHECK(inputRedirectionGetTouch() == 0);
	input(0xFFF, 1u<<24 | 0x123<<12 | 0x456, 0x800800, false); step(3); // Presses last at least 2 frames.
	CHECK(inputRedirectionGetPressed() == 0); CHECK(inputRedirectionGetTouch() == (1u<<24 | 0x123<<12 | 0x456));
	input(0xFFE, 0x2000000, 0x800FFF, false); step(1); CHECK(inputRedirectionGetPressed() == 0x011);
	input(0xFFF, 0x2000000, 0x800800, true); step(1); CHECK(inputRedirectionGetPressed() == 0x011); // Bad checksum.
	step(40); CHECK(inputRedirectionGetPressed() == 0);                                       // Timeout.
	CHECK(inputRedirectionGetPackets() == 3);
	for(int i = 0; i < 20; i++) { input(0xFFF & ~(1u<<(i % 12)), 0x2000000, 0x800800, false); } step(9); CHECK(inputRedirectionGetPressed() == 1u<<(19 % 12));
	connectOk();                            // Chip already running like after the 3DS side used it.
	const u8 dis[9] = {3, 0, 0xD8, 9, 8, 7, 6, 5, 2}; input(0xFFE, 0x2000000, 0x800800, false); step(1); event(0x1003, dis, 9);
	coYield(); CHECK(wifiUpdate(17) == WIFI_ERR_DISCONNECTED); CHECK(inputRedirectionGetPressed() == 0); CHECK(wifiGetIp() == NULL);
	u32 oldBoots = boots, oldFrames = g_shared.frames; connectOk();
#ifndef __ARM11__
	CHECK(boots == oldBoots && g_shared.frames - oldFrames < 150); // Without starting the chip again. The simulated one is slow.
#endif
	// The network is gone for a while.
	event(0x1003, dis, 9); coYield(); CHECK(wifiUpdate(17) == WIFI_ERR_DISCONNECTED);
	g_shared.networks[1].ssid[0] = 'h'; CHECK(wifiStart() == WIFI_ERR_NOT_FOUND); g_shared.networks[1].ssid[0] = 'H';
	oldBoots = boots; connectOk(); CHECK(boots == oldBoots + 1);
	// Group key changes. The router repeats the message if our reply gets lost.
	int keys = keysSet; newGroupKey(3, 2, 'A'); step(2); CHECK(groupReplies == 1 && keysSet == keys + 1);
	newGroupKey(4, 2, 'A'); step(2); CHECK(groupReplies == 2 && keysSet == keys + 1); // Must not set the same key again.
	newGroupKey(4, 1, 'X'); step(2); CHECK(groupReplies == 2 && keysSet == keys + 1); // Old counter, could be an attack.
	newGroupKey(5, 1, 'B'); step(2); CHECK(groupReplies == 3 && keysSet == keys + 2);
	input(0xFFE, 0x2000000, 0x800800, false); step(1); CHECK(inputRedirectionGetPressed() == 1); step(60);
	// The address is valid for 1 hour and gets renewed after half of it. 60 frames are about 1 second.
	#define MINUTES(n) do { for(int m = 0; m < (n) * 60; m++) { step(59); CHECK(wifiGetIp() != NULL); } } while(0)
	renewals = 0; MINUTES(28); CHECK(renewals == 0); MINUTES(4); CHECK(renewals == 1);
	MINUTES(60); CHECK(renewals >= 2 && renewals <= 4);
	dhcpSilent = true; renewals = 0; MINUTES(35); CHECK(renewals >= 2); // No answer, tries again and keeps the address.
	dhcpSilent = false; MINUTES(60); CHECK(memcmp(wifiGetIp(), OURS, 4) == 0);
	input(0xFFD, 0x2000000, 0x800800, false); step(1); CHECK(inputRedirectionGetPressed() == 2);
	printf("key changes and renewals OK\n");
	// The router never answered until now, so that didn't count as a lost connection.
	CHECK(questions > 100); arpAnswers = true; step(60 * 12); questions = 0; MINUTES(1); CHECK(questions >= 10 && questions <= 13);
	questions = 0; for(int i = 0; i < 600; i++) { input(0xFFE, 0x2000000, 0x800800, false); step(1); } CHECK(questions == 0); // Not needed while playing.
	arpAnswers = false; step(60 * 7); CHECK(questions >= 2); arpAnswers = true; step(60 * 5); // Some lost packets.
	arpAnswers = false; u32 lost = 0, lostRes = 0; while(lostRes == 0 && lost < 2000) { coYield(); lostRes = wifiUpdate(17); lost++; }
	printf("lost: res %u after %u frames\n", lostRes, lost); CHECK(lostRes == WIFI_ERR_LOST && lost > 60 * 4 && lost < 60 * 12); CHECK(wifiGetIp() == NULL);
	arpAnswers = true; groupReplies = 0; memcpy(gtk, "GROUPKEYGROUPKEY", 16); gtkIndex = 1; oldBoots = boots; connectOk(); step(60 * 20);
#ifndef __ARM11__
	CHECK(boots == oldBoots);
#endif
	groupReplies = 0; memcpy(gtk, "GROUPKEYGROUPKEY", 16); gtkIndex = 1; wifiStop(); CHECK(wifiGetIp() == NULL);
	// Start again (ARM11: with firmware upload).
	// The server may still give us another address than the wanted one.
	g_netWantedIp.ip[0] = 192; g_netWantedIp.ip[1] = 168; g_netWantedIp.ip[2] = 1; g_netWantedIp.ip[3] = 206;
#ifdef __ARM11__
	setFirmware();
#endif
	connectOk(); wifiStop(); CHECK(discovers[0] > 0 && discovers[1] > 0);
	g_shared.networks[1].pmk[0] ^= 1; u32 r = wifiStart(); printf("wrong key: res %X step %u\n", r, wifiGetStatus()->step); CHECK(r != 0);
	g_shared.networks[1].ssid[0] = 'h'; r = wifiStart(); printf("unknown network: res %X step %u\n", r, wifiGetStatus()->step); CHECK(r == WIFI_ERR_NOT_FOUND);
#ifdef __ARM11__
	CHECK(*(vu16*)(g_ioBase + 0x47014) == 1 && *(vu8*)(g_ioBase + 0x40180) == 0 && *(vu16*)(g_ioBase + 0x47028) == 0); // Like before.
#else
	CHECK(*(vu16*)0x4004C04 == 1);
#endif
	printf("OK\n"); return 0;
}
