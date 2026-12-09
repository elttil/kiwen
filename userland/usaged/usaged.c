// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <log.h>
#include <mount_table.h>
#include <stdlib.h>
#include <string.h>
#include <sys/usage.h>
#include <sys/usageproto.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"

#define LOG(fmt, ...) logmsg("usaged", fmt, ##__VA_ARGS__)

static int system_od = -1;
static int root_process = -1;

static struct usage_process snapshot[USAGE_SNAPSHOT_MAX];
static u64 snapshot_total = 0;
static u64 snapshot_count = 0;

static err_t take_snapshot(void) {
  u64 total = 0;
  TRY(sa_process_snapshot(root_process, snapshot, USAGE_SNAPSHOT_MAX, &total));
  snapshot_total = total;
  snapshot_count = total < USAGE_SNAPSHOT_MAX ? total : USAGE_SNAPSHOT_MAX;
  return ERROR_SUCCESS;
}

static err_t usaged_open(int connection, const char *path, int flags,
                         int *out_client, int *out_server, u64 request_id,
                         int reply) {
  (void)connection;
  (void)path;
  (void)flags;
  (void)out_client;
  (void)out_server;
  (void)request_id;
  (void)reply;
  return ERROR_NO_FILE;
}

static err_t usaged_ctl(int connection, const void *in, size_t in_len,
                        void *out, size_t out_max, size_t *out_len,
                        int *out_od, u64 request_id, int reply) {
  (void)connection;
  (void)out_od;
  (void)request_id;
  (void)reply;
  struct usage_request req;
  if (in_len < sizeof(req)) {
    return ERROR_INVALID_ARGUMENT;
  }
  memcpy(&req, in, sizeof(req));

  switch (req.op) {
  case USAGE_OP_SYSTEM: {
    if (out_max < sizeof(struct usage_system)) {
      return ERROR_BUFFER_TOO_SMALL;
    }
    struct usage_system sys;
    TRY(sa_system_usage(system_od, &sys));
    memcpy(out, &sys, sizeof(sys));
    *out_len = sizeof(sys);
    return ERROR_SUCCESS;
  }
  case USAGE_OP_PROCESSES: {
    if (out_max < sizeof(struct usage_processes_reply)) {
      return ERROR_BUFFER_TOO_SMALL;
    }
    if (0 == req.index) {
      TRY(take_snapshot());
    }
    struct usage_processes_reply *reply = out;
    reply->total = snapshot_total;
    reply->count = 0;
    for (u64 i = req.index;
         i < snapshot_count && reply->count < USAGE_RECORDS_PER_REPLY; i++) {
      reply->records[reply->count++] = snapshot[i];
    }
    *out_len = 2 * sizeof(u64) + reply->count * sizeof(struct usage_process);
    return ERROR_SUCCESS;
  }
  case USAGE_OP_LOG: {
    if (out_max < sizeof(struct usage_log_reply)) {
      return ERROR_BUFFER_TOO_SMALL;
    }
    struct usage_log_reply *reply = out;
    TRY(sa_system_log(system_od, req.index, reply->data, sizeof(reply->data),
                      &reply->span));
    *out_len = sizeof(reply->span) + reply->span.length;
    return ERROR_SUCCESS;
  }
  default:
    return ERROR_OPERATION_NOT_SUPPORTED;
  }
}

static const struct fs_server_ops usaged_ops = {
    .open = usaged_open,
    .ctl = usaged_ctl,
};

static int resolve(const char *path) {
  int od;
  if (-1 == mount_table_resolve(path, &od, NULL)) {
    LOG("'%s' not in our mount table\n", path);
    exit(1);
  }
  return od;
}

int main(int argc, char **argv) {
  if (argc < 4) {
    LOG("usage: usaged <system-info> <root-process> <serve-path>\n");
    return 1;
  }
  system_od = resolve(argv[1]);
  root_process = resolve(argv[2]);
  int reader = resolve(argv[3]);

  LOG("serving '%s'\n", argv[3]);

  int channels[] = {reader};
  fs_server_run(channels, 1, &usaged_ops, NULL);
}
