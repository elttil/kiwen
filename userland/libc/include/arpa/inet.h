// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#ifndef ARPA_INET_H
#define ARPA_INET_H
#ifdef __cplusplus
extern "C" {
#endif
#include <netinet/in.h>
#include <stdint.h>

uint32_t htonl(uint32_t hl);
uint16_t htons(uint16_t hs);
uint32_t ntohl(uint32_t nl);
uint16_t ntohs(uint16_t ns);

in_addr_t inet_addr(const char *cp);
int inet_pton(int af, const char *__restrict src, void *__restrict dst);
const char *inet_ntop(int af, const void *__restrict src, char *__restrict dst,
                      socklen_t size);
#ifdef __cplusplus
}
#endif
#endif // ARPA_INET_H
