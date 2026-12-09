// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arpa/inet.h>
#include <fcntl.h>
#include <log.h>
#include <math.h>
#include <stdbool.h>
#include <string.h>
#include <sys/netproto.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"
#include "ipv4.h"
#include "net.h"
#include "udp.h"

#define LOG(fmt, ...) logmsg("netd", fmt, ##__VA_ARGS__)

struct udp_header {
  u16 src_port; // network order
  u16 dst_port; // network order
  u16 length;   // network order - this header + payload
  u16 checksum; // network order, over the pseudo-header + this
} __attribute__((packed));

#define UDP_DATAGRAM_MAX 1472 // 1500 (ethernet MTU) - 20 (IPv4) - 8 (UDP)

struct udp_datagram {
  u32 src_ip;
  u16 src_port;
  u16 len;
  u8 data[UDP_DATAGRAM_MAX];
};

#define MAX_UDP_SOCKETS 16
// One per od, and the od's libfsserver ctx.
struct udp_socket {
  bool in_use;
  int od;
  bool bound;
  u16 local_port;
  // Set once, by connect(): the only peer it then sends to or hears from.
  bool connected;
  u32 remote_ip;
  u16 remote_port;

  // Drops the oldest on overflow.
#define UDP_RX_QUEUE_CAPACITY 8
  struct udp_datagram rx_queue[UDP_RX_QUEUE_CAPACITY];
  int rx_head;
  int rx_count;

  // One parked receive: a read, or a NET_CTL_RECVFROM if it wants the sender.
  bool read_pending;
  bool pending_wants_sender;
  u64 pending_request_id;
  int pending_reply;
  size_t pending_count;

  u32 ready; // the FS_POLL_* set last given to libfsserver
  bool ready_reported;
};
static struct udp_socket sockets[MAX_UDP_SOCKETS];

static bool local_port_in_use(u16 port) {
  for (int i = 0; i < MAX_UDP_SOCKETS; i++) {
    if (sockets[i].in_use && sockets[i].bound &&
        sockets[i].local_port == port) {
      return true;
    }
  }
  return false;
}

static u16 alloc_ephemeral_port(void) {
  static u16 next = 49152;
  for (int tries = 0; tries < 16384; tries++) {
    u16 port = next;
    next = (65535 == next) ? 49152 : (u16)(next + 1);
    if (!local_port_in_use(port)) {
      return port;
    }
  }
  return 0; // exhausted - shouldn't happen with this few sockets
}

static void rx_queue_push(struct udp_socket *s, u32 src_ip, u16 src_port,
                          const u8 *data, u16 len) {
  if (s->rx_count >= UDP_RX_QUEUE_CAPACITY) {
    s->rx_head = (s->rx_head + 1) % UDP_RX_QUEUE_CAPACITY;
    s->rx_count--;
  }
  struct udp_datagram *d =
      &s->rx_queue[(s->rx_head + s->rx_count) % UDP_RX_QUEUE_CAPACITY];
  d->src_ip = src_ip;
  d->src_port = src_port;
  d->len = len;
  memcpy(d->data, data, len);
  s->rx_count++;
}

// Valid until the next push.
static const struct udp_datagram *rx_queue_pop(struct udp_socket *s) {
  if (0 == s->rx_count) {
    return NULL;
  }
  const struct udp_datagram *d = &s->rx_queue[s->rx_head];
  s->rx_head = (s->rx_head + 1) % UDP_RX_QUEUE_CAPACITY;
  s->rx_count--;
  return d;
}

// --- checksum: RFC 768 pseudo-header + UDP header + payload ---

static u16 one_complement_checksum(const u16 *data, size_t word_count) {
  u32 acc = 0xffff;
  for (size_t i = 0; i < word_count; i++) {
    acc += ntohs(data[i]);
    if (acc > 0xffff) {
      acc -= 0xffff;
    }
  }
  return htons((u16)~acc);
}

// Zeroed first so an odd udp_len's last byte pairs with a zero pad.
#define UDP_CHECKSUM_SCRATCH_MAX                                               \
  (12 + sizeof(struct udp_header) + UDP_DATAGRAM_MAX)
static u16 udp_checksum(u32 src_ip, u32 dst_ip, const u8 *udp_packet,
                        u16 udp_len) {
  static u8 scratch[UDP_CHECKSUM_SCRATCH_MAX];
  memset(scratch, 0, sizeof(scratch));
  memcpy(scratch, &src_ip, 4);
  memcpy(scratch + 4, &dst_ip, 4);
  scratch[8] = 0;
  scratch[9] = IPV4_PROTOCOL_UDP;
  u16 len_be = htons(udp_len);
  memcpy(scratch + 10, &len_be, 2);
  memcpy(scratch + 12, udp_packet, udp_len);
  size_t word_count = (12 + (size_t)udp_len + 1) / 2;
  return one_complement_checksum((const u16 *)scratch, word_count);
}

static bool udp_checksum_valid(u32 src_ip, u32 dst_ip, const u8 *udp_packet,
                               u16 udp_len) {
  const struct udp_header *hdr = (const struct udp_header *)udp_packet;
  if (0 == hdr->checksum) {
    return true; // sender opted out - valid for IPv4 per RFC 768
  }

  static u8 zeroed[sizeof(struct udp_header) + UDP_DATAGRAM_MAX];
  memcpy(zeroed, udp_packet, udp_len);
  ((struct udp_header *)zeroed)->checksum = 0;
  u16 computed = udp_checksum(src_ip, dst_ip, zeroed, udp_len);
  if (0 == computed) {
    computed = 0xffff; // same all-ones quirk as the sending side below
  }
  return computed == hdr->checksum;
}

static void udp_settle(struct udp_socket *s) {
  u32 ready = FS_POLL_OUT | ((s->rx_count > 0) ? FS_POLL_IN : 0);
  if (!s->ready_reported || ready != s->ready) {
    s->ready = ready;
    s->ready_reported = true;
    fs_server_set_ready(s->od, ready);
  }
}

// --- receive path ---

// A receive's answer: the sender if asked for, then the datagram cut to
// `count`. `out` holds sizeof(struct net_addr) + UDP_DATAGRAM_MAX.
static size_t udp_answer(u8 *out, bool wants_sender, size_t count, u32 src_ip,
                         u16 src_port, const u8 *data, u16 len) {
  size_t used = 0;
  if (wants_sender) {
    struct net_addr from = net_addr_make(src_ip, src_port);
    memcpy(out, &from, sizeof(from));
    used = sizeof(from);
  }
  size_t n = min((size_t)len, count);
  memcpy(out + used, data, n);
  return used + n;
}

static void udp_deliver(struct udp_socket *s, u32 src_ip, u16 src_port,
                        const u8 *data, u16 len) {
  if (s->read_pending) {
    s->read_pending = false;
    u8 answer[sizeof(struct net_addr) + UDP_DATAGRAM_MAX];
    size_t n = udp_answer(answer, s->pending_wants_sender, s->pending_count,
                          src_ip, src_port, data, len);
    if (fs_server_reply(s->pending_request_id, s->pending_reply, ERROR_SUCCESS,
                        answer, n, -1)) {
      return;
    }
  }
  rx_queue_push(s, src_ip, src_port, data, len);
}

void udp_handle(u32 src_ip, u32 dst_ip, const u8 *payload, size_t len) {
  if (len < sizeof(struct udp_header)) {
    return;
  }
  const struct udp_header *hdr = (const struct udp_header *)payload;
  u16 udp_len = ntohs(hdr->length);
  if (udp_len < sizeof(*hdr) || udp_len > len ||
      udp_len > sizeof(struct udp_header) + UDP_DATAGRAM_MAX) {
    return;
  }
  if (!udp_checksum_valid(src_ip, dst_ip, payload, udp_len)) {
    LOG("dropped UDP datagram with bad checksum\n");
    return;
  }

  u16 dst_port = ntohs(hdr->dst_port);
  u16 src_port = ntohs(hdr->src_port);
  const u8 *data = payload + sizeof(*hdr);
  u16 data_len = (u16)(udp_len - sizeof(*hdr));

  for (int i = 0; i < MAX_UDP_SOCKETS; i++) {
    struct udp_socket *s = &sockets[i];
    if (!s->in_use || !s->bound || s->local_port != dst_port) {
      continue;
    }
    if (s->connected &&
        (s->remote_ip != src_ip || s->remote_port != src_port)) {
      continue;
    }
    udp_deliver(s, src_ip, src_port, data, data_len);
    return; // one socket per local port
  }
}

// --- fs_server_ops ---

err_t udp_socket_open(int flags, int *out_client, int *out_server) {
  struct udp_socket *s = NULL;
  for (int i = 0; i < MAX_UDP_SOCKETS; i++) {
    if (!sockets[i].in_use) {
      s = &sockets[i];
      break;
    }
  }
  if (!s) {
    return ERROR_EXHAUSTED;
  }

  int reader, writer;
  if (-1 == channel(&reader, &writer)) {
    return ERROR_NO_MEMORY;
  }
  memset(s, 0, sizeof(*s));
  if (!fs_server_add_client_ctx(reader, flags, s, NET_CTX_UDP)) {
    close(reader);
    close(writer);
    return ERROR_NO_MEMORY;
  }
  s->in_use = true;
  s->od = reader;
  udp_settle(s);

  *out_client = writer;
  *out_server = reader;
  return ERROR_SUCCESS;
}

void udp_close(struct udp_socket *s) {
  close(s->od);
  if (s->read_pending) {
    fs_server_reply(s->pending_request_id, s->pending_reply,
                    ERROR_CONNECTION_ABORTED, NULL, 0, -1);
  }
  s->in_use = false;
}

static err_t udp_bind(struct udp_socket *s, u32 ip, u16 port) {
  if (s->bound) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (0 != ip && netd_ip != ip) {
    return ERROR_ADDRESS_NOT_AVAILABLE;
  }
  if (0 == port) {
    port = alloc_ephemeral_port();
    if (0 == port) {
      return ERROR_ADDRESS_IN_USE;
    }
  } else if (local_port_in_use(port)) {
    return ERROR_ADDRESS_IN_USE;
  }
  s->bound = true;
  s->local_port = port;
  return ERROR_SUCCESS;
}

// Binds an unbound socket first, as sending from one has to.
static err_t udp_send(struct udp_socket *s, u32 dst_ip, u16 dst_port,
                      const u8 *payload, size_t payload_len) {
  if (payload_len > UDP_DATAGRAM_MAX) {
    return ERROR_WRITE_EXCEEDS_BOUNDS;
  }
  if (!s->bound) {
    TRY(udp_bind(s, 0, 0));
  }

  static u8 packet[sizeof(struct udp_header) + UDP_DATAGRAM_MAX];
  struct udp_header *hdr = (struct udp_header *)packet;
  hdr->src_port = htons(s->local_port);
  hdr->dst_port = htons(dst_port);
  hdr->length = htons((u16)(sizeof(*hdr) + payload_len));
  hdr->checksum = 0;
  memcpy(packet + sizeof(*hdr), payload, payload_len);
  u16 checksum =
      udp_checksum(netd_ip, dst_ip, packet, (u16)(sizeof(*hdr) + payload_len));
  // 0 on the wire means "no checksum", never a computed one.
  hdr->checksum = (0 == checksum) ? 0xffff : checksum;

  if (!ipv4_send(dst_ip, IPV4_PROTOCOL_UDP, packet,
                 (u16)(sizeof(*hdr) + payload_len))) {
    return ERROR_GENERIC_TODO;
  }
  return ERROR_SUCCESS;
}

// Parks the receive if nothing is queued. `wants_sender` is recvfrom().
static err_t udp_receive(struct udp_socket *s, bool wants_sender, void *out,
                         size_t out_max, size_t count, size_t *out_len,
                         u64 request_id, int reply) {
  err_t would_block =
      wants_sender ? ERROR_CTL_WOULD_BLOCK : ERROR_READ_WOULD_BLOCK;
  if (out_max < (wants_sender ? sizeof(struct net_addr) : 0) +
                    min(count, (size_t)UDP_DATAGRAM_MAX)) {
    return ERROR_INVALID_ARGUMENT;
  }
  const struct udp_datagram *d = rx_queue_pop(s);
  if (d) {
    *out_len = udp_answer(out, wants_sender, count, d->src_ip, d->src_port,
                          d->data, d->len);
    udp_settle(s);
    return ERROR_SUCCESS;
  }

  if (fs_server_current_oflags() & O_NONBLOCK) {
    fs_server_reply(request_id, reply, would_block, NULL, 0, -1);
    return would_block;
  }
  if (s->read_pending) {
    return ERROR_GENERIC_TODO; // one parked receive per socket
  }
  s->read_pending = true;
  s->pending_wants_sender = wants_sender;
  s->pending_request_id = request_id;
  s->pending_reply = reply;
  s->pending_count = count;
  return would_block;
}

err_t udp_read(struct udp_socket *s, void *buf, size_t count, size_t *out_len,
               u64 request_id, int reply) {
  return udp_receive(s, false, buf, count, count, out_len, request_id, reply);
}

err_t udp_write(struct udp_socket *s, const void *buf, size_t count,
                size_t *out_len) {
  if (!s->connected) {
    return ERROR_DESTINATION_REQUIRED;
  }
  TRY(udp_send(s, s->remote_ip, s->remote_port, buf, count));
  *out_len = count;
  return ERROR_SUCCESS;
}

static err_t udp_getsockopt(u32 level, u32 name, i32 *out) {
  if (NET_SOL_SOCKET != level) {
    return ERROR_NO_PROTOCOL_OPTION;
  }
  switch (name) {
  case NET_SO_ERROR:
    *out = ERROR_SUCCESS;
    return ERROR_SUCCESS;
  case NET_SO_TYPE:
    *out = NET_SOCK_DGRAM;
    return ERROR_SUCCESS;
  case NET_SO_ACCEPTCONN:
    *out = 0;
    return ERROR_SUCCESS;
  default:
    return ERROR_NO_PROTOCOL_OPTION;
  }
}

err_t udp_ctl(struct udp_socket *s, const void *in, size_t in_len, void *out,
              size_t out_max, size_t *out_len, u64 request_id, int reply) {
  struct net_ctl ctl;
  if (in_len < sizeof(ctl)) {
    return ERROR_INVALID_ARGUMENT;
  }
  memcpy(&ctl, in, sizeof(ctl));
  const u8 *payload = (const u8 *)in + sizeof(ctl);
  size_t payload_len = in_len - sizeof(ctl);
  bool takes_addr = NET_CTL_BIND == ctl.op || NET_CTL_CONNECT == ctl.op ||
                    NET_CTL_SENDTO == ctl.op;
  if (takes_addr && NET_AF_INET != ctl.addr.family) {
    return ERROR_INVALID_ARGUMENT;
  }
  u16 port = ntohs(ctl.addr.port);

  switch (ctl.op) {
  case NET_CTL_BIND:
    return udp_bind(s, ctl.addr.ip, port);
  case NET_CTL_CONNECT:
    if (s->connected) {
      return ERROR_ALREADY_CONNECTED;
    }
    if (0 == ctl.addr.ip || 0 == port) {
      return ERROR_ADDRESS_NOT_AVAILABLE;
    }
    if (!s->bound) {
      TRY(udp_bind(s, 0, 0));
    }
    s->connected = true;
    s->remote_ip = ctl.addr.ip;
    s->remote_port = port;
    return ERROR_SUCCESS;
  case NET_CTL_SENDTO:
    if (s->connected) {
      return ERROR_ALREADY_CONNECTED;
    }
    return udp_send(s, ctl.addr.ip, port, payload, payload_len);
  case NET_CTL_RECVFROM:
    return udp_receive(s, true, out, out_max, ctl.arg, out_len, request_id,
                       reply);
  case NET_CTL_GETSOCKNAME:
  case NET_CTL_GETPEERNAME: {
    struct net_addr addr;
    if (NET_CTL_GETSOCKNAME == ctl.op) {
      addr = net_addr_make(s->connected ? netd_ip : 0, s->local_port);
    } else if (s->connected) {
      addr = net_addr_make(s->remote_ip, s->remote_port);
    } else {
      return ERROR_OD_NOT_CONNECTED;
    }
    if (out_max < sizeof(addr)) {
      return ERROR_INVALID_ARGUMENT;
    }
    memcpy(out, &addr, sizeof(addr));
    *out_len = sizeof(addr);
    return ERROR_SUCCESS;
  }
  case NET_CTL_GETSOCKOPT: {
    i32 value = 0;
    if (out_max < sizeof(value)) {
      return ERROR_INVALID_ARGUMENT;
    }
    TRY(udp_getsockopt(ctl.level, ctl.name, &value));
    memcpy(out, &value, sizeof(value));
    *out_len = sizeof(value);
    return ERROR_SUCCESS;
  }
  case NET_CTL_SETSOCKOPT:
    return ERROR_NO_PROTOCOL_OPTION;
  default:
    return ERROR_INVALID_ARGUMENT;
  }
}

void udp_poll(void) {
  for (int i = 0; i < MAX_UDP_SOCKETS; i++) {
    if (sockets[i].in_use) {
      udp_settle(&sockets[i]);
    }
  }
}
