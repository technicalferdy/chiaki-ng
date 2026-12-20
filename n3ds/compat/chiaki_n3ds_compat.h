// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

/*
 * Compatibility definitions for building chiaki-lib against libctru.
 *
 * libctru's socket layer is IPv4 only and ships no IPv6 types, although
 * chiaki's code refers to them (IPv6 discovery, holepunch info structs).
 * These definitions let that code compile; IPv6 sockets fail at runtime,
 * which chiaki already handles (the Switch behaves the same way).
 *
 * Force-included into chiaki-lib on 3DS, see lib/CMakeLists.txt.
 */

#ifndef CHIAKI_N3DS_COMPAT_H
#define CHIAKI_N3DS_COMPAT_H

#ifdef __3DS__

#include <stdint.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#ifndef INET6_ADDRSTRLEN
#define INET6_ADDRSTRLEN 46
#endif

#ifndef IPPROTO_IPV6
#define IPPROTO_IPV6 41
#endif

#ifndef IPV6_V6ONLY
#define IPV6_V6ONLY 26
#endif

struct in6_addr
{
	union
	{
		uint8_t s6_addr[16];
		uint16_t s6_addr16[8];
		uint32_t s6_addr32[4];
	};
};

struct sockaddr_in6
{
	sa_family_t sin6_family;
	in_port_t sin6_port;
	uint32_t sin6_flowinfo;
	struct in6_addr sin6_addr;
	uint32_t sin6_scope_id;
};

#define IN6ADDR_ANY_INIT {{{ 0 }}}
static const struct in6_addr chiaki_n3ds_in6addr_any = IN6ADDR_ANY_INIT;
#define in6addr_any chiaki_n3ds_in6addr_any

#endif // __3DS__

#endif // CHIAKI_N3DS_COMPAT_H
