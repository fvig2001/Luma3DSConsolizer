#pragma once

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

#include "types.h"


#ifdef __cplusplus
extern "C"
{
#endif

// Everything needed for the WPA2-PSK key exchange. The WiFi chip encrypts the data itself.
// No hardware access so it can be tested on a PC.
#define SHA1_SIZE  (20u)


void hmacSha1(const void *const key, const u32 keySize, const void *const data, const u32 size, u8 out[SHA1_SIZE]);

// Key expansion (PRF-n of IEEE 802.11).
void wpaPrf(const void *const key, const u32 keySize, const char *const label,
            const void *const data, const u32 size, u8 *out, u32 outSize);

// Calculates the tables for aesUnwrap(), which does it itself if needed. Call it before the key exchange to save time.
void aesPrepare(void);

// AES-128 key unwrap (RFC 3394). size is the wrapped size. out gets size - 8 bytes.
// Returns false if the data is corrupted or the key is wrong.
bool aesUnwrap(const u8 key[16], const u8 *const in, const u32 size, u8 *const out);

#ifdef __cplusplus
} // extern "C"
#endif
