// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// netd through the NIC driver to QEMU's user-mode network, whose gateway is
// 10.0.2.2. Nothing there accepts or answers, so what is checked is what a
// socket does with no peer: its states, its errors and a refused connect.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <mount_table.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harness.h"

#define GATEWAY 0x0a000202u // 10.0.2.2
#define OWN_IP 0x0a00020fu  // 10.0.2.15

static int new_socket(int type) {
  int s = socket(AF_INET, type, 0);
  if (-1 == s && EACCES == errno) {
    test_skip("no /ipc/net: netd is not running");
  }
  return s;
}

static struct sockaddr_in address(u32 ip, u16 port) {
  struct sockaddr_in a = {
      .sin_family = AF_INET, .sin_port = htons(port), .sin_addr = {htonl(ip)}};
  return a;
}

static int bind_to(int s, u32 ip, u16 port) {
  struct sockaddr_in a = address(ip, port);
  return bind(s, (struct sockaddr *)&a, sizeof(a));
}

static int connect_to(int s, u32 ip, u16 port) {
  struct sockaddr_in a = address(ip, port);
  return connect(s, (struct sockaddr *)&a, sizeof(a));
}

static u16 local_port(int s) {
  struct sockaddr_in a = {0};
  socklen_t length = sizeof(a);
  CHECK_POSIX(getsockname(s, (struct sockaddr *)&a, &length));
  CHECK_EQ(length, sizeof(a));
  return ntohs(a.sin_port);
}

static int socket_error(int s) {
  int e = -1;
  socklen_t length = sizeof(e);
  CHECK_POSIX(getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &length));
  return e;
}

#define CHECK_ERRNO(expr, want)                                                \
  do {                                                                         \
    errno = 0;                                                                 \
    CHECK_EQ((long)(expr), -1L);                                               \
    CHECK_EQ(errno, want);                                                     \
  } while (0)

TEST(socket_refuses_what_netd_does_not_speak) {
  CHECK_ERRNO(socket(AF_UNSPEC, SOCK_STREAM, 0), EAFNOSUPPORT);
  CHECK_ERRNO(socket(AF_INET, 99, 0), EPROTONOSUPPORT);
  CHECK_ERRNO(socket(AF_INET, SOCK_STREAM, IPPROTO_UDP), EPROTONOSUPPORT);

  int s = REQUIRE_POSIX(new_socket(SOCK_STREAM));
  int value = 0;
  socklen_t length = sizeof(value);
  CHECK_POSIX(getsockopt(s, SOL_SOCKET, SO_TYPE, &value, &length));
  CHECK_EQ(value, SOCK_STREAM);
  CHECK_POSIX(getsockopt(s, IPPROTO_TCP, TCP_NODELAY, &value, &length));
  CHECK_EQ(value, 1);
  CHECK_ERRNO(getsockopt(s, SOL_SOCKET, 9999, &value, &length), ENOPROTOOPT);
  CHECK_ERRNO(setsockopt(s, SOL_SOCKET, 9999, &value, sizeof(value)),
              ENOPROTOOPT);
  struct stat st;
  CHECK_POSIX(fstat(s, &st));
  CHECK(S_ISSOCK(st.st_mode));
  close(s);
}

TEST(socket_calls_need_a_socket) {
  int s = REQUIRE_POSIX(new_socket(SOCK_STREAM));
  close(s);
  int file = REQUIRE_POSIX(open("/bin/true", O_RDONLY));
  CHECK_ERRNO(bind_to(file, 0, 0), ENOTSOCK);
  CHECK_ERRNO(listen(file, 1), ENOTSOCK);
  close(file);
  int door;
  const char *remainder;
  REQUIRE_POSIX(mount_table_resolve("/ipc/net", &door, &remainder));
  REQUIRE_EQ(*remainder, '\0');
  CHECK_ERRNO(listen(door, 1), ENOTSOCK);
}

TEST(tcp_socket_with_no_peer_is_not_connected) {
  int s = REQUIRE_POSIX(new_socket(SOCK_STREAM));
  char byte = 0;
  struct sockaddr_in a;
  socklen_t length = sizeof(a);
  CHECK_ERRNO(read(s, &byte, 1), ENOTCONN);
  CHECK_ERRNO(write(s, &byte, 1), ENOTCONN);
  CHECK_ERRNO(getpeername(s, (struct sockaddr *)&a, &length), ENOTCONN);
  CHECK_ERRNO(shutdown(s, SHUT_WR), ENOTCONN);
  CHECK_EQ(local_port(s), 0);
  close(s);
}

TEST(tcp_bind_gives_and_guards_a_port) {
  u16 port = (u16)(42000 + test_instance());
  int a = REQUIRE_POSIX(new_socket(SOCK_STREAM));
  CHECK_ERRNO(bind_to(a, 0x01020304u, port), EADDRNOTAVAIL);
  CHECK_POSIX(bind_to(a, 0, port));
  CHECK_EQ(local_port(a), port);
  CHECK_ERRNO(bind_to(a, 0, (u16)(port + 100)), EINVAL);

  int b = REQUIRE_POSIX(new_socket(SOCK_STREAM));
  CHECK_ERRNO(bind_to(b, 0, port), EADDRINUSE);
  CHECK_POSIX(bind_to(b, OWN_IP, 0));
  CHECK_GE(local_port(b), 49152);
  close(b);
  close(a);
}

TEST(tcp_listener_opens_and_closes) {
  u16 port = (u16)(43000 + test_instance());
  for (int i = 0; i < 3; i++) {
    int s = REQUIRE_POSIX(new_socket(SOCK_STREAM));
    REQUIRE_POSIX(bind_to(s, 0, port));
    CHECK_POSIX(listen(s, 8));
    int listening = 0;
    socklen_t length = sizeof(listening);
    CHECK_POSIX(getsockopt(s, SOL_SOCKET, SO_ACCEPTCONN, &listening, &length));
    CHECK_EQ(listening, 1);
    close(s);
  }
}

TEST(tcp_listener_never_connects) {
  int s = REQUIRE_POSIX(new_socket(SOCK_STREAM));
  REQUIRE_POSIX(listen(s, 1));
  CHECK_GE(local_port(s), 49152);
  CHECK_ERRNO(connect_to(s, GATEWAY, 1), EINVAL);
  char byte = 0;
  CHECK_ERRNO(write(s, &byte, 1), ENOTCONN);
  close(s);
}

TEST(tcp_nonblocking_accept_would_block) {
  int s = REQUIRE_POSIX(new_socket(SOCK_STREAM | SOCK_NONBLOCK));
  REQUIRE_POSIX(listen(s, 4));
  CHECK_ERRNO(accept(s, NULL, NULL), EAGAIN);
  struct pollfd p = {.fd = s, .events = POLLIN};
  CHECK_EQ(poll(&p, 1, 0), 0);
  close(s);
}

// Port 1 is closed on the host, so the gateway answers the SYN with a RST.
// Without one, netd retransmits for minutes before giving up.
TEST_CASE(tcp_connect_to_a_closed_port_is_refused, 10000, 0) {
  int s = REQUIRE_POSIX(new_socket(SOCK_STREAM));
  CHECK_ERRNO(connect_to(s, GATEWAY, 1), ECONNREFUSED);
  // connect() was told, so nobody else is.
  CHECK_EQ(socket_error(s), 0);
  char byte;
  CHECK_EQ(read(s, &byte, 1), 0);
  CHECK_ERRNO(connect_to(s, GATEWAY, 1), EINVAL);
  close(s);
}

TEST_CASE(tcp_nonblocking_connect_reports_through_so_error, 10000, 0) {
  int s = REQUIRE_POSIX(new_socket(SOCK_STREAM | SOCK_NONBLOCK));
  CHECK_ERRNO(connect_to(s, GATEWAY, 1), EINPROGRESS);
  struct pollfd p = {.fd = s, .events = POLLOUT};
  REQUIRE_EQ(poll(&p, 1, 8000), 1);
  CHECK(p.revents & POLLOUT);
  CHECK(p.revents & POLLERR);
  CHECK_EQ(socket_error(s), ECONNREFUSED);
  CHECK_EQ(socket_error(s), 0);
  close(s);
}

// The order a ported program sets a socket up in: the flag after the open.
TEST_CASE(tcp_nonblocking_set_by_fcntl_reaches_connect, 10000, 0) {
  int s = REQUIRE_POSIX(new_socket(SOCK_STREAM));
  int one = 1;
  CHECK_POSIX(setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)));
  CHECK_POSIX(fcntl(s, F_SETFL, O_NONBLOCK));
  CHECK_ERRNO(connect_to(s, GATEWAY, 1), EINPROGRESS);
  // The refusal can arrive before the second call, which then reports it.
  CHECK_EQ(connect_to(s, GATEWAY, 1), -1);
  if (ECONNREFUSED == errno) {
    CHECK_EQ(socket_error(s), 0);
    close(s);
    return;
  }
  CHECK_EQ(errno, EALREADY);
  struct pollfd p = {.fd = s, .events = POLLOUT};
  REQUIRE_EQ(poll(&p, 1, 8000), 1);
  CHECK_EQ(socket_error(s), ECONNREFUSED);
  close(s);
}

// Port 9 is discard: only the send path is exercised.
TEST(udp_sendto_the_gateway_is_sent) {
  int s = REQUIRE_POSIX(new_socket(SOCK_DGRAM));
  static const char msg[] = "net suite datagram";
  struct sockaddr_in to = address(GATEWAY, 9);
  CHECK_EQ(
      sendto(s, msg, sizeof(msg) - 1, 0, (struct sockaddr *)&to, sizeof(to)),
      (ssize_t)(sizeof(msg) - 1));
  CHECK_GE(local_port(s), 49152);
  CHECK_ERRNO(write(s, msg, 1), EDESTADDRREQ);
  close(s);
}

TEST(udp_connect_fixes_the_peer) {
  int s = REQUIRE_POSIX(new_socket(SOCK_DGRAM));
  REQUIRE_POSIX(connect_to(s, GATEWAY, 9));
  static const char msg[] = "net suite datagram";
  CHECK_EQ(write(s, msg, sizeof(msg) - 1), (ssize_t)(sizeof(msg) - 1));
  CHECK_EQ(send(s, msg, sizeof(msg) - 1, MSG_NOSIGNAL),
           (ssize_t)(sizeof(msg) - 1));

  struct sockaddr_in peer = {0};
  socklen_t length = sizeof(peer);
  CHECK_POSIX(getpeername(s, (struct sockaddr *)&peer, &length));
  CHECK_EQ(ntohl(peer.sin_addr.s_addr), GATEWAY);
  CHECK_EQ(ntohs(peer.sin_port), 9);

  CHECK_ERRNO(connect_to(s, GATEWAY, 7), EISCONN);
  struct sockaddr_in other = address(GATEWAY, 7);
  CHECK_ERRNO(sendto(s, msg, 1, 0, (struct sockaddr *)&other, sizeof(other)),
              EISCONN);
  close(s);
}

TEST(udp_bind_guards_a_port) {
  u16 port = (u16)(44000 + test_instance());
  int a = REQUIRE_POSIX(new_socket(SOCK_DGRAM));
  CHECK_POSIX(bind_to(a, 0, port));
  CHECK_EQ(local_port(a), port);
  int b = REQUIRE_POSIX(new_socket(SOCK_DGRAM));
  CHECK_ERRNO(bind_to(b, 0, port), EADDRINUSE);
  close(b);
  close(a);
  int c = REQUIRE_POSIX(new_socket(SOCK_DGRAM));
  CHECK_POSIX(bind_to(c, 0, port));
  close(c);
}

TEST(udp_nonblocking_receive_would_block) {
  int s = REQUIRE_POSIX(new_socket(SOCK_DGRAM | SOCK_NONBLOCK));
  REQUIRE_POSIX(bind_to(s, 0, 0));
  char buf[64];
  struct sockaddr_in from;
  socklen_t length = sizeof(from);
  CHECK_ERRNO(
      recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr *)&from, &length),
      EAGAIN);
  CHECK_ERRNO(recv(s, buf, sizeof(buf), 0), EAGAIN);
  struct pollfd p = {.fd = s, .events = POLLIN | POLLOUT};
  CHECK_EQ(poll(&p, 1, 0), 1);
  CHECK_EQ(p.revents, POLLOUT);
  close(s);
}
