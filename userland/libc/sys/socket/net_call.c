// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "net_call.h"

_Static_assert(sizeof(struct sockaddr_in) == sizeof(struct net_addr),
               "sockaddr_in is copied to the wire");
_Static_assert(AF_INET == NET_AF_INET, "passed through");
_Static_assert(SOL_SOCKET == NET_SOL_SOCKET && SO_ERROR == NET_SO_ERROR &&
                   SO_REUSEADDR == NET_SO_REUSEADDR && SO_TYPE == NET_SO_TYPE &&
                   SO_ACCEPTCONN == NET_SO_ACCEPTCONN,
               "passed through");
_Static_assert(IPPROTO_TCP == NET_IPPROTO_TCP, "passed through");
_Static_assert(SOCK_STREAM == NET_SOCK_STREAM && SOCK_DGRAM == NET_SOCK_DGRAM,
               "passed through");
_Static_assert(SHUT_RD == NET_SHUT_RD && SHUT_WR == NET_SHUT_WR &&
                   SHUT_RDWR == NET_SHUT_RDWR,
               "passed through");

int __net_errno(err_t e) {
  // Only a socket's server takes these requests.
  if (ERROR_OPERATION_NOT_SUPPORTED == e) {
    return ENOTSOCK;
  }
  if (ERROR_OD_HAS_NO_IPC_SEND == e) {
    return ENOTSOCK;
  }
  return error_to_errno(e);
}

int __net_call(int fd, const struct net_ctl *ctl, const void *payload,
               size_t payload_len, void *out, size_t out_max, int *out_fd) {
  if (payload_len > NET_PAYLOAD_MAX) {
    errno = EMSGSIZE;
    return -1;
  }
  u8 request[sizeof(*ctl) + NET_PAYLOAD_MAX];
  memcpy(request, ctl, sizeof(*ctl));
  if (payload_len) {
    memcpy(request + sizeof(*ctl), payload, payload_len);
  }

  size_t out_len = 0;
  int attached = -1;
  err_t e = fs_control_parked(fd, request, sizeof(*ctl) + payload_len, out,
                              out_max, &out_len, &attached,
                              TIMEOUT_IPC_FOREVER);
  if (ERROR_SUCCESS != e) {
    errno = __net_errno(e);
    return -1;
  }
  if (out_fd) {
    *out_fd = attached;
  } else {
    sa_close(attached);
  }
  return (int)out_len;
}

bool __net_addr_from(const struct sockaddr *addr, socklen_t addrlen,
                     struct net_addr *out) {
  if (!addr || addrlen < sizeof(struct sockaddr_in)) {
    errno = EINVAL;
    return false;
  }
  memcpy(out, addr, sizeof(*out));
  if (AF_INET != out->family) {
    errno = EAFNOSUPPORT;
    return false;
  }
  return true;
}

void __net_addr_to(const struct net_addr *in, struct sockaddr *addr,
                   socklen_t *addrlen) {
  if (!addr || !addrlen) {
    return;
  }
  size_t n = *addrlen < sizeof(*in) ? *addrlen : sizeof(*in);
  memcpy(addr, in, n);
  *addrlen = sizeof(*in);
}
