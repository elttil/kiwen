// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_NETPROTO_H
#define SYS_NETPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <typedefs.h>

// What netd answers over FS_OP_CTL. A socket is an open of "tcp" or "udp" on
// netd, with O_NONBLOCK in the open's flags if wanted; every request below
// goes to that socket's own od. A READ or WRITE on it is recv() or send().
//
// A socket's state lives in netd alone, so its od is all a holder needs.
//
// A request that has to wait (connect, accept, recvfrom) is answered when
// the thing it waits for happens. On an O_NONBLOCK socket it is answered at
// once instead, with the status noted at each op.

// struct sockaddr_in's layout; port and ip in network byte order.
struct net_addr {
  u16 family; // NET_AF_INET
  u16 port;
  u32 ip;
  u8 zero[8];
};
_Static_assert(16 == sizeof(struct net_addr), "wire layout");

#define NET_AF_INET 2

// Out of the range of every other server's ops, so a ctl meant for a socket
// is refused by anything that is not one.
#define NET_CTL(n) (0x4E455400u | (n))

// `addr` is the local address: ip 0 or netd's own, port 0 to be given one.
#define NET_CTL_BIND NET_CTL(1)
// `arg` is the backlog. Commits the socket: it can never connect.
#define NET_CTL_LISTEN NET_CTL(2)
// `addr` is the peer. Commits the socket: it can never listen, or connect
// again. TCP: answered once the connection is established or has failed;
// O_NONBLOCK gets ERROR_IN_PROGRESS, then FS_POLL_OUT and NET_SO_ERROR.
#define NET_CTL_CONNECT NET_CTL(3)
// Answer: the peer's struct net_addr, with the connection's od attached.
// `arg` is NET_ACCEPT_*. O_NONBLOCK gets ERROR_CTL_WOULD_BLOCK.
#define NET_CTL_ACCEPT NET_CTL(4)
// Answer: a struct net_addr.
#define NET_CTL_GETSOCKNAME NET_CTL(5)
#define NET_CTL_GETPEERNAME NET_CTL(6)
// `level` and `name` pick the option. Answer: its value, an i32.
#define NET_CTL_GETSOCKOPT NET_CTL(7)
// The value follows the struct net_ctl.
#define NET_CTL_SETSOCKOPT NET_CTL(8)
// `arg` is NET_SHUT_*.
#define NET_CTL_SHUTDOWN NET_CTL(9)
// UDP. `addr` is the destination; the datagram follows the struct net_ctl.
// ERROR_ALREADY_CONNECTED on a connected socket, which has one peer.
#define NET_CTL_SENDTO NET_CTL(10)
// UDP. `arg` is the most datagram bytes wanted. Answer: the sender's
// struct net_addr, then the datagram. O_NONBLOCK gets ERROR_CTL_WOULD_BLOCK.
#define NET_CTL_RECVFROM NET_CTL(11)

struct net_ctl {
  u32 op;
  u32 arg;
  u32 level;
  u32 name;
  struct net_addr addr;
};
_Static_assert(32 == sizeof(struct net_ctl), "wire layout");

// The accepted connection is O_NONBLOCK.
#define NET_ACCEPT_NONBLOCK (1 << 0)

#define NET_SHUT_RD 0
#define NET_SHUT_WR 1
#define NET_SHUT_RDWR 2

#define NET_SOL_SOCKET 1
#define NET_SO_REUSEADDR 2
#define NET_SO_TYPE 3 // NET_SOCK_*
// An err_t, not an errno: what failed with nobody waiting to be told.
// Reading it clears it.
#define NET_SO_ERROR 4
#define NET_SO_ACCEPTCONN 30

#define NET_IPPROTO_TCP 6
#define NET_TCP_NODELAY 1

#define NET_SOCK_STREAM 1
#define NET_SOCK_DGRAM 2

#ifdef __cplusplus
}
#endif
#endif // SYS_NETPROTO_H
