// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// No congestion control, RTT estimation or reordering: an out-of-order segment
// is dropped. Options other than a SYN's MSS are skipped.

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/netproto.h>
#include <sys/random.h>
#include <sys/uptime.h>
#include <tb/ringbuffer.h>
#include <tb/sv.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"
#include "arp.h"
#include "ethernet.h"
#include "ipv4.h"
#include "net.h"
#include "tcp.h"

#define LOG(fmt, ...) logmsg("netd", fmt, ##__VA_ARGS__)
#define LOG_TEST(fmt, ...) logmsg("netd-test", fmt, ##__VA_ARGS__)

#define TCP_FLAG_FIN (1 << 0)
#define TCP_FLAG_SYN (1 << 1)
#define TCP_FLAG_RST (1 << 2)
#define TCP_FLAG_PSH (1 << 3)
#define TCP_FLAG_ACK (1 << 4)

enum {
  TCP_STATE_CLOSED = 0,
  TCP_STATE_LISTEN,
  TCP_STATE_SYN_SENT,
  TCP_STATE_SYN_RECEIVED,
  TCP_STATE_ESTABLISHED,
  TCP_STATE_CLOSE_WAIT,
  TCP_STATE_FIN_WAIT1,
  TCP_STATE_FIN_WAIT2,
  TCP_STATE_CLOSING,
  TCP_STATE_LAST_ACK,
  TCP_STATE_TIME_WAIT,
};

struct tcp_header {
  u16 src_port;
  u16 dst_port;
  u32 seq_num;
  u32 ack_num;
  u8 data_offset; // top 4 bits: header length in 32-bit words
  u8 flags;
  u16 window_size;
  u16 checksum;
  u16 urgent_pointer;
} __attribute__((packed));

#define WINDOW_SCALE (5)
#define TCP_MAX_DEFAULT_WINDOW_RX_BUFFER_SIZE (65535)
// Payload bytes, unsent and in flight.
#define TCP_SEND_QUEUE_MAX (2 * 1024 * 1024)
// A segment's payload: the MTU less the IPv4 and TCP headers.
#define TCP_SEGMENT_LIMIT (NIC_MTU_MAX - 40)
#define TCP_SEGMENT_MAX ((int)nic_mtu - 40)
#define TCP_TSO_SEGMENT_MAX 64240
// RFC 9293: what a peer is sent when its SYN names no MSS.
#define TCP_MSS_DEFAULT 536
// A smaller MSS is raised to this: tcp_queue_data() never ends on 0.
#define TCP_MSS_MIN 64

#define TCP_RTO_INITIAL_MS 1000
#define TCP_RTO_MAX_MS 60000
#define TCP_MAX_RETRIES 8

// One unit of our sequence space: a SYN, a FIN, or a run of payload bytes.
struct tcp_segment {
  struct tcp_segment *next;
  u32 seq; // set when first sent
  u32 off;
  u32 len;
  u32 cap;
  u16 refs;          // 1 for the TCP send queue + 1 per in-flight NIC TX batch
  u8 flags;          // the header flags it is sent with
  size_t buf_offset; // offset in nic_buffer when buf_units > 0
  u32 buf_units;     // 0 when payload lives in inline_data[]
  u8 *data;
  u8 inline_data[];
};

// Every live connection is on the connections list and in quad_index[].
#define MAX_TCP_CONNECTIONS 65536
#define TCP_QUAD_BUCKETS 4096 // power of two
struct tcp_connection {
  struct tcp_connection *prev;
  struct tcp_connection *next;
  struct tcp_connection *bucket_next;

  // Whose od reads and writes this. NULL before accept() hands it out and
  // after close(), while the connection lives on.
  struct tcp_socket *sock;
  // Non-NULL while on that listener's accept queue.
  struct tcp_socket *listener;
  struct tcp_connection *accept_next;
  bool accept_ready; // the handshake is done

  int state;

  u32 remote_ip;
  u16 remote_port;
  u16 local_port;

  u32 snd_una;
  u32 snd_nxt;
  u32 snd_wnd;
  u16 mss; // the most payload one segment to this peer carries
  bool has_window_scaling;
  u8 window_scale;

  u32 rcv_nxt;
  u32 rcv_adv; // rcv_nxt plus the window we last advertised
  bool should_send_ack;

  bool rx_buffer_has_init;
  struct ringbuffer rx_buffer; // in-order payload bytes awaiting read()

  // Oldest first. send_queue up to send_head is in flight, the rest unsent.
  struct tcp_segment *send_queue;
  struct tcp_segment *send_tail;
  struct tcp_segment *send_head; // NULL once all of send_queue is sent
  u32 send_queued;               // payload bytes in send_queue
  bool fin_queued;

  bool rto_armed;
  u64 rto_deadline_ms;
  u32 rto_ms;
  u32 retries;

  // The parked read, NULL for none.
  struct fs_server_request *pending_read;

  // A write that found send_queue full, completed by tcp_flush_connection()
  // once there is room. Its bytes stay in its r->buf until then.
  struct fs_server_request *pending_write;

  u64 last_activity_ms; // of the last segment received
};
static struct tcp_connection *connections;
static u32 connection_count;
static struct tcp_connection *quad_index[TCP_QUAD_BUCKETS];

#define TCP_PARKED_ACCEPTS 8
#define TCP_BACKLOG_MAX 128

struct tcp_parked_accept {
  struct fs_server_request *r;
  u32 flags; // NET_ACCEPT_*
};

struct tcp_listen {
  u32 backlog;
  u32 queued;                  // connections queued, handshake done or not
  struct tcp_connection *head; // oldest first
  struct tcp_connection *tail;
  struct tcp_parked_accept parked[TCP_PARKED_ACCEPTS]; // oldest first
  u32 parked_count;
};

enum {
  SOCKET_NEW,
  SOCKET_LISTENING,
  SOCKET_CONNECTING,
  SOCKET_CONNECTED,
  SOCKET_DEAD, // its connection ended while the od was open
};

// One per od, and the od's libfsserver ctx. listen() and connect() each
// leave SOCKET_NEW for good: nothing returns a socket to it.
struct tcp_socket {
  struct tcp_socket *prev; // port_holders links
  struct tcp_socket *next;
  int od;
  int state;
  bool bound;
  bool holds_port; // on port_holders
  bool reuse_address;
  u32 local_ip;
  u16 local_port;
  // Why the connection ended, until one caller has been told.
  err_t pending_error;
  struct tcp_connection *con; // SOCKET_CONNECTING and SOCKET_CONNECTED
  struct tcp_listen *listen;  // SOCKET_LISTENING

  // The parked blocking connect(), NULL for none.
  struct fs_server_request *pending_connect;

  u32 ready; // the FS_POLL_* set last given to libfsserver
  bool ready_reported;
};

// Sockets holding a local port that no connection of theirs uses yet.
static struct tcp_socket *port_holders;

static void tcp_destroy_connection(struct tcp_connection *con, err_t reason);

// --- lookups ---

static u32 quad_bucket(u32 remote_ip, u16 remote_port, u16 local_port) {
  u32 h = remote_ip * 2654435761u;
  h ^= (((u32)remote_port << 16) | local_port) * 2246822519u;
  h ^= h >> 15;
  return h & (TCP_QUAD_BUCKETS - 1);
}

static struct tcp_connection *
find_connection_by_quad(u32 remote_ip, u16 remote_port, u16 local_port) {
  u32 b = quad_bucket(remote_ip, remote_port, local_port);
  for (struct tcp_connection *c = quad_index[b]; c; c = c->bucket_next) {
    if (c->remote_ip == remote_ip && c->remote_port == remote_port &&
        c->local_port == local_port) {
      return c;
    }
  }
  return NULL;
}

static struct tcp_socket *find_listener_by_port(u16 port) {
  for (struct tcp_socket *s = port_holders; s; s = s->next) {
    if (SOCKET_LISTENING == s->state && s->local_port == port) {
      return s;
    }
  }
  return NULL;
}

static bool tcp_port_held(u16 port) {
  for (struct tcp_socket *s = port_holders; s; s = s->next) {
    if (s->local_port == port) {
      return true;
    }
  }
  return false;
}

static bool tcp_port_connected(u16 port) {
  for (struct tcp_connection *c = connections; c; c = c->next) {
    if (c->local_port == port) {
      return true;
    }
  }
  return false;
}

static u16 alloc_ephemeral_tcp_port(void) {
  static u16 next = 49152;
  for (int tries = 0; tries < 16384; tries++) {
    u16 port = next;
    next = (65535 == next) ? 49152 : (u16)(next + 1);
    if (!tcp_port_held(port) && !tcp_port_connected(port)) {
      return port;
    }
  }
  return 0;
}

// --- checksum: RFC 793 pseudo-header + TCP header + payload ---

static u64 csum_add_bytes(u64 sum, const u8 *p, size_t len, bool *odd) {
  if (*odd && len > 0) {
    sum += (u64)p[0] << 8;
    p++;
    len--;
    *odd = false;
  }
  for (; len >= 8; len -= 8, p += 8) {
    u32 w0, w1;
    memcpy(&w0, p, 4);
    memcpy(&w1, p + 4, 4);
    sum += w0;
    sum += w1;
  }
  for (; len >= 4; len -= 4, p += 4) {
    u32 w;
    memcpy(&w, p, 4);
    sum += w;
  }
  if (len >= 2) {
    u16 w;
    memcpy(&w, p, 2);
    sum += w;
    p += 2;
    len -= 2;
  }
  if (1 == len) {
    sum += p[0];
    *odd = true;
  }
  return sum;
}

static u16 csum_fold(u64 sum) {
  sum = (sum & 0xffffffffu) + (sum >> 32);
  sum = (sum & 0xffffffffu) + (sum >> 32);
  sum = (sum & 0xffffu) + (sum >> 16);
  sum = (sum & 0xffffu) + (sum >> 16);
  return (u16)sum;
}

static u16 tcp_pseudo_checksum(u32 src_ip, u32 dst_ip, u16 tcp_len) {
  u64 sum = 0;
  sum += src_ip;
  sum += dst_ip;
  sum += htons((u16)IPV4_PROTOCOL_TCP);
  sum += htons(tcp_len);
  return csum_fold(sum);
}

static u16 tcp_checksum(u32 src_ip, u32 dst_ip, const u8 *segment,
                        u16 segment_len) {
  u64 sum = 0;
  sum += src_ip;
  sum += dst_ip;
  sum += htons((u16)IPV4_PROTOCOL_TCP);
  sum += htons(segment_len);
  bool odd = false;
  sum = csum_add_bytes(sum, segment, segment_len, &odd);
  return (u16)~csum_fold(sum);
}

static u16 tcp_checksum_scatter(u32 src_ip, u32 dst_ip,
                                const struct tcp_header *hdr,
                                const struct fs_buf_range *segs,
                                size_t num_segs, u16 tcp_len) {
  u64 sum = 0;
  sum += src_ip;
  sum += dst_ip;
  sum += htons((u16)IPV4_PROTOCOL_TCP);
  sum += htons(tcp_len);
  bool odd = false;
  sum = csum_add_bytes(sum, (const u8 *)hdr, sizeof(*hdr), &odd);
  for (size_t k = 0; k < num_segs; k++) {
    sum = csum_add_bytes(sum, nic_buffer.base + segs[k].buffer_offset,
                         segs[k].length, &odd);
  }
  return (u16)~csum_fold(sum);
}

// What `peer_mss` lets us send: never more than our own MTU carries.
static u16 clamp_mss(u32 peer_mss) {
  if (peer_mss > (u32)TCP_SEGMENT_MAX) {
    peer_mss = (u32)TCP_SEGMENT_MAX;
  }
  return (u16)(peer_mss < TCP_MSS_MIN ? TCP_MSS_MIN : peer_mss);
}

#define TCP_OPTION_END 0
#define TCP_OPTION_NOP 1
#define TCP_OPTION_MSS 2
#define TCP_OPTION_WINDOW_SCALE 3

static bool tcp_parse_header_options(struct tcp_connection *con, u8 flags,
                                     const u8 *segment, size_t header_len) {
  if (header_len == sizeof(struct tcp_header)) {
    return true;
  }
  struct sv buffer = sv_init(segment, header_len);
  (void)sv_take(buffer, &buffer, sizeof(struct tcp_header));
  for (; 0 != sv_length(buffer);) {
    u8 type;
    if (!sv_read(buffer, &buffer, &type, sizeof(type))) {
      return false;
    }

    if (TCP_OPTION_END == type) {
      return true;
    }
    if (TCP_OPTION_NOP == type) {
      continue;
    }
    // All other options have a length
    u8 length;
    if (!sv_read(buffer, &buffer, &length, sizeof(length))) {
      return false;
    }
    if (length < 2) {
      return false;
    }
    length -= 2;
    struct sv data = sv_take(buffer, &buffer, length);

    if (!(flags & TCP_FLAG_SYN) ||
        (TCP_STATE_LISTEN != con->state && TCP_STATE_SYN_SENT != con->state)) {
      continue;
    }
    if (TCP_OPTION_MSS == type) {
      if (2 != sv_length(data)) {
        return false;
      }
      u16 n_mss;
      if (!sv_read(data, NULL, &n_mss, sizeof(n_mss))) {
        return false;
      }
      con->mss = clamp_mss(ntohs(n_mss));
    }
    if (TCP_OPTION_WINDOW_SCALE == type) {
      if (1 != sv_length(data)) {
        return false;
      }
      u8 ws;
      if (!sv_read(data, NULL, &ws, sizeof(ws))) {
        return false;
      }
      if (ws > 14) {
        ws = 14;
      }
      con->has_window_scaling = true;
      con->window_scale = ws;
    }
  }
  return true;
}

// Sequence numbers wrap, so compare them modulo 2^32.
static bool seq_after(u32 a, u32 b) {
  return (i32)(a - b) > 0;
}

// --- sending ---

// Refreshed by tcp_poll() and tcp_ctl().
static u64 tcp_now_ms;

static size_t tcp_fill_header_options_size(struct tcp_connection *con,
                                           struct sb *buffer, u16 flags) {
  size_t r = 0;
  if ((flags & TCP_FLAG_SYN) &&
      (!(flags & TCP_FLAG_ACK) || con->has_window_scaling)) {
    u8 length = 3;

    if (buffer) {
      u8 type = TCP_OPTION_WINDOW_SCALE;
      sb_append_buffer(buffer, &type, sizeof(type));
      sb_append_buffer(buffer, &length, sizeof(length));
      u8 ws = WINDOW_SCALE;
      sb_append_buffer(buffer, &ws, sizeof(ws));
    }

    r += length;
  }

  for (; r % sizeof(u32) > 0;) {
    u8 type = TCP_OPTION_NOP;
    if (buffer) {
      sb_append_buffer(buffer, &type, sizeof(type));
    }
    r++;
  }

  return r;
}

static u32 tcp_rx_buffer_size(const struct tcp_connection *con) {
  return con->has_window_scaling ? 65536 << WINDOW_SCALE : 65536;
}

static void tcp_emit(struct tcp_connection *con, u32 seq, u8 flags,
                     const u8 *payload, u16 payload_len) {
  static u8 _packet[sizeof(struct tcp_header) + TCP_SEGMENT_LIMIT];

  struct tcp_header *hdr = (struct tcp_header *)_packet;
  memset(hdr, 0, sizeof(*hdr));
  hdr->src_port = htons(con->local_port);
  hdr->dst_port = htons(con->remote_port);
  hdr->seq_num = htonl(seq);
  if (flags & TCP_FLAG_ACK) {
    hdr->ack_num = htonl(con->rcv_nxt);
    con->should_send_ack = false;
  }
  hdr->flags = flags;

  u8 window_scale = 0;
  if (con->has_window_scaling) {
    window_scale = WINDOW_SCALE;
  }

  u16 window;
  if (flags & TCP_FLAG_SYN) {
    window = TCP_MAX_DEFAULT_WINDOW_RX_BUFFER_SIZE;
    window_scale = 0;
  } else {
    // The ring holds one byte less than it allocates.
    u32 unused = con->rx_buffer_has_init ? ringbuffer_unused(&con->rx_buffer)
                                         : tcp_rx_buffer_size(con) - 1;
    window = (u16)min(unused >> window_scale, 0xFFFF);
  }

  con->rcv_adv = con->rcv_nxt + (window << window_scale);
  hdr->window_size = htons(window);
  struct sb packet;
  sb_init_buffer(&packet, _packet + sizeof(struct tcp_header),
                 sizeof(_packet) - sizeof(struct tcp_header));

  size_t i = tcp_fill_header_options_size(con, &packet, flags);
  hdr->data_offset = (5 + i / sizeof(u32)) << 4;

  if (payload_len > 0) {
    sa_assert_check(sb_append_buffer(&packet, payload, payload_len));
  }
  hdr->checksum = 0;
  u16 checksum = tcp_checksum(netd_ip, con->remote_ip, _packet,
                              (u16)(sizeof(*hdr) + packet.length));
  hdr->checksum = (0 == checksum) ? 0xffff : checksum;

  ipv4_send(con->remote_ip, IPV4_PROTOCOL_TCP, _packet,
            (u16)(sizeof(*hdr) + packet.length));
}

static void tcp_send_ack(struct tcp_connection *con) {
  tcp_emit(con, con->snd_nxt, TCP_FLAG_ACK, NULL, 0);
}

static u32 tcp_segment_span(const struct tcp_segment *s) {
  return s->len + ((s->flags & TCP_FLAG_SYN) ? 1 : 0) +
         ((s->flags & TCP_FLAG_FIN) ? 1 : 0);
}

static bool tcp_syn_acked(const struct tcp_connection *con) {
  return !(con->send_queue && (con->send_queue->flags & TCP_FLAG_SYN));
}

static bool tcp_fin_acked(const struct tcp_connection *con) {
  return con->fin_queued && !con->send_queue;
}

static void tcp_arm_rto(struct tcp_connection *con) {
  con->rto_armed = true;
  con->rto_deadline_ms = tcp_now_ms + con->rto_ms;
}

static void tcp_segment_release(void *ptr) {
  struct tcp_segment *s = ptr;
  if (0 == --s->refs) {
    if (s->buf_units > 0) {
      ethernet_payload_free(s->buf_offset, s->buf_units);
    }
    free(s);
  }
}

static struct tcp_segment *tcp_segment_alloc(u8 flags, size_t capacity) {
  size_t buf_offset = 0;
  u32 buf_units = 0;
  struct tcp_segment *s;
  if (ethernet_payload_alloc(capacity, &buf_offset, &buf_units)) {
    s = malloc(sizeof(*s));
    if (!s) {
      ethernet_payload_free(buf_offset, buf_units);
      return NULL;
    }
    s->buf_offset = buf_offset;
    s->buf_units = buf_units;
    s->data = nic_buffer.base + buf_offset;
    size_t pool_cap = (size_t)buf_units * NIC_PAYLOAD_UNIT;
    s->cap =
        (u32)(pool_cap > TCP_TSO_SEGMENT_MAX ? TCP_TSO_SEGMENT_MAX : pool_cap);
  } else {
    s = malloc(sizeof(*s) + capacity);
    if (!s) {
      return NULL;
    }
    s->buf_offset = 0;
    s->buf_units = 0;
    s->data = s->inline_data;
    s->cap = (u32)capacity;
  }
  s->next = NULL;
  s->seq = 0;
  s->off = 0;
  s->len = 0;
  s->refs = 1;
  s->flags = flags;
  return s;
}

static struct tcp_segment *tcp_segment_append(struct tcp_connection *con,
                                              u8 flags, size_t capacity) {
  struct tcp_segment *s = tcp_segment_alloc(flags, capacity);
  if (!s) {
    return NULL;
  }
  if (con->send_tail) {
    con->send_tail->next = s;
  } else {
    con->send_queue = s;
  }
  con->send_tail = s;
  if (!con->send_head) {
    con->send_head = s;
  }
  return s;
}

static bool tcp_queue_control(struct tcp_connection *con, u8 flags) {
  if (!tcp_segment_append(con, flags, 0)) {
    LOG("tcp: no memory to queue a %s for peer port %d\n",
        (flags & TCP_FLAG_SYN) ? "SYN" : "FIN", (int)con->remote_port);
    return false;
  }
  return true;
}

static u32 tcp_queue_data(struct tcp_connection *con, const u8 *buf,
                          u32 count) {
  count = min(count, TCP_SEND_QUEUE_MAX - con->send_queued);
  bool tso = 0 != (nic_offload & NIC_OFFLOAD_TX_TSO4);
  u32 done = 0;
  while (done < count) {
    struct tcp_segment *s = con->send_tail;
    u32 max_fill = tso ? (s ? s->cap : 0) : (u32)con->mss;
    if (!con->send_head || 1 != s->refs ||
        (s->flags & (TCP_FLAG_SYN | TCP_FLAG_FIN)) ||
        s->off + s->len >= max_fill) {
      // Not con->mss: it rises at the SYN|ACK with this segment still queued.
      size_t cap = tso ? min(count - done, (u32)TCP_TSO_SEGMENT_MAX)
                       : (size_t)TCP_SEGMENT_MAX;
      s = tcp_segment_append(con, TCP_FLAG_PSH | TCP_FLAG_ACK, cap);
      if (!s) {
        break;
      }
      max_fill = tso ? s->cap : (u32)con->mss;
    }
    u32 n = min(count - done, max_fill - s->off - s->len);
    memcpy(s->data + s->off + s->len, buf + done, n);
    s->len += n;
    done += n;
    con->send_queued += n;
  }
  return done;
}

static bool tcp_segment_split(struct tcp_connection *con, struct tcp_segment *s,
                              u32 limit) {
  u32 tail_len = s->len - limit;
  struct tcp_segment *rest = tcp_segment_alloc(s->flags, tail_len);
  if (!rest) {
    return false;
  }
  rest->next = s->next;
  rest->len = tail_len;
  memcpy(rest->data, s->data + s->off + limit, tail_len);
  s->len = limit;
  s->next = rest;
  if (con->send_tail == s) {
    con->send_tail = rest;
  }
  return true;
}

// Sends at most `limit` payload bytes of send_head, splitting off the rest.
static bool tcp_send_head(struct tcp_connection *con, u32 limit) {
  struct tcp_segment *s = con->send_head;
  if (s->len > (u32)con->mss && limit > (u32)con->mss) {
    limit = (u32)con->mss;
  }
  if (s->len > limit) {
    if (!tcp_segment_split(con, s, limit)) {
      return false;
    }
  }

  s->seq = con->snd_nxt;
  u8 flags = s->flags;
  if ((flags & TCP_FLAG_PSH) && s->next && s->len == con->mss &&
      !(s->next->flags & (TCP_FLAG_SYN | TCP_FLAG_FIN))) {
    flags &= (u8)~TCP_FLAG_PSH;
  }
  tcp_emit(con, s->seq, flags, s->data + s->off, (u16)s->len);
  con->snd_nxt += tcp_segment_span(s);
  con->send_head = s->next;
  if (con->send_queue == s) {
    tcp_arm_rto(con);
  }
  return true;
}

static void tcp_ack(struct tcp_connection *con, u32 ack_num) {
  if (!seq_after(ack_num, con->snd_una)) {
    return;
  }
  con->snd_una = ack_num;
  while (con->send_queue != con->send_head) {
    struct tcp_segment *s = con->send_queue;
    u32 acked = ack_num - s->seq;
    if (acked < tcp_segment_span(s)) {
      s->seq += acked;
      s->off += acked;
      s->len -= acked;
      con->send_queued -= acked;
      break;
    }
    con->send_queue = s->next;
    if (con->send_tail == s) {
      con->send_tail = NULL;
    }
    con->send_queued -= s->len;
    tcp_segment_release(s);
  }
  con->retries = 0;
  con->rto_ms = TCP_RTO_INITIAL_MS;
  if (con->send_queue != con->send_head) {
    tcp_arm_rto(con);
  } else {
    con->rto_armed = false;
  }
}

#define TCP_SCATTER_SEGS_MAX 32

// Writes a header-only TX slot and chains payload ranges from nic_buffer behind
// it without copying the payload.
static bool tcp_send_scatter(struct tcp_connection *con, u32 wnd) {
  bool can_tso = 0 != (nic_offload & NIC_OFFLOAD_TX_TSO4);
  bool can_csum = 0 != (nic_offload & NIC_OFFLOAD_TX_CSUM);
  u32 max_payload =
      can_tso ? min(wnd, (u32)TCP_TSO_SEGMENT_MAX) : min(wnd, (u32)con->mss);
  struct tcp_segment *first = con->send_head;
  if (0 == first->len || 0 == first->buf_units ||
      (first->flags & (TCP_FLAG_SYN | TCP_FLAG_FIN))) {
    return false;
  }
  if (first->len > max_payload) {
    if (con->send_queue != con->send_head && max_payload < con->mss) {
      return false;
    }
    if (!tcp_segment_split(con, first, max_payload)) {
      return false;
    }
  }
  struct fs_buf_range segs[TCP_SCATTER_SEGS_MAX];
  void *refs[TCP_SCATTER_SEGS_MAX];
  size_t num_segs = 0;
  struct tcp_segment *last = NULL;
  u32 total = 0;
  for (struct tcp_segment *s = first; s && num_segs < TCP_SCATTER_SEGS_MAX;
       s = s->next) {
    if (0 == s->len || 0 == s->buf_units ||
        (s->flags & (TCP_FLAG_SYN | TCP_FLAG_FIN))) {
      break;
    }
    if (total + s->len > max_payload) {
      break;
    }
    segs[num_segs] = (struct fs_buf_range){
        .buffer_offset = s->buf_offset + s->off,
        .length = s->len,
    };
    refs[num_segs] = s;
    num_segs++;
    total += s->len;
    last = s;
  }
  if (0 == num_segs) {
    return false;
  }
  u8 dst_mac[6];
  if (!arp_lookup(ipv4_next_hop(con->remote_ip), dst_mac)) {
    return false;
  }

  bool is_tso = can_tso && total > con->mss;
  u16 tcp_len = (u16)(sizeof(struct tcp_header) + total);
  struct nic_pkt_hdr pkt = {
      .frame_len = (u32)(14 + 20 + tcp_len),
  };
  if (can_csum) {
    pkt.flags = NIC_PKT_F_NEEDS_CSUM;
    pkt.csum_start = 14 + 20;
    pkt.csum_offset = 16;
  }
  if (is_tso) {
    pkt.gso_type = NIC_PKT_GSO_TCPV4;
    pkt.hdr_len = 14 + 20 + sizeof(struct tcp_header);
    pkt.gso_size = con->mss;
  }

  u8 *ip = ethernet_tx_scatter(dst_mac, &pkt, 20 + sizeof(struct tcp_header),
                               segs, num_segs, refs, tcp_segment_release);
  if (!ip) {
    return false;
  }
  ipv4_write_header(ip, con->remote_ip, IPV4_PROTOCOL_TCP, tcp_len);

  struct tcp_header *hdr = (struct tcp_header *)(ip + 20);
  memset(hdr, 0, sizeof(*hdr));
  hdr->src_port = htons(con->local_port);
  hdr->dst_port = htons(con->remote_port);
  hdr->seq_num = htonl(con->snd_nxt);
  hdr->ack_num = htonl(con->rcv_nxt);
  hdr->data_offset = (u8)(5 << 4);
  u8 flags = TCP_FLAG_ACK;
  if ((last->flags & TCP_FLAG_PSH) &&
      (!last->next || last->len < con->mss ||
       (last->next->flags & (TCP_FLAG_SYN | TCP_FLAG_FIN)))) {
    flags |= TCP_FLAG_PSH;
  }
  hdr->flags = flags;
  con->should_send_ack = false;

  u8 window_scale = con->has_window_scaling ? WINDOW_SCALE : 0;
  u32 unused = con->rx_buffer_has_init ? ringbuffer_unused(&con->rx_buffer)
                                       : tcp_rx_buffer_size(con) - 1;
  u16 window = (u16)min(unused >> window_scale, 0xFFFF);
  con->rcv_adv = con->rcv_nxt + (window << window_scale);
  hdr->window_size = htons(window);
  if (can_csum) {
    hdr->checksum =
        tcp_pseudo_checksum(netd_ip, con->remote_ip, is_tso ? 0 : tcp_len);
  } else {
    hdr->checksum = tcp_checksum_scatter(netd_ip, con->remote_ip, hdr, segs,
                                         num_segs, tcp_len);
  }

  for (struct tcp_segment *s = first;; s = s->next) {
    s->refs++;
    s->seq = con->snd_nxt;
    con->snd_nxt += s->len;
    if (s == last) {
      break;
    }
  }
  con->send_head = last->next;
  if (con->send_queue == first) {
    tcp_arm_rto(con);
  }
  return true;
}

static void tcp_flush_connection(struct tcp_connection *con) {
  struct fs_server_request *w = con->pending_write;
  if (w) {
    u32 written = tcp_queue_data(con, w->buf, (u32)w->count);
    if (written > 0) {
      con->pending_write = NULL;
      w->length = written;
      fs_server_complete(w, ERROR_SUCCESS);
    }
  }
  while (con->send_head) {
    if (nic_buffer.base) {
      if (0 == ethernet_tx_available()) {
        break;
      }
    }
    struct tcp_segment *s = con->send_head;
    if (!(s->flags & TCP_FLAG_SYN) && !tcp_syn_acked(con)) {
      break;
    }
    if (s->len > 0 && s->buf_units > 0 &&
        !(s->flags & (TCP_FLAG_SYN | TCP_FLAG_FIN))) {
      i32 wnd = (i32)(con->snd_una + con->snd_wnd - con->snd_nxt);
      if (wnd <= 0) {
        if (!con->rto_armed) {
          tcp_arm_rto(con);
        }
        break;
      }
      if (tcp_send_scatter(con, (u32)wnd)) {
        continue;
      }
    }
    u32 limit = s->len;
    if (s->len > 0) {
      i32 wnd = (i32)(con->snd_una + con->snd_wnd - con->snd_nxt);
      if (wnd <= 0) {
        // Armed with nothing in flight, the timer sends a window probe.
        if (!con->rto_armed) {
          tcp_arm_rto(con);
        }
        break;
      }
      if ((u32)wnd < s->len) {
        if (con->send_queue != con->send_head) {
          break;
        }
        limit = (u32)wnd;
      }
    }
    if (!tcp_send_head(con, limit)) {
      break;
    }
  }
  if (con->should_send_ack) {
    if (!nic_buffer.base || ethernet_tx_available() > 0) {
      tcp_send_ack(con);
    }
  }
}

static const char *tcp_state_name(int state) {
  switch (state) {
  case TCP_STATE_CLOSED:
    return "CLOSED";
  case TCP_STATE_LISTEN:
    return "LISTEN";
  case TCP_STATE_SYN_SENT:
    return "SYN_SENT";
  case TCP_STATE_SYN_RECEIVED:
    return "SYN_RECEIVED";
  case TCP_STATE_ESTABLISHED:
    return "ESTABLISHED";
  case TCP_STATE_CLOSE_WAIT:
    return "CLOSE_WAIT";
  case TCP_STATE_FIN_WAIT1:
    return "FIN_WAIT1";
  case TCP_STATE_FIN_WAIT2:
    return "FIN_WAIT2";
  case TCP_STATE_CLOSING:
    return "CLOSING";
  case TCP_STATE_LAST_ACK:
    return "LAST_ACK";
  case TCP_STATE_TIME_WAIT:
    return "TIME_WAIT";
  default:
    return "???";
  }
}

// FIN_WAIT2 waits on the peer's FIN with nothing of ours in flight, so no
// retry limit ends it.
#define TCP_FIN_WAIT2_TIMEOUT_MS 5000

// False once `con` is destroyed.
static bool tcp_rto_expired(struct tcp_connection *con) {
  if (nic_buffer.base && 0 == ethernet_tx_available()) {
    return true;
  }
  if (++con->retries > TCP_MAX_RETRIES) {
    LOG("tcp connection to peer port %d in %s: nothing acknowledged after %d "
        "retransmissions - giving up\n",
        (int)con->remote_port, tcp_state_name(con->state), TCP_MAX_RETRIES);
    tcp_destroy_connection(con, ERROR_TIMEOUT);
    return false;
  }
  if (con->send_queue != con->send_head) {
    struct tcp_segment *s = con->send_queue;
    u16 rlen = (u16)min(s->len, (u32)con->mss);
    tcp_emit(con, s->seq, s->flags, s->data + s->off, rlen);
  } else if (con->send_head && tcp_syn_acked(con)) {
    tcp_send_head(con, 1); // zero-window probe
  }
  con->rto_ms = min(con->rto_ms * 2, (u32)TCP_RTO_MAX_MS);
  tcp_arm_rto(con);
  return true;
}

// The peer's FIN is in, so an empty rx_buffer is EOF.
static bool tcp_rx_ended(const struct tcp_connection *con) {
  return TCP_STATE_CLOSE_WAIT == con->state ||
         TCP_STATE_CLOSING == con->state || TCP_STATE_TIME_WAIT == con->state ||
         TCP_STATE_LAST_ACK == con->state;
}

// --- sockets ---

static struct tcp_connection *
accept_queue_first_ready(const struct tcp_listen *q) {
  for (struct tcp_connection *c = q->head; c; c = c->accept_next) {
    if (c->accept_ready) {
      return c;
    }
  }
  return NULL;
}

static void tcp_socket_settle(struct tcp_socket *sock) {
  u32 ready = 0;
  const struct tcp_connection *con = sock->con;
  switch (sock->state) {
  case SOCKET_LISTENING:
    if (accept_queue_first_ready(sock->listen)) {
      ready |= FS_POLL_IN;
    }
    break;
  case SOCKET_CONNECTED:
    if (ringbuffer_used(&con->rx_buffer) > 0 || tcp_rx_ended(con)) {
      ready |= FS_POLL_IN;
    }
    if ((TCP_STATE_ESTABLISHED == con->state ||
         TCP_STATE_CLOSE_WAIT == con->state) &&
        !con->pending_write && con->send_queued < TCP_SEND_QUEUE_MAX) {
      ready |= FS_POLL_OUT;
    }
    break;
  case SOCKET_DEAD:
    ready = FS_POLL_IN | FS_POLL_OUT | FS_POLL_HUP;
    if (ERROR_SUCCESS != sock->pending_error) {
      ready |= FS_POLL_ERR;
    }
    break;
  default:
    break;
  }
  if (!sock->ready_reported || ready != sock->ready) {
    sock->ready = ready;
    sock->ready_reported = true;
    fs_server_set_ready(sock->od, ready);
  }
}

static void port_holders_add(struct tcp_socket *sock) {
  sock->prev = NULL;
  sock->next = port_holders;
  if (port_holders) {
    port_holders->prev = sock;
  }
  port_holders = sock;
  sock->holds_port = true;
}

static void port_holders_remove(struct tcp_socket *sock) {
  if (!sock->holds_port) {
    return;
  }
  if (sock->prev) {
    sock->prev->next = sock->next;
  } else {
    port_holders = sock->next;
  }
  if (sock->next) {
    sock->next->prev = sock->prev;
  }
  sock->holds_port = false;
}

// *out_client is the end a client is to hold; the caller closes its copy
// once that is sent.
static struct tcp_socket *tcp_socket_new(int oflags, int *out_client) {
  struct tcp_socket *sock = calloc(1, sizeof(*sock));
  if (!sock) {
    return NULL;
  }
  int reader, writer;
  if (-1 == channel(&reader, &writer)) {
    free(sock);
    return NULL;
  }
  if (!fs_server_add_client_ctx(reader, oflags, sock, NET_CTX_TCP)) {
    close(reader);
    close(writer);
    free(sock);
    return NULL;
  }
  sock->od = reader;
  sock->pending_error = ERROR_SUCCESS;
  *out_client = writer;
  return sock;
}

// A socket whose client end was never delivered.
static void tcp_socket_discard(struct tcp_socket *sock) {
  fs_server_remove_client(sock->od);
  close(sock->od);
  free(sock);
}

// --- lifecycle ---
static bool connection_init_rx(struct tcp_connection *con) {
  return (con->rx_buffer_has_init =
              ringbuffer_init(&con->rx_buffer, tcp_rx_buffer_size(con)));
}

static struct tcp_connection *tcp_connection_new(u32 remote_ip, u16 remote_port,
                                                 u16 local_port) {
  if (connection_count >= MAX_TCP_CONNECTIONS) {
    return NULL;
  }
  struct tcp_connection *con = calloc(1, sizeof(*con));
  if (!con) {
    return NULL;
  }
  con->rx_buffer_has_init = false;
  randomfill(&con->snd_nxt, sizeof(con->snd_nxt));
  con->snd_una = con->snd_nxt;
  con->rto_ms = TCP_RTO_INITIAL_MS;
  con->mss = clamp_mss(TCP_MSS_DEFAULT);
  con->remote_ip = remote_ip;
  con->remote_port = remote_port;
  con->local_port = local_port;
  con->last_activity_ms = tcp_now_ms;
  con->has_window_scaling = false;
  con->window_scale = 0;

  con->next = connections;
  if (connections) {
    connections->prev = con;
  }
  connections = con;
  u32 b = quad_bucket(remote_ip, remote_port, local_port);
  con->bucket_next = quad_index[b];
  quad_index[b] = con;
  connection_count++;
  return con;
}

static void accept_queue_remove(struct tcp_connection *con) {
  struct tcp_listen *q = con->listener->listen;
  struct tcp_connection *before = NULL;
  for (struct tcp_connection *c = q->head; c != con; c = c->accept_next) {
    before = c;
  }
  if (before) {
    before->accept_next = con->accept_next;
  } else {
    q->head = con->accept_next;
  }
  if (q->tail == con) {
    q->tail = before;
  }
  q->queued--;
  con->listener = NULL;
  con->accept_next = NULL;
}

// Frees `con`: no pointer to it may be used afterwards. `reason` is told to
// one caller only: a request parked on the socket, else whoever asks next.
static void tcp_destroy_connection(struct tcp_connection *con, err_t reason) {
  struct tcp_socket *sock = con->sock;
  bool told = (ERROR_SUCCESS == reason);
  if (sock && sock->pending_connect) {
    struct fs_server_request *r = sock->pending_connect;
    sock->pending_connect = NULL;
    if (fs_server_complete(r, reason)) {
      told = true;
    }
  }
  if (con->pending_read) {
    struct fs_server_request *r = con->pending_read;
    con->pending_read = NULL;
    // EOF unless this is the caller to be told.
    err_t status = told ? ERROR_SUCCESS : reason;
    if (fs_server_complete(r, status)) {
      told = true;
    }
  }
  if (con->pending_write) {
    struct fs_server_request *r = con->pending_write;
    con->pending_write = NULL;
    err_t status = told ? ERROR_IPC_CHANNEL_CLOSED : reason;
    if (fs_server_complete(r, status)) {
      told = true;
    }
  }
  if (con->listener) {
    struct tcp_socket *listener = con->listener;
    accept_queue_remove(con);
    tcp_socket_settle(listener);
  }
  if (sock) {
    sock->con = NULL;
    sock->state = SOCKET_DEAD;
    sock->pending_error = told ? ERROR_SUCCESS : reason;
    tcp_socket_settle(sock);
  }

  ringbuffer_free(&con->rx_buffer);
  while (con->send_queue) {
    struct tcp_segment *s = con->send_queue;
    con->send_queue = s->next;
    tcp_segment_release(s);
  }

  if (con->prev) {
    con->prev->next = con->next;
  } else {
    connections = con->next;
  }
  if (con->next) {
    con->next->prev = con->prev;
  }
  struct tcp_connection **pp = &quad_index[quad_bucket(
      con->remote_ip, con->remote_port, con->local_port)];
  while (*pp != con) {
    pp = &(*pp)->bucket_next;
  }
  *pp = con->bucket_next;
  connection_count--;
  free(con);
}

// ERROR_OD_NOT_CONNECTED if `con` is in no state to send a FIN, or has.
static err_t tcp_queue_fin(struct tcp_connection *con) {
  int next;
  switch (con->state) {
  case TCP_STATE_CLOSE_WAIT:
    next = TCP_STATE_LAST_ACK;
    break;
  case TCP_STATE_ESTABLISHED:
  case TCP_STATE_SYN_RECEIVED:
    next = TCP_STATE_FIN_WAIT1;
    break;
  default:
    return ERROR_OD_NOT_CONNECTED;
  }
  // FIN must carry ACK: ack_num is only filled in with it, and peers ignore
  // a FIN whose ack_num is zero.
  if (!tcp_queue_control(con, TCP_FLAG_FIN | TCP_FLAG_ACK)) {
    return ERROR_NO_MEMORY;
  }
  con->fin_queued = true;
  con->state = next;
  return ERROR_SUCCESS;
}

// Protocol state outlives the socket: later segments find `con` by quad
// lookup.
static void tcp_graceful_close(struct tcp_connection *con) {
  // shutdown() already sent our FIN, and the peer's is still to come.
  if (con->fin_queued && TCP_STATE_TIME_WAIT != con->state) {
    return;
  }
  if (ERROR_SUCCESS != tcp_queue_fin(con)) {
    tcp_destroy_connection(con, ERROR_SUCCESS);
  }
}

// Both FINs are in and ours is acknowledged. May free `con`: an open socket
// still has rx_buffer to read, so only its close ends the connection.
static void tcp_finish(struct tcp_connection *con) {
  if (con->sock) {
    con->state = TCP_STATE_TIME_WAIT;
    return;
  }
  tcp_destroy_connection(con, ERROR_SUCCESS); // no TIME_WAIT delay
}

static void tcp_rx_eof(struct tcp_connection *con) {
  struct fs_server_request *r = con->pending_read;
  if (r) {
    con->pending_read = NULL;
    fs_server_complete(r, ERROR_SUCCESS);
  }
}

void tcp_poll(void) {
  tcp_now_ms = uptime_ms();
  struct tcp_connection *next;
  for (struct tcp_connection *con = connections; con; con = next) {
    next = con->next;
    if (TCP_STATE_FIN_WAIT2 == con->state && !con->sock &&
        tcp_now_ms - con->last_activity_ms >= TCP_FIN_WAIT2_TIMEOUT_MS) {
      LOG("tcp connection in FIN_WAIT2 for peer port %d never got the peer's "
          "FIN - reaping stale slot\n",
          (int)con->remote_port);
      tcp_destroy_connection(con, ERROR_SUCCESS);
      continue;
    }
    if (con->rto_armed && tcp_now_ms >= con->rto_deadline_ms &&
        !tcp_rto_expired(con)) {
      continue;
    }
    tcp_flush_connection(con);
    if (con->sock) {
      tcp_socket_settle(con->sock);
    }
  }
}

// --- receive-side delivery ---

// Returns how many leading bytes of `data` were taken.
static u16 tcp_deliver(struct tcp_connection *con, const u8 *data, u16 len) {
  u16 n = 0;
  struct fs_server_request *r = con->pending_read;
  if (r) {
    con->pending_read = NULL;
    u16 sent = (u16)min((size_t)len, r->count);
    net_output(r, &r->buf, data, sent);
    if (fs_server_complete(r, ERROR_SUCCESS)) {
      n = sent;
    }
  }
  n += (u16)ringbuffer_write(&con->rx_buffer, data + n, len - n);
  con->should_send_ack = true;
  return n;
}

// --- accept ---

static struct tcp_connection *tcp_accept_begin(struct tcp_socket *listener,
                                               u32 src_ip, u16 src_port,
                                               u32 seq_num) {
  struct tcp_listen *q = listener->listen;
  if (q->queued >= q->backlog) {
    return NULL; // the peer's SYN retransmission tries again
  }
  struct tcp_connection *con =
      tcp_connection_new(src_ip, src_port, listener->local_port);
  if (!con) {
    LOG("no free connection slot - dropping SYN from port %d\n", (int)src_port);
    return NULL;
  }
  // LISTEN, not SYN_RECEIVED: tcp_handle()'s switch sends the SYN|ACK.
  con->state = TCP_STATE_LISTEN;
  con->rcv_nxt = seq_num;
  con->listener = listener;
  if (q->tail) {
    q->tail->accept_next = con;
  } else {
    q->head = con;
  }
  q->tail = con;
  q->queued++;
  return con;
}

enum accept_outcome {
  ACCEPT_DELIVERED,
  // The reply was not delivered, so no client holds a socket for `con`: the
  // request is spent and `con` is still queued.
  ACCEPT_CLIENT_GONE,
  // No socket could be made. The request is unanswered and `con` is reset:
  // an accept must not fail for one connection netd could not afford.
  ACCEPT_CONNECTION_DROPPED,
};

static enum accept_outcome tcp_accept_deliver(struct tcp_connection *con,
                                              struct fs_server_request *r,
                                              u32 flags) {
  int client;
  struct tcp_socket *sock = tcp_socket_new(
      O_RDWR | ((flags & NET_ACCEPT_NONBLOCK) ? O_NONBLOCK : 0), &client);
  if (!sock) {
    LOG("tcp accept: no socket for the connection from port %d - resetting "
        "it\n",
        (int)con->remote_port);
    tcp_emit(con, con->snd_nxt, TCP_FLAG_RST | TCP_FLAG_ACK, NULL, 0);
    tcp_destroy_connection(con, ERROR_SUCCESS);
    return ACCEPT_CONNECTION_DROPPED;
  }
  fs_server_inherit_buffers(con->listener->od, sock->od);
  struct net_addr peer = net_addr_make(con->remote_ip, con->remote_port);
  r->handoff = client;
  net_output(r, &r->out, &peer, sizeof(peer));
  bool delivered = fs_server_complete(r, ERROR_SUCCESS);
  if (!delivered) {
    tcp_socket_discard(sock);
    return ACCEPT_CLIENT_GONE;
  }
  accept_queue_remove(con);
  sock->state = SOCKET_CONNECTED;
  sock->bound = true;
  sock->local_ip = netd_ip;
  sock->local_port = con->local_port;
  sock->con = con;
  con->sock = sock;
  tcp_socket_settle(sock);
  return ACCEPT_DELIVERED;
}

// Gives queued connections to parked accepts, the oldest of each first.
static void tcp_accept_drain(struct tcp_socket *listener) {
  struct tcp_listen *q = listener->listen;
  struct tcp_connection *con;
  while (q->parked_count > 0 && (con = accept_queue_first_ready(q))) {
    struct tcp_parked_accept a = q->parked[0];
    if (ACCEPT_CONNECTION_DROPPED == tcp_accept_deliver(con, a.r, a.flags)) {
      continue;
    }
    q->parked_count--;
    memmove(&q->parked[0], &q->parked[1], q->parked_count * sizeof(a));
  }
  tcp_socket_settle(listener);
}

// --- receive path proper ---

void tcp_handle(u32 src_ip, u32 dst_ip, const u8 *payload, size_t len) {
  if (len < sizeof(struct tcp_header)) {
    return;
  }
  const struct tcp_header *hdr = (const struct tcp_header *)payload;
  size_t header_len = (size_t)(hdr->data_offset >> 4) * 4;
  if (header_len < sizeof(struct tcp_header) || header_len > len) {
    return;
  }

  if (len > sizeof(struct tcp_header) + TCP_SEGMENT_LIMIT) {
    return;
  }
  if (!rx_csum_valid) {
    // Summed with the checksum field in place: TCP, unlike UDP, sends a
    // computed zero as 0x0000, and either zero must verify.
    if (0 != tcp_checksum(src_ip, dst_ip, payload, (u16)len)) {
      LOG("dropped TCP segment with bad checksum\n");
      return;
    }
  }

  u16 src_port = ntohs(hdr->src_port);
  u16 dst_port = ntohs(hdr->dst_port);
  u32 seq_num = ntohl(hdr->seq_num);
  u32 ack_num = ntohl(hdr->ack_num);
  u16 window_size = ntohs(hdr->window_size);
  u8 flags = hdr->flags;
  const u8 *tcp_payload = payload + header_len;
  u16 tcp_payload_len = (u16)(len - header_len);

  struct tcp_connection *con =
      find_connection_by_quad(src_ip, src_port, dst_port);
  if (!con && (flags & TCP_FLAG_SYN) && !(flags & TCP_FLAG_ACK)) {
    struct tcp_socket *listener = find_listener_by_port(dst_port);
    if (listener) {
      con = tcp_accept_begin(listener, src_ip, src_port, seq_num);
    }
  }
  if (!con) {
    return; // a real stack would answer with RST
  }
  if (!tcp_parse_header_options(con, flags, payload, header_len)) {
    LOG("Invalid TCP header\n");
    return;
  }

  // Any segment proves the peer alive, so a slow peer is never reaped.
  con->last_activity_ms = tcp_now_ms;

  if (flags & TCP_FLAG_RST) {
    // RFC 5961: anything looser lets a blind sender reset the connection.
    bool refused = (TCP_STATE_SYN_SENT == con->state);
    bool acceptable = refused
                          ? (flags & TCP_FLAG_ACK) && ack_num == con->snd_nxt
                          : seq_num == con->rcv_nxt;
    if (!acceptable) {
      return;
    }
    LOG("tcp connection reset by peer (port %d)\n", (int)con->local_port);
    tcp_destroy_connection(con, refused ? ERROR_CONNECTION_REFUSED
                                        : ERROR_CONNECTION_RESET);
    return;
  }

  if (TCP_STATE_LISTEN == con->state || TCP_STATE_SYN_SENT == con->state) {
    con->rcv_nxt = seq_num;
  }

  if (flags & TCP_FLAG_ACK) {
    if (seq_after(ack_num, con->snd_nxt)) {
      return; // odd ACK - drop
    }
    if (seq_after(con->snd_una, ack_num)) {
      return; // duplicate ACK - drop
    }
  }
  if (!(flags & TCP_FLAG_SYN) && seq_after(con->rcv_nxt, seq_num)) {
    u32 dup = con->rcv_nxt - seq_num;
    if (dup < tcp_payload_len ||
        (dup == tcp_payload_len && (flags & TCP_FLAG_FIN))) {
      tcp_payload += dup;
      tcp_payload_len -= (u16)dup;
      seq_num = con->rcv_nxt;
    }
  }
  if (con->rcv_nxt != seq_num) {
    // The peer resends until this ACK arrives: a duplicate means ours was lost.
    con->should_send_ack = true;
    return; // out of order - drop, no reordering support
  }

  con->snd_wnd = (flags & TCP_FLAG_SYN) ? window_size
                                        : (u32)window_size << con->window_scale;
  if (flags & TCP_FLAG_ACK) {
    tcp_ack(con, ack_num);
    if (0 == con->snd_wnd) {
      con->retries = 0; // answering window probes, so alive
    }
  }
  con->rcv_nxt += (flags & TCP_FLAG_SYN) ? 1 : 0;

  switch (con->state) {
  case TCP_STATE_LISTEN:
    if (flags & TCP_FLAG_SYN) {
      if (!tcp_queue_control(con, TCP_FLAG_SYN | TCP_FLAG_ACK)) {
        tcp_destroy_connection(con, ERROR_NO_MEMORY);
        break;
      }
      con->state = TCP_STATE_SYN_RECEIVED;
    }
    break;
  case TCP_STATE_SYN_SENT:
    if ((flags & TCP_FLAG_SYN) && tcp_syn_acked(con)) {
      if (!connection_init_rx(con)) {
        tcp_destroy_connection(con, ERROR_NO_MEMORY);
        break;
      }
      con->state = TCP_STATE_ESTABLISHED;
      tcp_send_ack(con);
      LOG_TEST("tcp connection established (port %d)\n", (int)con->remote_port);
      struct tcp_socket *sock = con->sock;
      if (sock) {
        sock->state = SOCKET_CONNECTED;
        struct fs_server_request *r = sock->pending_connect;
        if (r) {
          sock->pending_connect = NULL;
          fs_server_complete(r, ERROR_SUCCESS);
        }
      }
    }
    break;
  case TCP_STATE_SYN_RECEIVED:
    if (!tcp_syn_acked(con)) {
      break;
    }

    if (!connection_init_rx(con)) {
      tcp_destroy_connection(con, ERROR_NO_MEMORY);
      break;
    }

    con->state = TCP_STATE_ESTABLISHED;
    con->accept_ready = true;
    if (con->listener) {
      tcp_accept_drain(con->listener);
    }
    // The final handshake ACK usually carries the first request bytes.
    // FALLTHROUGH
  case TCP_STATE_ESTABLISHED:
    // Deliver payload even when FIN is set in the same segment.
    if (tcp_payload_len > 0) {
      sa_assert_check(con->rx_buffer_has_init);
      u16 taken = tcp_deliver(con, tcp_payload, tcp_payload_len);
      con->rcv_nxt += taken;
      if (taken < tcp_payload_len) {
        break; // any FIN lies past what we took
      }
    }
    if (flags & TCP_FLAG_FIN) {
      con->rcv_nxt++;
      con->state = TCP_STATE_CLOSE_WAIT;
      tcp_send_ack(con);
      // Our FIN waits for the app to close or shut down its socket.
      tcp_rx_eof(con);
    }
    break;
  case TCP_STATE_FIN_WAIT1:
  case TCP_STATE_FIN_WAIT2:
    if (con->sock) {
      if (tcp_payload_len > 0) {
        u16 taken = tcp_deliver(con, tcp_payload, tcp_payload_len);
        con->rcv_nxt += taken;
        if (taken < tcp_payload_len) {
          break;
        }
      }
    } else {
      // Nobody is left to read it: acknowledged and discarded.
      con->rcv_nxt += tcp_payload_len;
      if (tcp_payload_len > 0) {
        con->should_send_ack = true;
      }
    }
    if (flags & TCP_FLAG_FIN) {
      con->rcv_nxt++;
      tcp_send_ack(con);
      tcp_rx_eof(con);
      if (tcp_fin_acked(con)) {
        tcp_finish(con);
      } else {
        con->state = TCP_STATE_CLOSING;
      }
    } else if (tcp_fin_acked(con)) {
      con->state = TCP_STATE_FIN_WAIT2;
    }
    break;
  case TCP_STATE_CLOSING:
  case TCP_STATE_LAST_ACK:
    if (tcp_fin_acked(con)) {
      tcp_finish(con);
    }
    break;
  case TCP_STATE_CLOSE_WAIT:
  case TCP_STATE_TIME_WAIT:
  default:
    break; // nothing to respond with
  }
}

// --- fs_server_ops ---

err_t tcp_socket_open(int flags, int *out_client, int *out_server) {
  struct tcp_socket *sock = tcp_socket_new(flags, out_client);
  if (!sock) {
    return ERROR_NO_MEMORY;
  }
  tcp_socket_settle(sock);
  *out_server = sock->od;
  return ERROR_SUCCESS;
}

void tcp_close(struct tcp_socket *sock) {
  close(sock->od);
  if (sock->pending_connect) {
    fs_server_complete(sock->pending_connect, ERROR_CONNECTION_ABORTED);
    sock->pending_connect = NULL;
  }
  struct tcp_listen *q = sock->listen;
  if (q) {
    for (u32 i = 0; i < q->parked_count; i++) {
      fs_server_complete(q->parked[i].r, ERROR_CONNECTION_ABORTED);
    }
    while (q->head) {
      struct tcp_connection *con = q->head;
      q->head = con->accept_next;
      con->listener = NULL; // our od is closed: nothing left to settle
      tcp_emit(con, con->snd_nxt, TCP_FLAG_RST | TCP_FLAG_ACK, NULL, 0);
      tcp_destroy_connection(con, ERROR_SUCCESS);
    }
    free(q);
  }
  port_holders_remove(sock);
  struct tcp_connection *con = sock->con;
  if (con) {
    tcp_rx_eof(con);
    if (con->pending_write) {
      fs_server_complete(con->pending_write, ERROR_IPC_CHANNEL_CLOSED);
      con->pending_write = NULL;
    }
    con->sock = NULL;
    tcp_graceful_close(con);
  }
  free(sock);
}

// The one caller to be told why the connection ended, if nobody has been.
static err_t tcp_take_error(struct tcp_socket *sock) {
  err_t e = sock->pending_error;
  if (ERROR_SUCCESS != e) {
    sock->pending_error = ERROR_SUCCESS;
    tcp_socket_settle(sock);
  }
  return e;
}

// Where a read's bytes go when the client named no buffer of its own.
static u8 read_scratch[FS_DATA_MAX];

err_t tcp_read(struct tcp_socket *sock, struct fs_server_request *r) {
  struct tcp_connection *con = sock->con;
  if (!con) {
    if (SOCKET_DEAD != sock->state) {
      return ERROR_OD_NOT_CONNECTED;
    }
    // EOF once the reason has been told.
    return tcp_take_error(sock);
  }

  if (!r->buf) {
    r->buf = read_scratch;
  }
  u32 n = ringbuffer_read(&con->rx_buffer, r->buf, (u32)r->count);
  if (n > 0) {
    // A peer that filled our window waits for this update before sending more.
    u32 edge = con->rcv_nxt + ringbuffer_unused(&con->rx_buffer);
    if ((i32)(edge - con->rcv_adv) >=
        (i32)min(TCP_SEGMENT_MAX, ringbuffer_capacity(&con->rx_buffer) / 2)) {
      con->should_send_ack = true;
    }
    r->length = n;
    return ERROR_SUCCESS;
  }

  // EOF once the peer has FINed and rx_buffer is drained; otherwise park.
  if (tcp_rx_ended(con)) {
    return ERROR_SUCCESS;
  }

  if (fs_server_current_oflags() & O_NONBLOCK) {
    return ERROR_READ_WOULD_BLOCK;
  }
  if (con->pending_read) {
    // One parked read per connection.
    return ERROR_GENERIC_TODO;
  }
  // Delivery points r->buf at the segment again if it was our scratch.
  if (read_scratch == r->buf) {
    r->buf = NULL;
  }
  con->pending_read = r;
  return ERROR_COMPLETES_LATER;
}

err_t tcp_write(struct tcp_socket *sock, struct fs_server_request *r) {
  struct tcp_connection *con = sock->con;
  if (!con) {
    if (SOCKET_DEAD != sock->state) {
      return ERROR_OD_NOT_CONNECTED;
    }
    err_t e = tcp_take_error(sock);
    return (ERROR_SUCCESS == e) ? ERROR_IPC_CHANNEL_CLOSED : e;
  }
  // CLOSE_WAIT stays writable: the peer has stopped sending, not receiving.
  if (TCP_STATE_ESTABLISHED != con->state && TCP_STATE_SYN_SENT != con->state &&
      TCP_STATE_SYN_RECEIVED != con->state &&
      TCP_STATE_CLOSE_WAIT != con->state) {
    // Our FIN is queued or sent.
    return ERROR_IPC_CHANNEL_CLOSED;
  }

  // Only queues: tcp_poll() is the one send path.
  u32 n = tcp_queue_data(con, r->buf, (u32)r->count);
  if (0 != n || 0 == r->count) {
    r->length = n;
    return ERROR_SUCCESS;
  }
  if (fs_server_current_oflags() & O_NONBLOCK) {
    return ERROR_WRITE_WOULD_BLOCK;
  }
  if (con->pending_write) {
    // One writer at a time, as for reads.
    return ERROR_GENERIC_TODO;
  }
  con->pending_write = r;
  return ERROR_COMPLETES_LATER;
}

// --- FS_OP_CTL ---

static err_t tcp_bind(struct tcp_socket *sock, const struct net_addr *addr) {
  if (SOCKET_NEW != sock->state || sock->bound || NET_AF_INET != addr->family) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (0 != addr->ip && netd_ip != addr->ip) {
    return ERROR_ADDRESS_NOT_AVAILABLE;
  }
  u16 port = ntohs(addr->port);
  if (0 == port) {
    port = alloc_ephemeral_tcp_port();
    if (0 == port) {
      return ERROR_ADDRESS_IN_USE;
    }
  } else if (tcp_port_held(port) ||
             (!sock->reuse_address && tcp_port_connected(port))) {
    return ERROR_ADDRESS_IN_USE;
  }
  sock->bound = true;
  sock->local_ip = addr->ip;
  sock->local_port = port;
  port_holders_add(sock);
  return ERROR_SUCCESS;
}

static err_t tcp_listen(struct tcp_socket *sock, u32 backlog) {
  backlog = min(max(backlog, 1u), (u32)TCP_BACKLOG_MAX);
  if (SOCKET_LISTENING == sock->state) {
    sock->listen->backlog = backlog;
    return ERROR_SUCCESS;
  }
  if (SOCKET_NEW != sock->state) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct tcp_listen *q = calloc(1, sizeof(*q));
  if (!q) {
    return ERROR_NO_MEMORY;
  }
  if (!sock->bound) {
    struct net_addr any = {.family = NET_AF_INET};
    err_t e;
    if (ERROR_SUCCESS != (e = tcp_bind(sock, &any))) {
      free(q);
      return e;
    }
  }
  q->backlog = backlog;
  sock->listen = q;
  sock->state = SOCKET_LISTENING;
  tcp_socket_settle(sock);
  return ERROR_SUCCESS;
}

// Sends the SYN. ERROR_SUCCESS once the socket is connecting.
static err_t tcp_connect_start(struct tcp_socket *sock,
                               const struct net_addr *addr) {
  switch (sock->state) {
  case SOCKET_NEW:
    break;
  case SOCKET_CONNECTING:
    return ERROR_ALREADY_IN_PROGRESS;
  case SOCKET_CONNECTED:
    return ERROR_ALREADY_CONNECTED;
  case SOCKET_DEAD: {
    // A second connect() is one of the ways to ask how the first one went.
    err_t e = tcp_take_error(sock);
    return (ERROR_SUCCESS == e) ? ERROR_INVALID_ARGUMENT : e;
  }
  default:
    return ERROR_INVALID_ARGUMENT;
  }
  if (NET_AF_INET != addr->family) {
    return ERROR_INVALID_ARGUMENT;
  }
  u16 port = ntohs(addr->port);
  if (0 == addr->ip || 0 == port) {
    return ERROR_ADDRESS_NOT_AVAILABLE;
  }

  u16 local_port = sock->local_port;
  if (sock->bound) {
    if (find_connection_by_quad(addr->ip, port, local_port)) {
      return ERROR_ADDRESS_IN_USE;
    }
  } else {
    local_port = alloc_ephemeral_tcp_port();
    if (0 == local_port) {
      return ERROR_ADDRESS_IN_USE;
    }
  }
  struct tcp_connection *con = tcp_connection_new(addr->ip, port, local_port);
  if (!con) {
    return ERROR_NO_MEMORY;
  }
  if (!tcp_queue_control(con, TCP_FLAG_SYN)) {
    tcp_destroy_connection(con, ERROR_SUCCESS);
    return ERROR_NO_MEMORY;
  }
  con->state = TCP_STATE_SYN_SENT;
  con->sock = sock;
  port_holders_remove(sock);
  sock->bound = true;
  sock->local_ip = netd_ip;
  sock->local_port = local_port;
  sock->con = con;
  sock->state = SOCKET_CONNECTING;
  return ERROR_SUCCESS;
}

static err_t tcp_connect(struct tcp_socket *sock, const struct net_addr *addr,
                         struct fs_server_request *r) {
  err_t e = tcp_connect_start(sock, addr);
  if (ERROR_SUCCESS != e) {
    return e;
  }
  if (fs_server_current_oflags() & O_NONBLOCK) {
    return ERROR_IN_PROGRESS;
  }
  sock->pending_connect = r;
  return ERROR_COMPLETES_LATER;
}

// tcp_accept_deliver() answers `r` itself, during this call or later.
static err_t tcp_accept(struct tcp_socket *sock, u32 flags,
                        struct fs_server_request *r) {
  if (SOCKET_LISTENING != sock->state) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct tcp_listen *q = sock->listen;
  struct tcp_connection *con;
  while ((con = accept_queue_first_ready(q))) {
    if (ACCEPT_CONNECTION_DROPPED != tcp_accept_deliver(con, r, flags)) {
      tcp_socket_settle(sock);
      return ERROR_COMPLETES_LATER;
    }
  }
  if (fs_server_current_oflags() & O_NONBLOCK) {
    return ERROR_CTL_WOULD_BLOCK;
  }
  if (q->parked_count >= TCP_PARKED_ACCEPTS) {
    return ERROR_EXHAUSTED;
  }
  q->parked[q->parked_count++] =
      (struct tcp_parked_accept){.r = r, .flags = flags};
  return ERROR_COMPLETES_LATER;
}

static err_t tcp_shutdown(struct tcp_socket *sock, u32 how) {
  struct tcp_connection *con = sock->con;
  if (SOCKET_CONNECTED != sock->state) {
    return ERROR_OD_NOT_CONNECTED;
  }
  if (NET_SHUT_RD == how) {
    return ERROR_SUCCESS;
  }
  if (NET_SHUT_WR != how && NET_SHUT_RDWR != how) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (con->fin_queued) {
    return ERROR_SUCCESS;
  }
  if (con->pending_write) {
    fs_server_complete(con->pending_write, ERROR_IPC_CHANNEL_CLOSED);
    con->pending_write = NULL;
  }
  return tcp_queue_fin(con);
}

static err_t tcp_getsockopt(struct tcp_socket *sock, u32 level, u32 name,
                            i32 *out) {
  if (NET_SOL_SOCKET == level) {
    switch (name) {
    case NET_SO_ERROR:
      *out = tcp_take_error(sock);
      return ERROR_SUCCESS;
    case NET_SO_TYPE:
      *out = NET_SOCK_STREAM;
      return ERROR_SUCCESS;
    case NET_SO_ACCEPTCONN:
      *out = (SOCKET_LISTENING == sock->state);
      return ERROR_SUCCESS;
    case NET_SO_REUSEADDR:
      *out = sock->reuse_address;
      return ERROR_SUCCESS;
    default:
      break;
    }
  }
  if (NET_IPPROTO_TCP == level && NET_TCP_NODELAY == name) {
    *out = 1;
    return ERROR_SUCCESS;
  }
  return ERROR_NO_PROTOCOL_OPTION;
}

static err_t tcp_setsockopt(struct tcp_socket *sock, u32 level, u32 name,
                            i32 value) {
  if (NET_SOL_SOCKET == level && NET_SO_REUSEADDR == name) {
    sock->reuse_address = (0 != value);
    return ERROR_SUCCESS;
  }
  // Nothing is ever held back to coalesce, whichever way this is set.
  if (NET_IPPROTO_TCP == level && NET_TCP_NODELAY == name) {
    return ERROR_SUCCESS;
  }
  return ERROR_NO_PROTOCOL_OPTION;
}

// NET_CTL_GETSOCKNAME and NET_CTL_GETPEERNAME.
// Static: the answer is sent after this returns.
static err_t tcp_name(struct tcp_socket *sock, u32 op,
                      struct fs_server_request *r) {
  static struct net_addr addr;
  if (NET_CTL_GETSOCKNAME == op) {
    addr = net_addr_make(sock->local_ip, sock->local_port);
  } else if (SOCKET_CONNECTED == sock->state) {
    addr = net_addr_make(sock->con->remote_ip, sock->con->remote_port);
  } else {
    return ERROR_OD_NOT_CONNECTED;
  }
  net_output(r, &r->out, &addr, sizeof(addr));
  return ERROR_SUCCESS;
}

err_t tcp_ctl(struct tcp_socket *sock, struct fs_server_request *r) {
  struct net_ctl ctl;
  if (r->count < sizeof(ctl)) {
    return ERROR_INVALID_ARGUMENT;
  }
  memcpy(&ctl, r->buf, sizeof(ctl));
  const u8 *payload = (const u8 *)r->buf + sizeof(ctl);
  size_t payload_len = r->count - sizeof(ctl);
  tcp_now_ms = uptime_ms();

  switch (ctl.op) {
  case NET_CTL_BIND:
    return tcp_bind(sock, &ctl.addr);
  case NET_CTL_LISTEN:
    return tcp_listen(sock, ctl.arg);
  case NET_CTL_CONNECT:
    return tcp_connect(sock, &ctl.addr, r);
  case NET_CTL_ACCEPT:
    return tcp_accept(sock, ctl.arg, r);
  case NET_CTL_GETSOCKNAME:
  case NET_CTL_GETPEERNAME:
    return tcp_name(sock, ctl.op, r);
  case NET_CTL_GETSOCKOPT: {
    // Static: the answer is sent after this returns.
    static i32 value;
    value = 0;
    err_t e = tcp_getsockopt(sock, ctl.level, ctl.name, &value);
    if (ERROR_SUCCESS != e) {
      return e;
    }
    net_output(r, &r->out, &value, sizeof(value));
    return ERROR_SUCCESS;
  }
  case NET_CTL_SETSOCKOPT: {
    i32 value;
    if (payload_len < sizeof(value)) {
      return ERROR_INVALID_ARGUMENT;
    }
    memcpy(&value, payload, sizeof(value));
    return tcp_setsockopt(sock, ctl.level, ctl.name, value);
  }
  case NET_CTL_SHUTDOWN:
    return tcp_shutdown(sock, ctl.arg);
  // A stream has its one peer, and no datagram to address.
  case NET_CTL_SENDTO:
  case NET_CTL_RECVFROM:
    return ERROR_ALREADY_CONNECTED;
  default:
    return ERROR_INVALID_ARGUMENT;
  }
}
