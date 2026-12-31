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
#include "wifi/net.h"


#define ETH_TYPE_IPV4       (0x0800u)
#define ETH_TYPE_ARP        (0x0806u)

#define ARP_REQUEST         (1u)
#define ARP_REPLY           (2u)

#define IP_PROTO_ICMP       (1u)
#define IP_PROTO_UDP        (17u)

#define ICMP_ECHO_REPLY     (0u)
#define ICMP_ECHO_REQUEST   (8u)

#define DHCP_SERVER_PORT    (67u)
#define DHCP_CLIENT_PORT    (68u)
#define DHCP_MAGIC          (0x63825363u)
#define DHCP_DISCOVER       (1u)
#define DHCP_OFFER          (2u)
#define DHCP_REQUEST        (3u)
#define DHCP_ACK            (5u)
#define DHCP_NAK            (6u)

#define OPT_PAD             (0u)
#define OPT_HOST_NAME       (12u)
#define OPT_REQUESTED_IP    (50u)
#define OPT_LEASE_TIME      (51u)
#define OPT_MESSAGE_TYPE    (53u)
#define OPT_SERVER_ID       (54u)
#define OPT_PARAMETERS      (55u)
#define OPT_CLIENT_ID       (61u)
#define OPT_END             (255u)

#define RETRY_MS            (2000u)
#define RENEW_RETRY_MS      (60000u)
#define REQUEST_TRIES       (4u)
#define LINK_IDLE_MS        (5000u)  // Without packets for us.
#define LINK_RETRY_MS       (1000u)
#define LINK_TRIES          (5u)
#define MIN_LEASE_SECONDS   (60u)
#define MAX_LEASE_SECONDS   (86400u) // We just renew more often with longer ones.

// All big endian.
typedef struct
{
	u8 hwType[2];
	u8 protoType[2];
	u8 hwSize;
	u8 protoSize;
	u8 operation[2];
	u8 srcMac[6];
	u8 srcIp[4];
	u8 dstMac[6];
	u8 dstIp[4];
} Arp;
static_assert(sizeof(Arp) == 28, "Error: Arp has the wrong size!");

typedef struct
{
	u8 versionSize;
	u8 service;
	u8 size[2];
	u8 id[2];
	u8 fragment[2];
	u8 ttl;
	u8 protocol;
	u8 checksum[2];
	u8 src[4];
	u8 dst[4];
} Ip;
static_assert(sizeof(Ip) == 20, "Error: Ip has the wrong size!");

typedef struct
{
	u8 srcPort[2];
	u8 dstPort[2];
	u8 size[2];
	u8 checksum[2];
} Udp;
static_assert(sizeof(Udp) == 8, "Error: Udp has the wrong size!");

typedef struct
{
	u8 operation;
	u8 hwType;
	u8 hwSize;
	u8 hops;
	u8 id[4];
	u8 seconds[2];
	u8 flags[2];
	u8 clientIp[4];
	u8 yourIp[4];
	u8 serverIp[4];
	u8 relayIp[4];
	u8 mac[16];
	u8 unused[192];
	u8 magic[4];
	u8 options[];
} Dhcp;
static_assert(sizeof(Dhcp) == 240, "Error: Dhcp has the wrong size!");

typedef enum
{
	STATE_DISCOVER = 0u, // Waiting for an offer.
	STATE_REQUEST  = 1u, // Waiting for the confirmation.
	STATE_BOUND    = 2u,
	STATE_RENEW    = 3u  // Still usable but we are asking for more time.
} DhcpState;


// The 3DS system always asks for the same address, no matter which one it got in between. We can't find out which one
// that is, so the user can set it.
volatile NetWantedIp g_netWantedIp __attribute__((section(".data"), aligned(4))) = {{'D', 'S', 'R', 'W', 'A', 'N', 'T', 'E', 'D', 'I', 'P', '4'}, {0}};

static const u8 g_broadcastMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static const u8 g_broadcastIp[4] = {255, 255, 255, 255};
static const u8 g_noIp[4] = {0};
static const u8 g_noMac[6] = {0};

static struct
{
	u8 mac[6];
	NetSendFunc send;
	NetUdpFunc udp;
	u16 ipId;

	DhcpState state;
	u32 dhcpId;
	u8 ip[4];       // Offered or ours depending on the state.
	u8 serverId[4];
	u32 timer;      // Ms until the next action.
	u32 tries;
	u32 leaseLeft;  // Ms.
	u32 leaseMs;

	// Nobody tells us if the AP has forgotten us, for example while the console was paused. So ask the DHCP server for
	// its MAC address if it's quiet. Not all networks have it in reach. Only trust this if it answered before.
	bool linkAnswered;
	u32 linkTimer;  // Ms until the next question.
	u32 linkTries;

	// The last one that sent us UDP (the remote input program). Debug reports go there.
	bool peerValid;
	u8 peerMac[6];
	u8 peerIp[4];
} g_net;



static u32 getBe16(const u8 *const data)
{
	return (u32)data[0]<<8 | data[1];
}

static u32 getBe32(const u8 *const data)
{
	return getBe16(data)<<16 | getBe16(data + 2);
}

static void putBe16(u8 *const data, const u32 val)
{
	data[0] = val>>8;
	data[1] = val;
}

static void putBe32(u8 *const data, const u32 val)
{
	putBe16(data, val>>16);
	putBe16(data + 2, val);
}

static u32 sumBytes(u32 sum, const void *const data, const u32 size)
{
	const u8 *const data8 = (const u8*)data;
	for(u32 i = 0; i < size; i++) sum += (i % 2 == 0 ? (u32)data8[i]<<8 : data8[i]);

	return sum;
}

static u16 finishSum(u32 sum)
{
	while(sum>>16 != 0) sum = (sum & 0xFFFFu) + (sum>>16);

	return ~sum;
}

static u32 udpPseudoSum(const Ip *const ip, const u32 udpSize)
{
	return sumBytes(IP_PROTO_UDP + udpSize, ip->src, 8);
}

// The contents must already be behind the header.
static void sendIp(const u8 dstMac[6], const u8 srcIp[4], const u8 dstIp[4], const u8 protocol, u8 *const packet, const u32 dataSize)
{
	Ip *const ip = (Ip*)packet;
	memset(ip, 0, sizeof(Ip));
	ip->versionSize = 0x45;
	putBe16(ip->size, sizeof(Ip) + dataSize);
	putBe16(ip->id, g_net.ipId++);
	ip->ttl      = 64;
	ip->protocol = protocol;
	memcpy(ip->src, srcIp, 4);
	memcpy(ip->dst, dstIp, 4);
	putBe16(ip->checksum, finishSum(sumBytes(0, ip, sizeof(Ip))));

	g_net.send(dstMac, ETH_TYPE_IPV4, packet, sizeof(Ip) + dataSize);
}

static void sendArp(const u8 dst[6], const u16 operation, const u8 dstMac[6], const u8 dstIp[4])
{
	Arp arp = {{0, 1}, {ETH_TYPE_IPV4>>8, ETH_TYPE_IPV4 & 0xFFu}, 6, 4, {0, operation}, {0}, {0}, {0}, {0}};
	memcpy(arp.srcMac, g_net.mac, 6);
	memcpy(arp.srcIp, g_net.ip, 4);
	memcpy(arp.dstMac, dstMac, 6);
	memcpy(arp.dstIp, dstIp, 4);

	g_net.send(dst, ETH_TYPE_ARP, &arp, sizeof(arp));
}

static u8* addOption(u8 *const out, const u8 type, const void *const data, const u8 size)
{
	out[0] = type;
	out[1] = size;
	memcpy(out + 2, data, size);

	return out + 2 + size;
}

static void sendDhcp(const u8 type)
{
	// The same as the 3DS system sends. Otherwise some routers think this is another device and the address changes
	// each time a game is started or closed.
	static const char hostName[] = "Nintendo 3DS";
	static const u8 parameters[6] = {1, 3, 6, 15, 28, 33};
	u8 clientId[7] = {1}; // Ethernet.
	memcpy(&clientId[1], g_net.mac, 6);

	u8 packet[400] = {0};
	Udp *const udp = (Udp*)&packet[sizeof(Ip)];
	Dhcp *const dhcp = (Dhcp*)&packet[sizeof(Ip) + sizeof(Udp)];
	dhcp->operation = 1;
	dhcp->hwType    = 1;
	dhcp->hwSize    = 6;
	putBe32(dhcp->id, g_net.dhcpId);
	memcpy(dhcp->mac, g_net.mac, 6);
	putBe32(dhcp->magic, DHCP_MAGIC);

	const bool renew = g_net.state == STATE_RENEW;
	if(renew) memcpy(dhcp->clientIp, g_net.ip, 4);

	u8 *opt = addOption(dhcp->options, OPT_MESSAGE_TYPE, &type, 1);
	if(type == DHCP_REQUEST && !renew) opt = addOption(opt, OPT_SERVER_ID, g_net.serverId, 4);
	opt = addOption(opt, OPT_CLIENT_ID, clientId, sizeof(clientId));
	if(type == DHCP_REQUEST && !renew) opt = addOption(opt, OPT_REQUESTED_IP, g_net.ip, 4);
	if(type == DHCP_DISCOVER)
	{
		u8 wanted[4];
		for(u32 i = 0; i < 4; i++) wanted[i] = g_netWantedIp.ip[i];
		if(memcmp(wanted, g_noIp, 4) != 0) opt = addOption(opt, OPT_REQUESTED_IP, wanted, 4);
	}
	opt = addOption(opt, OPT_HOST_NAME, hostName, sizeof(hostName) - 1);
	opt = addOption(opt, OPT_PARAMETERS, parameters, sizeof(parameters));
	*opt++ = OPT_END;

	// Old servers want at least 300 bytes.
	u32 dhcpSize = opt - (u8*)dhcp;
	if(dhcpSize < 300) dhcpSize = 300;

	const u32 udpSize = sizeof(Udp) + dhcpSize;
	putBe16(udp->srcPort, DHCP_CLIENT_PORT);
	putBe16(udp->dstPort, DHCP_SERVER_PORT);
	putBe16(udp->size, udpSize);
	Ip addresses = {0};
	memcpy(addresses.src, (renew ? g_net.ip : g_noIp), 4);
	memcpy(addresses.dst, g_broadcastIp, 4);
	const u16 sum = finishSum(sumBytes(udpPseudoSum(&addresses, udpSize), udp, udpSize));
	putBe16(udp->checksum, (sum == 0 ? 0xFFFFu : sum));

	sendIp(g_broadcastMac, addresses.src, g_broadcastIp, IP_PROTO_UDP, packet, udpSize);
}

void netBroadcastUdp(const u16 port, const void *const data, const u32 size)
{
	static u8 packet[sizeof(Ip) + sizeof(Udp) + 1024] __attribute__((aligned(4))); // Not on the small stack.
	if(netGetIp() == NULL || size > 1024) return;

	Udp *const udp = (Udp*)&packet[sizeof(Ip)];
	memcpy(udp + 1, data, size);
	const u32 udpSize = sizeof(Udp) + size;
	putBe16(udp->srcPort, port);
	putBe16(udp->dstPort, port);
	putBe16(udp->size, udpSize);
	putBe16(udp->checksum, 0); // Optional for IPv4.
	sendIp(g_broadcastMac, g_net.ip, g_broadcastIp, IP_PROTO_UDP, packet, udpSize);
	// Some networks don't pass on broadcasts. Also to the remote input program.
	if(g_net.peerValid) sendIp(g_net.peerMac, g_net.ip, g_net.peerIp, IP_PROTO_UDP, packet, udpSize);
}

static void startDiscover(void)
{
	g_net.state = STATE_DISCOVER;
	g_net.timer = RETRY_MS;
	g_net.dhcpId++;
	memset(g_net.ip, 0, 4);
	sendDhcp(DHCP_DISCOVER);
}

void netInit(const u8 mac[6], const u32 seed, const NetSendFunc send, const NetUdpFunc udp)
{
	memset(&g_net, 0, sizeof(g_net));
	memcpy(g_net.mac, mac, 6);
	g_net.send   = send;
	g_net.udp    = udp;
	g_net.dhcpId = seed;
	g_net.ipId   = seed>>8;

	startDiscover();
}

u32 netGetState(void)
{
	return g_net.state;
}

bool netIsLost(void)
{
	return g_net.linkAnswered && g_net.linkTries > LINK_TRIES;
}

static void linkAlive(void)
{
	g_net.linkTimer = LINK_IDLE_MS;
	g_net.linkTries = 0;
}

static void linkTick(const u32 ms)
{
	if(g_net.linkTimer > ms)
	{
		g_net.linkTimer -= ms;
		return;
	}

	g_net.linkTries++;
	g_net.linkTimer = (g_net.linkAnswered ? LINK_RETRY_MS : LINK_IDLE_MS);
	if(!netIsLost()) sendArp(g_broadcastMac, ARP_REQUEST, g_noMac, g_net.serverId);
}

const u8* netGetIp(void)
{
	return (g_net.state >= STATE_BOUND ? g_net.ip : NULL);
}

static void handleDhcp(const u8 *const data, const u32 size)
{
	const Dhcp *const dhcp = (const Dhcp*)data;
	if(size < sizeof(Dhcp) || dhcp->operation != 2 || getBe32(dhcp->id) != g_net.dhcpId ||
	   memcmp(dhcp->mac, g_net.mac, 6) != 0 || getBe32(dhcp->magic) != DHCP_MAGIC) return;

	u8 type = 0;
	u32 lease = 3600;
	const u8 *serverId = NULL;
	const u8 *const end = data + size;
	const u8 *opt = dhcp->options;
	while(opt < end && *opt != OPT_END)
	{
		if(*opt == OPT_PAD)
		{
			opt++;
			continue;
		}
		if(end - opt < 2 || end - opt - 2 < opt[1]) break;

		const u8 *const value = opt + 2;
		if(opt[0] == OPT_MESSAGE_TYPE && opt[1] == 1)    type     = *value;
		else if(opt[0] == OPT_LEASE_TIME && opt[1] == 4) lease    = getBe32(value);
		else if(opt[0] == OPT_SERVER_ID && opt[1] == 4)  serverId = value;
		opt += 2 + opt[1];
	}

	const bool ipValid = memcmp(dhcp->yourIp, g_noIp, 4) != 0;
	if(g_net.state == STATE_DISCOVER && type == DHCP_OFFER && serverId != NULL && ipValid)
	{
		memcpy(g_net.ip, dhcp->yourIp, 4);
		memcpy(g_net.serverId, serverId, 4);
		g_net.state = STATE_REQUEST;
		g_net.timer = RETRY_MS;
		g_net.tries = 1;
		sendDhcp(DHCP_REQUEST);
	}
	else if((g_net.state == STATE_REQUEST || g_net.state == STATE_RENEW) && type == DHCP_ACK && ipValid)
	{
		if(g_net.state == STATE_REQUEST && serverId != NULL && memcmp(serverId, g_net.serverId, 4) != 0) return;

		if(lease < MIN_LEASE_SECONDS) lease = MIN_LEASE_SECONDS;
		if(lease > MAX_LEASE_SECONDS) lease = MAX_LEASE_SECONDS;
		memcpy(g_net.ip, dhcp->yourIp, 4);
		g_net.state     = STATE_BOUND;
		g_net.leaseMs   = lease * 1000;
		g_net.leaseLeft = g_net.leaseMs;
		g_net.timer     = g_net.leaseMs / 2;
		g_net.linkTimer = LINK_RETRY_MS;
		g_net.linkTries = 0;

		// Tell everyone about our address so they don't use an outdated one.
		sendArp(g_broadcastMac, ARP_REQUEST, g_noMac, g_net.ip);
	}
	else if((g_net.state == STATE_REQUEST || g_net.state == STATE_RENEW) && type == DHCP_NAK) startDiscover();
}

static void handleArp(const u8 *const data, const u32 size)
{
	static const u8 start[6] = {0, 1, ETH_TYPE_IPV4>>8, ETH_TYPE_IPV4 & 0xFFu, 6, 4};
	const Arp *const arp = (const Arp*)data;
	if(size < sizeof(Arp) || memcmp(arp, start, sizeof(start)) != 0) return;
	if(netGetIp() == NULL || memcmp(arp->dstIp, g_net.ip, 4) != 0) return;

	const u32 operation = getBe16(arp->operation);
	if(operation == ARP_REPLY && memcmp(arp->srcIp, g_net.serverId, 4) == 0)
	{
		g_net.linkAnswered = true;
		linkAlive();
	}
	else if(operation == ARP_REQUEST)
		sendArp(arp->srcMac, ARP_REPLY, arp->srcMac, arp->srcIp);
}

static void handlePing(const u8 srcMac[6], const Ip *const ip, const u8 *const data, const u32 size)
{
	if(size < 8 || size > NET_MAX_PACKET - sizeof(Ip) || data[0] != ICMP_ECHO_REQUEST || data[1] != 0 ||
	   finishSum(sumBytes(0, data, size)) != 0) return;

	u8 packet[NET_MAX_PACKET];
	u8 *const icmp = &packet[sizeof(Ip)];
	memcpy(icmp, data, size);
	icmp[0] = ICMP_ECHO_REPLY;
	putBe16(&icmp[2], 0);
	putBe16(&icmp[2], finishSum(sumBytes(0, icmp, size)));

	sendIp(srcMac, g_net.ip, ip->src, IP_PROTO_ICMP, packet, size);
}

static void handleUdp(const Ip *const ip, const u8 *const data, const u32 size, const bool forUs)
{
	const Udp *const udp = (const Udp*)data;
	if(size < sizeof(Udp)) return;
	const u32 udpSize = getBe16(udp->size);
	if(udpSize < sizeof(Udp) || udpSize > size) return;

	// Most packets are broadcasts for others. Don't waste time on them.
	const u16 port = getBe16(udp->dstPort);
	if(port != DHCP_CLIENT_PORT && !forUs) return;
	if(getBe16(udp->checksum) != 0 && finishSum(sumBytes(udpPseudoSum(ip, udpSize), data, udpSize)) != 0) return;

	// We don't have an address yet while using DHCP so it's handled separately.
	if(port == DHCP_CLIENT_PORT)
	{
		if(getBe16(udp->srcPort) == DHCP_SERVER_PORT) handleDhcp(data + sizeof(Udp), udpSize - sizeof(Udp));
	}
	else if(forUs)
	{
		linkAlive();
		g_net.udp(port, data + sizeof(Udp), udpSize - sizeof(Udp));
	}
}

static void handleIp(const u8 srcMac[6], const u8 *const data, const u32 size)
{
	const Ip *const ip = (const Ip*)data;
	if(size < sizeof(Ip) || ip->versionSize>>4 != 4) return;
	const u32 headerSize = (ip->versionSize & 0xFu) * 4;
	const u32 fullSize = getBe16(ip->size);
	if(headerSize < sizeof(Ip) || fullSize < headerSize || fullSize > size) return;
	if(finishSum(sumBytes(0, data, headerSize)) != 0) return;
	if((getBe16(ip->fragment) & 0x3FFFu) != 0) return; // Fragments are not supported.

	const u8 *const contents = data + headerSize;
	const u32 contentsSize = fullSize - headerSize;
	const bool forUs = netGetIp() != NULL && memcmp(ip->dst, g_net.ip, 4) == 0;
	if(ip->protocol == IP_PROTO_UDP && forUs && contentsSize >= sizeof(Udp) && getBe16(contents + 2) != DHCP_CLIENT_PORT)
	{
		memcpy(g_net.peerMac, srcMac, 6);
		memcpy(g_net.peerIp, ip->src, 4);
		g_net.peerValid = true;
	}
	if(ip->protocol == IP_PROTO_UDP)                handleUdp(ip, contents, contentsSize, forUs);
	else if(ip->protocol == IP_PROTO_ICMP && forUs) handlePing(srcMac, ip, contents, contentsSize);
}

void netHandle(const u8 src[6], const u16 type, const u8 *const data, const u32 size)
{
	if(type == ETH_TYPE_ARP)       handleArp(data, size);
	else if(type == ETH_TYPE_IPV4) handleIp(src, data, size);
}

void netTick(const u32 ms)
{
	if(g_net.state >= STATE_BOUND)
	{
		if(g_net.leaseLeft <= ms)
		{
			startDiscover();
			return;
		}
		g_net.leaseLeft -= ms;
		linkTick(ms);
	}

	if(g_net.timer > ms)
	{
		g_net.timer -= ms;
		return;
	}

	switch(g_net.state)
	{
		case STATE_DISCOVER:
			g_net.timer = RETRY_MS;
			sendDhcp(DHCP_DISCOVER);
			break;
		case STATE_REQUEST:
			if(g_net.tries++ >= REQUEST_TRIES) startDiscover();
			else
			{
				g_net.timer = RETRY_MS;
				sendDhcp(DHCP_REQUEST);
			}
			break;
		case STATE_BOUND:
			g_net.dhcpId++;
			g_net.state = STATE_RENEW;
			// Fall through.
		case STATE_RENEW:
			g_net.timer = RENEW_RETRY_MS;
			if(g_net.timer > g_net.leaseMs / 8) g_net.timer = g_net.leaseMs / 8;
			sendDhcp(DHCP_REQUEST);
			break;
	}
}
