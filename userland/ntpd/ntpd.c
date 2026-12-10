// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <mount_table.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uptime.h>
#include <unistd.h>

#define LOG(fmt, ...) logmsg("ntpd", fmt, ##__VA_ARGS__)

typedef __int128 i128;
typedef unsigned __int128 u128;

// seconds between 1900-01-01 and 1970-01-01
static const i128 ntp_unix_delta_secs = 2208988800;

static inline uint64_t ntohll(uint64_t x) {
  return __builtin_bswap64(x);
}

static i128 ntp_to_ns(u64 ntp) {
  i128 _secs = ((u128)ntp >> 32);
  if (_secs < ntp_unix_delta_secs) {
    return 0;
  }
  i128 secs = _secs - ntp_unix_delta_secs;
  i128 frac = ((i128)ntp & 0xFFFFFFFF);

  i128 sec_ns = secs * 1000000000;

  i128 frac_ns = (frac * 1000000000) >> 32;

  return sec_ns + frac_ns;
}

struct ntp_packet {
  struct ntp_header {
    u8 li_vn_mode;
    u8 stratum;
    u8 poll;
    u8 precision;
  } __attribute__((packed)) header;
  u32 root_delay;
  u32 root_dispersion;
  u32 reference_id;
  u64 reference_timestamp;
  u64 origin_timestamp;
  u64 recieve_timestamp;
  u64 transmit_timestamp;
} __attribute__((packed));

#define NTP_MODE_CLIENT 3
#define NTP_MODE_SERVER 4
// Leap indicator value meaning the server's clock is not synchronized.
#define NTP_LI_UNSYNCHRONIZED 3
#define NTP_STRATUM_MAX 15

#define NS_PER_SEC 1000000000

i128 timespec_to_ns(struct timespec ts) {
  return (i128)ts.tv_sec * NS_PER_SEC + ts.tv_nsec;
}

struct ntp_query {
  char *domain;
  char *port;

  // set by ntp_send
  struct sockaddr_in addr;
  u64 id;
  struct timespec time;
  bool answered;
};

// How long ntp_pump() waits for replies after the last query is sent.
#define NTP_REPLY_TIMEOUT_MS 5000

#define MAX_QUERIES 16
struct ntp_query queries[MAX_QUERIES];
size_t queries_count = 0;

bool ntp_send(int s, struct ntp_query *q) {
  struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM};
  struct addrinfo *r;

  if (0 != getaddrinfo(q->domain, q->port, &hints, &r)) {
    return false;
  }
  if (r->ai_addrlen != sizeof(q->addr)) {
    LOG("%s: address of size %u is not IPv4\n", q->domain,
        (unsigned)r->ai_addrlen);
    freeaddrinfo(r);
    return false;
  }
  memcpy(&q->addr, r->ai_addr, sizeof(q->addr));
  freeaddrinfo(r);

  struct ntp_packet packet;
  packet.header.li_vn_mode = (0 << 6) | (4 << 3) | NTP_MODE_CLIENT;
  packet.header.stratum = 0;
  packet.header.poll = 0;
  packet.header.precision = 0;
  packet.root_delay = 0;
  packet.root_dispersion = 0;
  packet.reference_id = 0;

  packet.reference_timestamp = 0;

  packet.origin_timestamp = 0;
  packet.recieve_timestamp = 0;
  packet.transmit_timestamp = 0;

  randomfill(&packet.transmit_timestamp, sizeof(packet.transmit_timestamp));
  q->id = packet.transmit_timestamp;

  errno = 0;
  ssize_t sent = sendto(s, &packet, sizeof(packet), 0,
                        (struct sockaddr *)&q->addr, sizeof(q->addr));
  if (-1 == sent) {
    return false;
  }

  clock_gettime(CLOCK_REALTIME, &q->time);
  q->answered = false;

  return true;
}

bool ns_to_timespec(i128 ns, struct timespec *out) {
  i128 sec = ns / NS_PER_SEC;
  i128 nsec = ns % NS_PER_SEC;

  if (nsec < 0) {
    sec -= 1;
    nsec += NS_PER_SEC;
  }

  if ((i128)(time_t)sec != sec) {
    return false;
  }

  out->tv_sec = (time_t)sec;
  out->tv_nsec = (long)nsec;
  return true;
}

// `ns` as signed seconds, e.g. "-0.014796503". `ns` fits in a timespec.
static void format_seconds(i128 ns, char *buf, size_t size) {
  const char *sign = ns < 0 ? "-" : "+";
  i128 magnitude = ns < 0 ? -ns : ns;
  snprintf(buf, size, "%s%lld.%09lld", sign,
           (long long)(magnitude / NS_PER_SEC),
           (long long)(magnitude % NS_PER_SEC));
}

// Whether a server's reply can be used to set the clock.
static bool ntp_reply_usable(struct ntp_query *q, struct ntp_packet *p) {
  u8 li = p->header.li_vn_mode >> 6;
  u8 mode = p->header.li_vn_mode & 7;
  if (NTP_MODE_SERVER != mode) {
    LOG("%s: reply has mode %u\n", q->domain, mode);
    return false;
  }
  if (0 == p->header.stratum) {
    LOG("%s: kiss-o'-death %.4s\n", q->domain, (char *)&p->reference_id);
    return false;
  }
  if (p->header.stratum > NTP_STRATUM_MAX) {
    LOG("%s: reply has stratum %u\n", q->domain, p->header.stratum);
    return false;
  }
  if (NTP_LI_UNSYNCHRONIZED == li) {
    LOG("%s: server is not synchronized\n", q->domain);
    return false;
  }
  if (0 == p->transmit_timestamp) {
    LOG("%s: reply has no transmit timestamp\n", q->domain);
    return false;
  }
  return true;
}

// Sorts `v` and returns its median. `n` is at least 1.
static i128 median(i128 *v, size_t n) {
  for (size_t i = 1; i < n; i++) {
    i128 x = v[i];
    size_t j = i;
    while (j > 0 && v[j - 1] > x) {
      v[j] = v[j - 1];
      j--;
    }
    v[j] = x;
  }
  if (1 == n % 2) {
    return v[n / 2];
  }
  return (v[n / 2 - 1] + v[n / 2]) / 2;
}

void ntp_pump(int s, int adjtime_od) {
  struct {
    char *domain;
    char *port;
  } ntp_servers[] = {
      {"0.pool.ntp.org", "123"},
      {"1.pool.ntp.org", "123"},
      {"2.pool.ntp.org", "123"},
      {"3.pool.ntp.org", "123"},
  };

  for (size_t i = 0; i < sizeof(ntp_servers) / sizeof(ntp_servers[0]); i++) {
    if (queries_count >= MAX_QUERIES) {
      break;
    }
    struct ntp_query *q = &queries[queries_count];
    q->domain = ntp_servers[i].domain;
    q->port = ntp_servers[i].port;
    if (ntp_send(s, q)) {
      queries_count++;
    }
  }

  i128 offsets[MAX_QUERIES];
  size_t offsets_count = 0;
  size_t answered = 0;
  u64 deadline = uptime_ms() + NTP_REPLY_TIMEOUT_MS;
  while (answered < queries_count) {
    u64 now = uptime_ms();
    if (now >= deadline) {
      break;
    }

    struct ntp_packet packet;

    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    size_t received;
    err_t e = sa_recvfrom(s, &packet, sizeof(packet), (struct sockaddr *)&addr,
                          &len, deadline - now, &received);
    if (ERROR_TIMEOUT == e) {
      break;
    }
    if (ERROR_SUCCESS != e) {
      LOG("sa_recvfrom: %s\n", error_name(e));
      break;
    }

    struct timespec time;
    clock_gettime(CLOCK_REALTIME, &time);
    i128 t4 = timespec_to_ns(time);

    if (received < sizeof(packet)) {
      continue;
    }

    struct ntp_query *q = NULL;
    for (size_t j = 0; j < queries_count; j++) {
      if (queries[j].id == packet.origin_timestamp) {
        q = &queries[j];
        break;
      }
    }
    if (!q) {
      continue;
    }
    if (addr.sin_addr.s_addr != q->addr.sin_addr.s_addr) {
      continue;
    }
    if (addr.sin_port != q->addr.sin_port) {
      continue;
    }
    if (q->answered) {
      continue;
    }
    q->answered = true;
    answered++;

    if (!ntp_reply_usable(q, &packet)) {
      continue;
    }

    i128 t1 = timespec_to_ns(q->time);
    i128 t2 = ntp_to_ns(ntohll(packet.recieve_timestamp));
    i128 t3 = ntp_to_ns(ntohll(packet.transmit_timestamp));
    i128 offset = ((t2 - t1) + (t3 - t4)) / 2;

    struct timespec offset_time;
    if (!ns_to_timespec(offset, &offset_time)) {
      LOG("%s: offset does not fit in a timespec\n", q->domain);
      continue;
    }

    char offset_str[64];
    format_seconds(offset, offset_str, sizeof(offset_str));
    LOG("Server: %s:%s Offset: %s s\n", q->domain, q->port, offset_str);

    offsets[offsets_count] = offset;
    offsets_count++;
  }
  if (answered < queries_count) {
    LOG("%zu of %zu servers did not answer\n", queries_count - answered,
        queries_count);
  }
  queries_count = 0;

  if (0 == offsets_count) {
    return;
  }

  i128 offset = median(offsets, offsets_count);
  struct timespec offset_time;
  // Lies between two offsets that each fit.
  bool fits = ns_to_timespec(offset, &offset_time);
  sa_assert_check(fits);

  char offset_str[64];
  format_seconds(offset, offset_str, sizeof(offset_str));
  LOG("Median of %zu servers: %s s\n", offsets_count, offset_str);
  sa_adjtime(adjtime_od, &offset_time);
}

int main(int argc, char **argv) {
  if (argc < 2) {
    LOG("usage: ntpd <adjtime-capability-path>\n");
    return 1;
  }

  int adjtime_od;
  if (-1 == mount_table_resolve(argv[1], &adjtime_od, NULL)) {
    LOG("'%s' not in our mount table\n", argv[1]);
    return 1;
  }

  struct sandbox sandbox;
  sandbox_init_base(&sandbox);
  sandbox_keep_od(&sandbox, 1);
  sandbox_keep_od(&sandbox, 2);
  sandbox_keep_od(&sandbox, adjtime_od);
  sandbox_bind(&sandbox, "/ipc/clock", "/ipc/clock", O_RDONLY);
  sandbox_bind(&sandbox, "/ipc/net", "/ipc/net", O_RDWR);
  sandbox_enter(&sandbox);

  int ntp_socket = socket(AF_INET, SOCK_DGRAM, 0);
  if (-1 == ntp_socket) {
    perror("socket");
    return 1;
  }

  for (;;) {
    // First, so that short boots do not query the NTP servers.
    msleep(128000);
    ntp_pump(ntp_socket, adjtime_od);
  }

  return 0;
}
