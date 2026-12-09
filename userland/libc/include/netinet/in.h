// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef NETINET_IN_H
#define NETINET_IN_H
#ifdef __cplusplus
extern "C" {
#endif
#include <sys/socket.h>
#include <typedefs.h>

typedef u16 in_port_t;
typedef u32 in_addr_t;

#define IPPROTO_IP 0
#define IPPROTO_TCP 6
#define IPPROTO_UDP 17

// Host byte order, as POSIX has them: htonl() before use.
#define INADDR_ANY ((in_addr_t)0x00000000)
#define INADDR_BROADCAST ((in_addr_t)0xffffffff)
#define INADDR_NONE ((in_addr_t)0xffffffff)
#define INADDR_LOOPBACK ((in_addr_t)0x7f000001)

#define INET_ADDRSTRLEN 16

struct in_addr {
  in_addr_t s_addr; // network byte order
};

struct sockaddr_in {
  sa_family_t sin_family;
  in_port_t sin_port; // network byte order
  struct in_addr sin_addr;
  char sin_zero[8];
};

#ifdef __cplusplus
}
#endif
// arpa/inet.h needs in_addr_t, so it comes after the definitions above.
#include <arpa/inet.h>
#endif // NETINET_IN_H
