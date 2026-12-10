// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <mount_table.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/uptime.h>
#include <unistd.h>

#include "../libzap/libzap.h"

#define LOG(fmt, ...) logmsg("clockd", fmt, ##__VA_ARGS__)

#define NSEC_PER_SEC 1000000000L

static struct timespec normalize(struct timespec t) {
  while (t.tv_nsec >= NSEC_PER_SEC) {
    t.tv_nsec -= NSEC_PER_SEC;
    t.tv_sec++;
  }
  while (t.tv_nsec < 0) {
    t.tv_nsec += NSEC_PER_SEC;
    t.tv_sec--;
  }
  return t;
}

struct timespec timespec_add(struct timespec a, struct timespec b) {
  struct timespec r = {a.tv_sec + b.tv_sec, a.tv_nsec + b.tv_nsec};
  return normalize(r);
}

struct timespec timespec_sub(struct timespec a, struct timespec b) {
  struct timespec r = {a.tv_sec - b.tv_sec, a.tv_nsec - b.tv_nsec};
  return normalize(r);
}

struct timespec start_time;

void get_current_time(struct timespec *out) {
  struct timespec up;
  sa_uptime(&up);

  *out = timespec_add(start_time, up);
}

void clockd_handle(int fd, u8 flags, void *ctx) {
  (void)flags;
  (void)ctx;

  // The largest message a channel carries: one left queued is read forever.
  static u8 buf[IPC_MAX_MSG_SIZE];
  size_t ods_count;
  int od = -1;
  ssize_t n = ipc_recv(fd, buf, sizeof(buf), &od, 1, &ods_count, 0);
  if (-1 == n) {
    return;
  }
  if (0 != n || 1 != ods_count) {
    close(od);
    return;
  }

  struct timespec time;
  get_current_time(&time);
  ipc_send(od, &time, sizeof(time), NULL, 0, 0);
  close(od);
}

void update_start_time(void) {
  struct timespec realtime;
  struct timespec uptime;

  int cmos;
  const char *remainder;
  if (-1 == mount_table_resolve("/ipc/cmos", &cmos, &remainder) ||
      '\0' != *remainder) {
    LOG("no \"/ipc/cmos\" in our mount table\n");
    return;
  }

  int reader = ipc_call(cmos, NULL, 0, NULL, 0, 0);
  if (-1 == reader) {
    perror("ipc_call");
    return;
  }
  if (-1 ==
      ipc_recv(reader, &realtime, sizeof(realtime), NULL, 0, NULL, 5000)) {
    perror("ipc_recv");
    close(reader);
    return;
  }
  sa_uptime(&uptime);
  close(reader);
  start_time = timespec_sub(realtime, uptime);
}

int main(int argc, char **argv) {
  if (argc < 2) {
    LOG("usage: clockd <serve-path>\n");
    return 1;
  }
  int reader;
  if (-1 == mount_table_resolve(argv[1], &reader, NULL)) {
    LOG("'%s' not in our mount table\n", argv[1]);
    return 1;
  }

  err_t e;

  update_start_time();

  struct sandbox sandbox;
  sandbox_init_base(&sandbox);
  sandbox_keep_od(&sandbox, 1);
  sandbox_keep_od(&sandbox, 2);
  sandbox_keep_od(&sandbox, reader);
  sandbox_enter(&sandbox);

  struct zap_ctx *zap;
  if (ERROR_SUCCESS != (e = zap_init(16, &zap))) {
    LOG("zap_init failed: %s (%d)\n", error_name(e), e);
    return 1;
  }

  zap_watch_fd(zap, reader, KEVENT_CAN_READ, clockd_handle, NULL);

  if (ERROR_SUCCESS != zap_run(zap, 50)) {
    return 1;
  }
  return 0;
}
