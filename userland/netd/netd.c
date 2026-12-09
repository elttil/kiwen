// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// netd parses wire bytes, so it holds only the channel NICs announce on and
// the one it serves.
#include <async_fs.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/nicproto.h>
#include <sys/uptime.h>
#include <syscalls.h>
#include <typedefs.h>
#include <unistd.h>

#include <sys/fsproto.h>

#include "../libfsserver/fsserver.h"
#include "arp.h"
#include "ethernet.h"
#include "ipv4.h"
#include "net.h"
#include "tcp.h"
#include "udp.h"

#define LOG(fmt, ...) logmsg("netd", fmt, ##__VA_ARGS__)

// Per-hop wall-clock tracing; off by default, this is netd's hottest path.
#define NETD_HOP_LOGGING 0

#define NETD_MALLOC_STATS_LOGGING 0

// A line every 50 received frames; each costs a serial write.
#define NETD_HEARTBEAT_LOGGING 0

#define FRAME_MAX 9216
_Static_assert(FRAME_MAX >= NIC_MTU_MAX + 14, "a whole frame");

// SLIRP's fixed defaults for QEMU's "-netdev user"; there is no DHCP client.
int nic = -1;
u8 nic_mac[6];
u32 nic_mtu = 1500;
size_t nic_slot_bytes = 2048;
u32 netd_ip = IPV4(10, 0, 2, 15);
u32 netd_gateway = IPV4(10, 0, 2, 2);
u32 netd_netmask = IPV4(255, 255, 255, 0);

u64 nic_buffer;
u8 *nic_buffer_base;

#define NIC_BUFFER_BYTES                                                       \
  ((size_t)(NIC_RX_SLOTS + NIC_TX_SLOTS) * nic_slot_bytes)

// A NIC that does not answer is taken to carry 1500. False for one that
// carries less than every IPv4 host has to accept.
static bool nic_mtu_get(void) {
  struct nic_ctl request = {.op = NIC_CTL_MTU};
  u32 mtu = 0;
  size_t length = 0;
  err_t e = fs_control_once(nic, &request, sizeof(request), &mtu, sizeof(mtu),
                            &length);
  if (ERROR_SUCCESS != e || sizeof(mtu) != length) {
    LOG("NIC reported no MTU: %s (%d), using %u\n", error_name(e), e, nic_mtu);
    return true;
  }
  if (mtu < 576) {
    LOG("NIC MTU %u is below the 576 that IPv4 needs\n", mtu);
    return false;
  }
  nic_mtu = mtu > NIC_MTU_MAX ? NIC_MTU_MAX : mtu;
  nic_slot_bytes = ((size_t)nic_mtu + 14 + 1023) & ~(size_t)1023;
  LOG("NIC MTU: %u\n", nic_mtu);
  return true;
}

static void nic_buffer_get(void) {
  err_t e;
  int allocator;
  if (ERROR_SUCCESS !=
      (e = sa_alloc_mint(sa_default_allocator(), ALLOC_TIER_BEST_EFFORT,
                         2 * NIC_BUFFER_BYTES, NIC_BUFFER_BYTES / 4096 + 16,
                         &allocator))) {
    LOG("minting the NIC buffer's allocator failed: %s (%d)\n", error_name(e),
        e);
    return;
  }
  u64 buffer;
  int memory;
  e = fs_get_buf_once(nic, allocator, NIC_BUFFER_BYTES, &buffer, &memory);
  close(allocator);
  if (ERROR_SUCCESS != e) {
    LOG("NIC gave no buffer: %s (%d)\n", error_name(e), e);
    return;
  }
  void *base;
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, NIC_BUFFER_BYTES,
                                    PROT_READ | PROT_WRITE, MAP_SHARED, memory,
                                    0, &base))) {
    LOG("mapping the NIC buffer failed: %s (%d)\n", error_name(e), e);
    close(memory);
    return;
  }
  nic_buffer = buffer;
  nic_buffer_base = base;
  LOG("sharing a %lu KiB buffer with the NIC\n",
      (unsigned long)(NIC_BUFFER_BYTES / 1024));
}

static u64 nic_read_request_id;

// The outstanding NIC read's reply od, until its watch lands; -1 if none.
// netd_poll() retries the watch: one dropped watch stops the pump for good.
static int nic_pending_watch = -1;

static void nic_on_frame_ready(int od);

static void arm_nic_watch(void) {
  if (-1 == nic_pending_watch) {
    return;
  }
  if (fs_server_watch_od(nic_pending_watch, nic_on_frame_ready)) {
    nic_pending_watch = -1;
  }
}

// False once the NIC has answered that it has no FS_OP_READV_BUF: one frame
// a read from then on.
static bool nic_reads_many = true;

static void arm_nic_read(void) {
  u64 request_id;
  if (nic_buffer_base) {
    static struct fs_buf_entry slots[NIC_RX_SLOTS];
    for (size_t i = 0; i < NIC_RX_SLOTS; i++) {
      slots[i] = (struct fs_buf_entry){.handle = nic_buffer,
                                       .buffer_offset = i * nic_slot_bytes,
                                       .length = nic_slot_bytes};
    }
    err_t e;
    if (ERROR_SUCCESS !=
        (e = preadv_buf_async(nic, slots, nic_reads_many ? NIC_RX_SLOTS : 1, 0,
                              &request_id))) {
      LOG("preadv_buf_async(nic) failed: %s (%d)\n", error_name(e), e);
      return;
    }
  } else if (-1 == pread_async(nic, FRAME_MAX, 0, &request_id)) {
    LOG("pread_async(nic) failed: %s (errno %d)\n", strerror(errno), errno);
    return;
  }
  nic_read_request_id = request_id;
  int pending = async_fs_pending_od(request_id);
  if (-1 == pending) {
    LOG("async_fs_pending_od failed right after read_async\n");
    return;
  }
  nic_pending_watch = pending;
  arm_nic_watch();
}

static void nic_on_frame_ready(int od) {
  (void)od;
  static u8 frame[FRAME_MAX];
  static u32 frames_seen = 0;
  frames_seen++;
  if (0 == frames_seen % 50) {
    if (NETD_HEARTBEAT_LOGGING) {
      LOG("nic_on_frame_ready: heartbeat #%u\n", frames_seen);
    }
#if NETD_MALLOC_STATS_LOGGING
    size_t su, sc, lm, lu;
    malloc_debug_stats(&su, &sc, &lm, &lu);
    LOG("malloc stats: slab_used=%lu slab_capacity=%lu "
       "large_total_mapped=%lu large_total_unmapped=%lu\n",
       (unsigned long)su, (unsigned long)sc, (unsigned long)lm,
       (unsigned long)lu);
#endif // NETD_MALLOC_STATS_LOGGING
  }
  if (nic_buffer_base) {
    u32 lengths[NIC_RX_SLOTS];
    size_t count = 0;
    err_t e = preadv_buf_result(nic_read_request_id, lengths, NIC_RX_SLOTS,
                                &count);
    if (ERROR_OPERATION_NOT_SUPPORTED == e && nic_reads_many) {
      nic_reads_many = false;
    }
    for (size_t i = 0; ERROR_SUCCESS == e && i < count; i++) {
      if (0 == lengths[i] || lengths[i] > sizeof(frame)) {
        continue;
      }
      // Parsed from a private copy: the NIC can rewrite the slot at any time.
      memcpy(frame, nic_buffer_base + i * nic_slot_bytes, lengths[i]);
      ethernet_handle_frame(frame, lengths[i]);
    }
  } else {
    ssize_t n = pread_result(nic_read_request_id, frame, sizeof(frame));
    if (n > 0) {
#if NETD_HOP_LOGGING
      LOG("HOP netd<-rtl8139d: t=%lu len=%ld\n", (unsigned long)uptime_ms(),
         (long)n);
#endif
      ethernet_handle_frame(frame, (size_t)n);
    }
  }
  arm_nic_read();
}

// fs_server_watch_od() needs fs_server_run()'s kpoll od, so the pump starts
// from its poll callback.
static bool nic_pump_started = false;

// A second read on nic starves while the pump runs: it claims every frame.
bool nic_pump_is_active(void) { return nic_pump_started; }

static void netd_poll(void) {
  if (!nic_pump_started) {
    nic_pump_started = true;
    arm_nic_read();
  }
  arm_nic_watch();
  tcp_poll();
  udp_poll();
  ethernet_flush();
}

// Owns no socket: netd_read()/netd_write() refuse it, netd_close() closes it.
static err_t netd_open_root(int *out_client, int *out_server) {
  int reader, writer;
  if (-1 == channel(&reader, &writer)) {
    return ERROR_NO_MEMORY;
  }
  // Registered here, not by the dispatch loop, which would leave it without
  // a scope to resolve paths under.
  if (!fs_server_add_client_under(reader, "", O_RDWR)) {
    LOG("fs_server_add_client_under('') failed\n");
  }
  *out_client = writer;
  *out_server = reader;
  return ERROR_SUCCESS;
}

// Each open of "tcp" or "udp" is a new socket: netd's only two names.
static err_t netd_open(int connection, const char *path, int flags,
                       int *out_client, int *out_server, u64 request_id,
                       int reply) {
  (void)connection;
  (void)request_id;
  (void)reply;
  int type;
  (void)fs_server_current_ctx(&type);
  if (0 != type) {
    return ERROR_NOT_A_DIRECTORY;
  }
  if ('\0' == path[0]) {
    return netd_open_root(out_client, out_server);
  }
  if (0 == strcmp(path, "tcp")) {
    return tcp_socket_open(flags, out_client, out_server);
  }
  if (0 == strcmp(path, "udp")) {
    return udp_socket_open(flags, out_client, out_server);
  }
  return ERROR_NO_FILE;
}

static err_t netd_read(int connection, void *buf, size_t count, size_t offset,
                       size_t *out_len, u64 request_id, int reply) {
  (void)connection;
  (void)offset;
  int type;
  void *ctx = fs_server_current_ctx(&type);
  switch (type) {
  case NET_CTX_TCP:
    return tcp_read(ctx, buf, count, out_len, request_id, reply);
  case NET_CTX_UDP:
    return udp_read(ctx, buf, count, out_len, request_id, reply);
  default:
    return ERROR_INVALID_OD;
  }
}

static err_t netd_write(int connection, const void *buf, size_t count,
                        size_t offset, size_t *out_len, u64 request_id,
                        int reply) {
  (void)connection;
  (void)offset;
  int type;
  void *ctx = fs_server_current_ctx(&type);
  switch (type) {
  case NET_CTX_TCP:
    return tcp_write(ctx, buf, count, out_len, request_id, reply);
  case NET_CTX_UDP:
    return udp_write(ctx, buf, count, out_len);
  default:
    return ERROR_INVALID_OD;
  }
}

static err_t netd_ctl(int connection, const void *in, size_t in_len, void *out,
                      size_t out_max, size_t *out_len, int *out_od,
                      u64 request_id, int reply) {
  (void)connection;
  (void)out_od;
  int type;
  void *ctx = fs_server_current_ctx(&type);
  switch (type) {
  case NET_CTX_TCP:
    return tcp_ctl(ctx, in, in_len, out, out_max, out_len, request_id, reply);
  case NET_CTX_UDP:
    return udp_ctl(ctx, in, in_len, out, out_max, out_len, request_id, reply);
  // Not a socket: what a server with no ctl at all would answer.
  default:
    return ERROR_OPERATION_NOT_SUPPORTED;
  }
}

static err_t netd_stat(int connection, struct stat *out) {
  (void)connection;
  int type;
  (void)fs_server_current_ctx(&type);
  if (NET_CTX_TCP != type && NET_CTX_UDP != type) {
    return ERROR_OD_HAS_NO_STAT;
  }
  memset(out, 0, sizeof(*out));
  out->st_mode = S_IFSOCK;
  return ERROR_SUCCESS;
}

// Also reached when the peer closes, through the od's ordinary CAN_READ watch.
static void netd_close(int connection) {
  int type;
  void *ctx = fs_server_current_ctx(&type);
  switch (type) {
  case NET_CTX_TCP:
    tcp_close(ctx);
    break;
  case NET_CTX_UDP:
    udp_close(ctx);
    break;
  default:
    close(connection);
    break;
  }
}

static const struct fs_server_ops netd_ops = {
  .open = netd_open,
  .read = netd_read,
  .write = netd_write,
  .ctl = netd_ctl,
  .stat = netd_stat,
  .close = netd_close,
};

int main(int argc, char **argv) {
  if (argc < 3) {
    LOG("usage: netd <nics-path> <serve-path>\n");
    return 1;
  }

  int nics;
  if (-1 == mount_table_resolve(argv[1], &nics, NULL)) {
    LOG("'%s' not in our mount table\n", argv[1]);
    return 1;
  }
  // A NIC driver announces itself by sending the writer of its channel.
  err_t e;
  u64 announce_length;
  u64 announce_ods = 0;
  if (ERROR_SUCCESS !=
      (e = sa_ipc_recv(nics, NULL, 0, &announce_length, &nic, 1, &announce_ods,
                       TIMEOUT_IPC_FOREVER))) {
    LOG("waiting for a NIC on '%s' failed: %s (%d)\n", argv[1], error_name(e),
        e);
    return 1;
  }
  if (1 != announce_ods) {
    LOG("a NIC announced itself on '%s' without a channel\n", argv[1]);
    return 1;
  }
  LOG("a NIC announced itself on '%s'\n", argv[1]);

  size_t mac_len = 0;
  struct nic_ctl mac_request = {.op = NIC_CTL_MAC};
  if (ERROR_SUCCESS !=
          (e = fs_control_once(nic, &mac_request, sizeof(mac_request), nic_mac,
                               sizeof(nic_mac), &mac_len)) ||
      sizeof(nic_mac) != mac_len) {
    LOG("reading NIC MAC address failed: %s (%d), %lu bytes\n", error_name(e),
        e, (unsigned long)mac_len);
    return 1;
  }
  LOG("NIC MAC address: %02x:%02x:%02x:%02x:%02x:%02x\n", nic_mac[0],
         nic_mac[1], nic_mac[2], nic_mac[3], nic_mac[4], nic_mac[5]);
  if (!nic_mtu_get()) {
    return 1;
  }
  nic_buffer_get();
  arp_announce();
  // Learned now, so the first reply after boot does not wait on it.
  u8 gateway_mac[6];
  if (!arp_resolve(netd_gateway, gateway_mac)) {
    LOG("couldn't ARP-resolve the gateway\n");
  }

  int serve_reader;
  if (-1 == mount_table_resolve(argv[2], &serve_reader, NULL)) {
    LOG("'%s' not in our mount table\n", argv[2]);
    return 1;
  }
  LOG("serving '%s'\n", argv[2]);

  int server_channels[] = {serve_reader};
  fs_server_set_offsets(FS_SERVER_OFFSETS_STREAM);
  fs_server_run(server_channels, 1, &netd_ops, netd_poll);

}
