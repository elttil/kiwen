// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arpa/inet.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

const char *inet_ntop(int af, const void *restrict src, char *restrict dst,
                      socklen_t size) {
  if (AF_INET != af) {
    errno = EAFNOSUPPORT;
    return NULL;
  }
  const uint8_t *octets = src;
  char buffer[INET_ADDRSTRLEN];
  int length = snprintf(buffer, sizeof(buffer), "%u.%u.%u.%u", octets[0],
                        octets[1], octets[2], octets[3]);
  if ((socklen_t)length + 1 > size) {
    errno = ENOSPC;
    return NULL;
  }
  memcpy(dst, buffer, length + 1);
  return dst;
}
