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
#include "wifi/wpa.h"
#include "wifi/wpa_crypto.h"


#define IE_RSN             (48u)
#define IE_VENDOR          (221u)

#define EAPOL_TYPE_KEY     (3u)
#define DESCRIPTOR_RSN     (2u)

#define KEY_INFO_VERSION   (7u)
#define KEY_VERSION_AES    (2u)     // HMAC-SHA1 signature and AES key wrap.
#define KEY_INFO_PAIRWISE  (1u<<3)
#define KEY_INFO_INSTALL   (1u<<6)
#define KEY_INFO_ACK       (1u<<7)  // Set if it comes from the AP.
#define KEY_INFO_MIC       (1u<<8)
#define KEY_INFO_SECURE    (1u<<9)
#define KEY_INFO_ERROR     (1u<<10)
#define KEY_INFO_REQUEST   (1u<<11)
#define KEY_INFO_ENCRYPTED (1u<<12)

#define RSN_CAP_PMF_REQUIRED  (1u<<6)

// All big endian.
typedef struct
{
	u8 version;
	u8 type;
	u8 size[2];       // Everything after this.
	u8 descriptor;
	u8 keyInfo[2];
	u8 keySize[2];
	u8 replayCounter[8];
	u8 nonce[32];
	u8 iv[16];
	u8 rsc[8];
	u8 keyId[8];
	u8 mic[16];
	u8 dataSize[2];
	u8 data[];
} KeyPacket;
static_assert(sizeof(KeyPacket) == 99, "Error: KeyPacket has the wrong size!");


static const u8 g_rsnOui[3] = {0x00, 0x0F, 0xAC};



static u32 getBe16(const u8 *const data)
{
	return (u32)data[0]<<8 | data[1];
}

static void putBe16(u8 *const data, const u32 val)
{
	data[0] = val>>8;
	data[1] = val;
}

static u8 parseCipher(const u8 *const suite)
{
	if(memcmp(suite, g_rsnOui, 3) != 0) return WPA_CIPHER_NONE;
	if(suite[3] == 2) return WPA_CIPHER_TKIP;
	if(suite[3] == 4) return WPA_CIPHER_AES;
	return WPA_CIPHER_NONE;
}

// Searches a suite list. Advances pos behind the list.
static bool findSuite(const u8 *const data, const u32 size, u32 *const pos, const u8 type)
{
	if(*pos + 2 > size) return false;
	const u32 num = data[*pos] | (u32)data[*pos + 1]<<8;
	*pos += 2;
	if(num > (size - *pos) / 4) return false;

	bool found = false;
	for(u32 i = 0; i < num; i++)
	{
		const u8 *const suite = &data[*pos + i * 4];
		if(memcmp(suite, g_rsnOui, 3) == 0 && suite[3] == type) found = true;
	}
	*pos += num * 4;

	return found;
}

RsnInfo wpaParseRsn(const u8 *const ie)
{
	RsnInfo info = {false, WPA_CIPHER_NONE};
	const u32 size = ie[1];
	const u8 *const data = ie + 2;
	if(ie[0] != IE_RSN || size + 2 > WPA_MAX_IE_SIZE || size < 6 || data[0] != 1 || data[1] != 0) return info;

	info.groupCipher = parseCipher(data + 2);
	if(info.groupCipher == WPA_CIPHER_NONE) return info;

	u32 pos = 6;
	if(!findSuite(data, size, &pos, 4)) return info; // Pairwise cipher AES.
	if(!findSuite(data, size, &pos, 2)) return info; // PSK authentication.

	const u32 caps = (pos + 2 <= size ? data[pos] | (u32)data[pos + 1]<<8 : 0);
	info.usable = (caps & RSN_CAP_PMF_REQUIRED) == 0;

	return info;
}

void wpaMakeRsn(const u8 groupCipher, u8 ie[22])
{
	static const u8 templ[22] = {IE_RSN, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
	                             1, 0, 0x00, 0x0F, 0xAC, 2, 0, 0};
	memcpy(ie, templ, sizeof(templ));
	if(groupCipher == WPA_CIPHER_TKIP) ie[7] = 2;
}

void wpaInit(Wpa *const wpa, const u8 pmk[32], const u8 ownMac[6], const u8 apMac[6],
             const u8 ownNonce[32], const u8 *const ownIe, const u8 *const apIe)
{
	memset(wpa, 0, sizeof(Wpa));
	memcpy(wpa->pmk, pmk, 32);
	memcpy(wpa->ownMac, ownMac, 6);
	memcpy(wpa->apMac, apMac, 6);
	memcpy(wpa->ownNonce, ownNonce, 32);
	if(ownIe[1] + 2u <= WPA_MAX_IE_SIZE) memcpy(wpa->ownIe, ownIe, ownIe[1] + 2u);
	if(apIe[1] + 2u <= WPA_MAX_IE_SIZE) memcpy(wpa->apIe, apIe, apIe[1] + 2u);
}

static void makePtk(Wpa *const wpa)
{
	// Smaller MAC, bigger MAC, smaller nonce, bigger nonce.
	u8 data[76];
	const bool ownMacFirst = memcmp(wpa->ownMac, wpa->apMac, 6) < 0;
	memcpy(&data[0], (ownMacFirst ? wpa->ownMac : wpa->apMac), 6);
	memcpy(&data[6], (ownMacFirst ? wpa->apMac : wpa->ownMac), 6);
	const bool ownNonceFirst = memcmp(wpa->ownNonce, wpa->apNonce, 32) < 0;
	memcpy(&data[12], (ownNonceFirst ? wpa->ownNonce : wpa->apNonce), 32);
	memcpy(&data[44], (ownNonceFirst ? wpa->apNonce : wpa->ownNonce), 32);

	u8 ptk[48];
	wpaPrf(wpa->pmk, 32, "Pairwise key expansion", data, sizeof(data), ptk, sizeof(ptk));
	memcpy(wpa->kck, &ptk[0], 16);
	memcpy(wpa->kek, &ptk[16], 16);
	memcpy(wpa->pairwiseKey, &ptk[32], 16);
	wpa->havePtk = true;
}

static bool micValid(const Wpa *const wpa, const KeyPacket *const packet, const u32 size)
{
	// The signature is calculated with the signature field set to 0.
	u8 copy[512];
	if(size > sizeof(copy)) return false;
	memcpy(copy, packet, size);
	memset(((KeyPacket*)copy)->mic, 0, 16);

	u8 mic[SHA1_SIZE];
	hmacSha1(wpa->kck, 16, copy, size, mic);

	u8 diff = 0;
	for(u32 i = 0; i < 16; i++) diff |= mic[i] ^ packet->mic[i];

	return diff == 0;
}

static u32 makeReply(const Wpa *const wpa, const KeyPacket *const packet, const u32 keyInfo,
                     const u8 *const nonce, const u8 *const ie, u8 *const reply)
{
	const u32 ieSize = (ie != NULL ? ie[1] + 2u : 0);
	KeyPacket *const out = (KeyPacket*)reply;
	memset(out, 0, sizeof(KeyPacket));
	out->version    = 1;
	out->type       = EAPOL_TYPE_KEY;
	out->descriptor = DESCRIPTOR_RSN;
	putBe16(out->size, sizeof(KeyPacket) - 4 + ieSize);
	putBe16(out->keyInfo, KEY_VERSION_AES | KEY_INFO_MIC | keyInfo);
	memcpy(out->replayCounter, packet->replayCounter, 8);
	if(nonce != NULL) memcpy(out->nonce, nonce, 32);
	putBe16(out->dataSize, ieSize);
	if(ie != NULL) memcpy(out->data, ie, ieSize);

	u8 mic[SHA1_SIZE];
	hmacSha1(wpa->kck, 16, out, sizeof(KeyPacket) + ieSize, mic);
	memcpy(out->mic, mic, 16);

	return sizeof(KeyPacket) + ieSize;
}

// Decrypts the key data and takes the group key out of it. Optionally checks the RSN element of the AP.
static WpaResult readKeyData(Wpa *const wpa, const KeyPacket *const packet, const bool checkIe)
{
	u8 data[384];
	u32 size = getBe16(packet->dataSize);
	if(size < 24 || size - 8 > sizeof(data) || !aesUnwrap(wpa->kek, packet->data, size, data)) return WPA_BAD_KEY;
	size -= 8;

	bool ieOk = !checkIe;
	const u8 *key = NULL;
	u32 keySize = 0;
	u32 pos = 0;
	while(pos + 2 <= size)
	{
		const u8 *const ie = &data[pos];
		const u32 ieSize = ie[1];
		if(ieSize == 0 || ieSize > size - pos - 2) break; // Padding.

		if(ie[0] == IE_RSN && checkIe)
		{
			// Must be the same as in the beacon. Prevents attacks on the security settings.
			ieOk = ieSize + 2 <= WPA_MAX_IE_SIZE && memcmp(ie, wpa->apIe, ieSize + 2) == 0;
			if(!ieOk) return WPA_BAD_IE;
		}
		else if(ie[0] == IE_VENDOR && ieSize > 6 && memcmp(ie + 2, g_rsnOui, 3) == 0 && ie[5] == 1)
		{
			// Type (4), key index, reserved, key.
			key = ie + 8;
			keySize = ieSize - 6;
			wpa->groupKeyIndex = ie[6] & 3u;
		}

		pos += 2 + ieSize;
	}

	if(!ieOk) return WPA_BAD_IE;
	const u8 groupCipher = wpaParseRsn(wpa->apIe).groupCipher;
	if(key == NULL || keySize != (groupCipher == WPA_CIPHER_TKIP ? 32 : 16)) return WPA_BAD_KEY;

	// Setting the same key again would reset the packet numbers and allow replay attacks.
	wpa->newGroupKey = wpa->groupKeySize != keySize || memcmp(wpa->groupKey, key, keySize) != 0;
	memcpy(wpa->groupKey, key, keySize);
	memcpy(wpa->groupKeyRsc, packet->rsc, 8);
	wpa->groupKeySize = keySize;

	return WPA_NEW_KEYS;
}

WpaResult wpaHandle(Wpa *const wpa, const u8 *const packetData, const u32 size,
                    u8 reply[WPA_MAX_REPLY_SIZE], u32 *const replySize)
{
	wpa->newPairwiseKey = false;
	wpa->newGroupKey    = false;
	*replySize          = 0;

	const KeyPacket *const packet = (const KeyPacket*)packetData;
	if(size < sizeof(KeyPacket) || packet->type != EAPOL_TYPE_KEY || packet->descriptor != DESCRIPTOR_RSN)
		return WPA_IGNORED;

	const u32 packetSize = getBe16(packet->size) + 4;
	if(packetSize > size || packetSize < sizeof(KeyPacket) ||
	   getBe16(packet->dataSize) > packetSize - sizeof(KeyPacket)) return WPA_IGNORED;

	const u32 keyInfo = getBe16(packet->keyInfo);
	if((keyInfo & KEY_INFO_VERSION) != KEY_VERSION_AES || (keyInfo & KEY_INFO_ACK) == 0 ||
	   (keyInfo & (KEY_INFO_ERROR | KEY_INFO_REQUEST)) != 0) return WPA_IGNORED;

	// Message 1: Nonce of the AP. Not signed.
	if((keyInfo & KEY_INFO_MIC) == 0)
	{
		if((keyInfo & KEY_INFO_PAIRWISE) == 0 || wpa->connected) return WPA_IGNORED;

		memcpy(wpa->apNonce, packet->nonce, 32);
		makePtk(wpa);
		*replySize = makeReply(wpa, packet, KEY_INFO_PAIRWISE, wpa->ownNonce, wpa->ownIe, reply);
		return WPA_SEND_REPLY;
	}

	if(!wpa->havePtk || !micValid(wpa, packet, packetSize)) return WPA_IGNORED;
	if(wpa->haveReplay && memcmp(packet->replayCounter, wpa->replayCounter, 8) <= 0) return WPA_IGNORED;
	if((keyInfo & (KEY_INFO_SECURE | KEY_INFO_ENCRYPTED)) != (KEY_INFO_SECURE | KEY_INFO_ENCRYPTED)) return WPA_IGNORED;

	if(keyInfo & KEY_INFO_PAIRWISE)
	{
		// Message 3: Confirms the nonce and has the group key.
		if((keyInfo & KEY_INFO_INSTALL) == 0 || memcmp(packet->nonce, wpa->apNonce, 32) != 0) return WPA_IGNORED;

		const WpaResult res = readKeyData(wpa, packet, true);
		if(res != WPA_NEW_KEYS) return res;

		// The AP repeats this message if it didn't get our reply. Don't set the same key again.
		wpa->newPairwiseKey = !wpa->connected;
		wpa->connected      = true;
		*replySize = makeReply(wpa, packet, KEY_INFO_PAIRWISE | KEY_INFO_SECURE, NULL, NULL, reply);
	}
	else
	{
		// The AP changes the group key from time to time.
		if(!wpa->connected) return WPA_IGNORED;

		const WpaResult res = readKeyData(wpa, packet, false);
		if(res != WPA_NEW_KEYS) return res;
		*replySize = makeReply(wpa, packet, KEY_INFO_SECURE, NULL, NULL, reply);
	}

	memcpy(wpa->replayCounter, packet->replayCounter, 8);
	wpa->haveReplay = true;

	return WPA_NEW_KEYS;
}
