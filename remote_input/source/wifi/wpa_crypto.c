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
#include "wifi/wpa_crypto.h"
#include "platform.h"


typedef struct
{
	u32 state[5];
	u32 size; // Total bytes hashed.
	u8 block[64];
} Sha1;



static u32 rol(const u32 val, const u32 n)
{
	return val<<n | val>>(32 - n);
}

static void sha1Block(u32 state[5], const u8 block[64])
{
	u32 w[80];
	for(u32 i = 0; i < 16; i++)
		w[i] = (u32)block[i * 4]<<24 | (u32)block[i * 4 + 1]<<16 | (u32)block[i * 4 + 2]<<8 | block[i * 4 + 3];
	for(u32 i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

	u32 a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
	for(u32 i = 0; i < 80; i++)
	{
		if(i % 20 == 0) coPoll();

		u32 f;
		if(i < 20)      f = ((b & c) | (~b & d)) + 0x5A827999u;
		else if(i < 40) f = (b ^ c ^ d) + 0x6ED9EBA1u;
		else if(i < 60) f = ((b & c) | (b & d) | (c & d)) + 0x8F1BBCDCu;
		else            f = (b ^ c ^ d) + 0xCA62C1D6u;

		const u32 tmp = rol(a, 5) + f + e + w[i];
		e = d;
		d = c;
		c = rol(b, 30);
		b = a;
		a = tmp;
	}

	state[0] += a;
	state[1] += b;
	state[2] += c;
	state[3] += d;
	state[4] += e;
}

static void sha1Init(Sha1 *const ctx)
{
	*ctx = (Sha1){{0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u}, 0, {0}};
}

static void sha1Update(Sha1 *const ctx, const void *const data, u32 size)
{
	const u8 *data8 = (const u8*)data;
	while(size > 0)
	{
		const u32 pos = ctx->size % 64;
		const u32 copy = (size > 64 - pos ? 64 - pos : size);
		memcpy(&ctx->block[pos], data8, copy);
		ctx->size += copy;
		data8 += copy;
		size -= copy;

		if(ctx->size % 64 == 0) sha1Block(ctx->state, ctx->block);
	}
}

static void sha1Final(Sha1 *const ctx, u8 out[SHA1_SIZE])
{
	// The size is limited to 512 MiB. More than enough for us.
	const u32 bits = ctx->size * 8;
	const u8 end = 0x80;
	const u8 zero = 0;
	sha1Update(ctx, &end, 1);
	while(ctx->size % 64 != 56) sha1Update(ctx, &zero, 1);

	const u8 sizeBe[8] = {0, 0, 0, 0, bits>>24, bits>>16, bits>>8, bits};
	sha1Update(ctx, sizeBe, 8);

	for(u32 i = 0; i < SHA1_SIZE; i++) out[i] = ctx->state[i / 4]>>(24 - i % 4 * 8);
}

// The contexts are reusable to avoid hashing the key every time.
static void hmacInit(Sha1 *const inner, Sha1 *const outer, const void *const key, const u32 keySize)
{
	u8 pad[64] = {0};
	if(keySize > sizeof(pad))
	{
		sha1Init(inner);
		sha1Update(inner, key, keySize);
		sha1Final(inner, pad);
	}
	else memcpy(pad, key, keySize);

	for(u32 i = 0; i < sizeof(pad); i++) pad[i] ^= 0x36;
	sha1Init(inner);
	sha1Update(inner, pad, sizeof(pad));

	for(u32 i = 0; i < sizeof(pad); i++) pad[i] ^= 0x36 ^ 0x5C;
	sha1Init(outer);
	sha1Update(outer, pad, sizeof(pad));
}

static void hmacFinal(Sha1 *const inner, const Sha1 *const outerInit, u8 out[SHA1_SIZE])
{
	Sha1 outer = *outerInit;
	sha1Final(inner, out);
	sha1Update(&outer, out, SHA1_SIZE);
	sha1Final(&outer, out);
}

void hmacSha1(const void *const key, const u32 keySize, const void *const data, const u32 size, u8 out[SHA1_SIZE])
{
	Sha1 inner, outer;
	hmacInit(&inner, &outer, key, keySize);
	sha1Update(&inner, data, size);
	hmacFinal(&inner, &outer, out);
}

void wpaPrf(const void *const key, const u32 keySize, const char *const label,
            const void *const data, const u32 size, u8 *out, u32 outSize)
{
	Sha1 innerInit, outer;
	hmacInit(&innerInit, &outer, key, keySize);
	sha1Update(&innerInit, label, strlen(label) + 1); // Including the termination.
	sha1Update(&innerInit, data, size);

	for(u8 i = 0; outSize > 0; i++)
	{
		u8 hash[SHA1_SIZE];
		Sha1 inner = innerInit;
		sha1Update(&inner, &i, 1);
		hmacFinal(&inner, &outer, hash);

		const u32 copy = (outSize > SHA1_SIZE ? SHA1_SIZE : outSize);
		memcpy(out, hash, copy);
		out += copy;
		outSize -= copy;
	}
}

static u8 gfMul(u8 a, u8 b)
{
	u8 res = 0;
	while(b != 0)
	{
		if(b & 1) res ^= a;
		a = a<<1 ^ (a & 0x80 ? 0x1B : 0);
		b >>= 1;
	}

	return res;
}

static u8 g_sbox[256], g_inverse[256];
static u32 g_mixTable[256]; // Inverse column mix of the first byte of a column.

void aesPrepare(void)
{
	static bool done = false;
	if(done) return;

	u8 p = 1, q = 1;
	do
	{
		coPoll();
		p = gfMul(p, 3);
		q = gfMul(q, 0xF6); // Inverse of 3.

		const u32 tmp = q * 0x101u;
		const u8 val = (tmp ^ tmp>>4 ^ tmp>>5 ^ tmp>>6 ^ tmp>>7) ^ 0x63;
		g_sbox[p] = val;
		g_inverse[val] = p;
	} while(p != 1);

	g_sbox[0] = 0x63;
	g_inverse[0x63] = 0;

	for(u32 i = 0; i < 256; i++)
	{
		coPoll();
		g_mixTable[i] = gfMul(i, 14) | (u32)gfMul(i, 9)<<8 | (u32)gfMul(i, 13)<<16 | (u32)gfMul(i, 11)<<24;
	}
	done = true;
}

static void aesExpandKey(const u8 key[16], u8 keys[176])
{
	memcpy(keys, key, 16);
	u8 rcon = 1;
	for(u32 i = 16; i < 176; i += 4)
	{
		u8 tmp[4];
		memcpy(tmp, &keys[i - 4], 4);
		if(i % 16 == 0)
		{
			const u8 first = tmp[0];
			tmp[0] = g_sbox[tmp[1]] ^ rcon;
			tmp[1] = g_sbox[tmp[2]];
			tmp[2] = g_sbox[tmp[3]];
			tmp[3] = g_sbox[first];
			rcon = gfMul(rcon, 2);
		}
		for(u32 j = 0; j < 4; j++) keys[i + j] = keys[i - 16 + j] ^ tmp[j];
	}
}

static void aesDecryptBlock(const u8 keys[176], u8 block[16])
{
	for(u32 i = 0; i < 16; i++) block[i] ^= keys[160 + i];

	for(u32 round = 10; round-- > 0;)
	{
		coPoll();
		// Inverse row shift and substitution.
		u8 tmp[16];
		for(u32 i = 0; i < 16; i++) tmp[(i + i % 4 * 4) % 16] = g_inverse[block[i]];
		for(u32 i = 0; i < 16; i++) block[i] = tmp[i] ^ keys[round * 16 + i];
		if(round == 0) break;

		for(u32 i = 0; i < 16; i += 4)
		{
			const u32 col = g_mixTable[block[i]] ^ rol(g_mixTable[block[i + 1]], 8) ^
			                rol(g_mixTable[block[i + 2]], 16) ^ rol(g_mixTable[block[i + 3]], 24);
			for(u32 j = 0; j < 4; j++) block[i + j] = col>>(8 * j);
		}
	}
}

bool aesUnwrap(const u8 key[16], const u8 *const in, const u32 size, u8 *const out)
{
	if(size < 24 || size % 8 != 0) return false;

	u8 keys[176];
	aesPrepare();
	aesExpandKey(key, keys);

	const u32 n = size / 8 - 1;
	u8 block[16];
	memcpy(block, in, 8);
	memmove(out, in + 8, n * 8);

	for(u32 j = 6; j-- > 0;)
	{
		for(u32 i = n; i > 0; i--)
		{
			const u32 t = n * j + i;
			for(u32 k = 0; k < 4; k++) block[4 + k] ^= t>>(24 - k * 8);
			memcpy(&block[8], &out[(i - 1) * 8], 8);
			aesDecryptBlock(keys, block);
			memcpy(&out[(i - 1) * 8], &block[8], 8);
		}
	}

	u8 diff = 0;
	for(u32 i = 0; i < 8; i++) diff |= block[i] ^ 0xA6;

	return diff == 0;
}
