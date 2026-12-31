// SPDX-License-Identifier: GPL-3.0-or-later
// Native test of arm9/source/wifi_settings.c with a simulated flash chip. This is C++ so that the registers can be objects.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "wifi_settings.h"
#include "fs.h"

static uint8_t flash[0x20000];
static struct
{
	uint32_t cfg, cnt, blklen, left, pos, polls;
	bool hasCommand, dead;
} spi;
static uint8_t ipFile[8];
static uint32_t ipFileSize;

enum RegId { CFG, CNT, CS, BLKLEN, FIFO, STAT };
template<RegId id> struct Reg
{
	operator uint32_t() const
	{
		if(id == CFG) return spi.cfg;
		if(id == CNT) return spi.dead ? spi.cnt | 1u<<15 : spi.cnt;
		if(id == STAT) return spi.dead || (++spi.polls & 1);
		assert(id == FIFO && (spi.cnt & 0xA000) == 0x8000 && spi.hasCommand && spi.left >= 4 && spi.pos + 4 <= sizeof(flash));
		uint32_t val;
		memcpy(&val, &flash[spi.pos], 4);
		spi.pos  += 4;
		spi.left -= 4;
		if(spi.left == 0) spi.cnt &= ~0x8000u;
		return val;
	}
	void operator=(const uint32_t val) const
	{
		if(id == CFG) spi.cfg = val;
		else if(id == BLKLEN) spi.blklen = val;
		else if(id == CS) spi.hasCommand = false;
		else if(id == CNT)
		{
			assert((spi.cfg & 1) && (val & 0xC7) == 0x43); // New interface, chip select 1, 4 MHz.
			spi.cnt  = val;
			spi.left = spi.blklen;
		}
		else
		{
			assert(id == FIFO && (spi.cnt & 0xA000) == 0xA000 && spi.left == 4 && (val & 0xFF) == 3);
			spi.pos = (val>>8 & 0xFF)<<16 | (val>>16 & 0xFF)<<8 | val>>24;
			spi.hasCommand = true;
			spi.cnt &= ~0x8000u;
		}
	}
};
static const Reg<CFG> regCfg{};
static const Reg<CNT> regCnt{};
static const Reg<CS> regCs{};
static const Reg<BLKLEN> regBlklen{};
static const Reg<FIFO> regFifo{};
static const Reg<STAT> regStat{};

u8 *memsearch(u8 *startPos, const void *pattern, u32 size, u32 patternSize)
{
	return (u8*)memmem(startPos, size, pattern, patternSize);
}

#include "settings.inc" // wifi_settings.c with these registers.

u32 fileRead(void *dest, const char *path, u32 maxSize)
{
	assert(strcmp(path, "input_redirection_ip.bin") == 0);
	if(ipFileSize > maxSize) return 0;
	memcpy(dest, ipFile, ipFileSize);
	return ipFileSize;
}

static uint8_t* setSlot(const uint32_t num, const char *const ssid, const uint8_t key, const uint8_t type)
{
	uint8_t *const slot = &flash[0x1FE00 - 0x400 - (3 - num) * 0x200];
	for(uint32_t i = 0; i < 0x200; i++) slot[i] = rand()>>8;
	memset(slot + 0x40, 0, 32);
	memcpy(slot + 0x40, ssid, strlen(ssid));
	memset(slot + 0x100, key, 32);
	slot[0xE7]  = 0;
	slot[0xE8]  = strlen(ssid);
	slot[0xE9]  = 0;
	slot[0x181] = type;
	for(uint32_t i = 0; i < 0x200; i += 0x100)
	{
		const uint16_t crc = crc16(slot + i, 0xFE);
		slot[i + 0xFE] = crc;
		slot[i + 0xFF] = crc>>8;
	}
	return slot;
}

static DsrNetwork networks[DSR_MAX_NETWORKS];
static uint32_t get(void)
{
	memset(networks, 0xAA, sizeof(networks));
	spi.cfg = 6;
	const uint32_t num = readWifiNetworks(networks);
	assert(spi.cfg == 6 && !spi.hasCommand);

	static const DsrNetwork empty = {};
	for(uint32_t i = num; i < DSR_MAX_NETWORKS; i++) assert(memcmp(&networks[i], &empty, sizeof(empty)) == 0);
	return num;
}

static bool isNetwork(const uint32_t num, const char *const ssid, const uint8_t key)
{
	uint8_t name[32] = {}, pmk[32];
	memcpy(name, ssid, strlen(ssid));
	memset(pmk, key, 32);
	return networks[num].ssidSize == strlen(ssid) && memcmp(networks[num].ssid, name, 32) == 0 && memcmp(networks[num].pmk, pmk, 32) == 0;
}

int main(void)
{
	static const uint8_t check[] = "123456789";
	assert(crc16(check, 9) == 0xBB3D);

	memset(flash, 0xFF, sizeof(flash));
	flash[0x20] = (0x1FE00 / 8) & 0xFF;
	flash[0x21] = (0x1FE00 / 8)>>8;
	assert(get() == 0); // Nothing saved.

	const char *const longName = "12345678901234567890123456789012";
	setSlot(1, "Home", 2, 7);
	assert(get() == 1 && isNetwork(0, "Home", 2));
	setSlot(0, longName, 1, 5);
	setSlot(2, "Third", 3, 7);
	assert(get() == 3 && isNetwork(0, longName, 1) && isNetwork(1, "Home", 2) && isNetwork(2, "Third", 3));

	setSlot(0, "WEP", 1, 1);
	setSlot(1, "Damaged", 2, 7)[0x110] ^= 1;
	assert(get() == 1 && isNetwork(0, "Third", 3));
	setSlot(2, "Damaged", 3, 7)[0x50] ^= 1;
	assert(get() == 0);

	setSlot(0, "Home", 1, 7);
	flash[0x21] = 0; // The settings can't be there.
	assert(get() == 0);
	spi.dead = true; // Doesn't hang.
	assert(get() == 0);

	// The address.
	uint8_t program[] = "codeDSRWANTEDIP4\0\0\0\0code";
	setWantedIp(program, sizeof(program));
	assert(memcmp(program, "codeDSRWANTEDIP4\0\0\0\0code", sizeof(program)) == 0);
	memcpy(ipFile, "\xC0\xA8\x01\x32", 4);
	ipFileSize = 5;
	setWantedIp(program, sizeof(program));
	assert(program[16] == 0);
	ipFileSize = 4;
	setWantedIp(program, sizeof(program));
	assert(memcmp(program, "codeDSRWANTEDIP4\xC0\xA8\x01\x32" "code", sizeof(program)) == 0);
	uint8_t other[] = "something else";
	setWantedIp(other, sizeof(other));
	assert(strcmp((char*)other, "something else") == 0);

	puts("Settings OK");
	return 0;
}
