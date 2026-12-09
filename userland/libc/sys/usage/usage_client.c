// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "usage_client.h"
#include <async_fs.h>
#include <fcntl.h>
#include <mount_table.h>
#include <sys/usageproto.h>
#include <unistd.h>

static struct usage_processes_reply reply;

bool usage_client_process(pid_t pid, struct usage_process *out, bool *found) {
  *found = false;
  int fd;
  const char *remainder;
  if (-1 == mount_table_resolve("/ipc/usage", &fd, &remainder) ||
      '\0' != *remainder) {
    return false;
  }
  struct usage_request req = {.op = USAGE_OP_PROCESSES};
  bool ok = true;
  while (!*found) {
    size_t len;
    if (ERROR_SUCCESS != fs_control_once(fd, &req, sizeof(req), &reply,
                                         sizeof(reply), &len)) {
      ok = false;
      break;
    }
    for (u64 i = 0; i < reply.count; i++) {
      if (reply.records[i].pid == (u64)pid) {
        *out = reply.records[i];
        *found = true;
        break;
      }
    }
    req.index += reply.count;
    if (0 == reply.count || req.index >= reply.total) {
      break;
    }
  }
  return ok;
}

bool usage_client_system(struct usage_system *out) {
  int fd;
  const char *remainder;
  if (-1 == mount_table_resolve("/ipc/usage", &fd, &remainder) ||
      '\0' != *remainder) {
    return false;
  }
  struct usage_request req = {.op = USAGE_OP_SYSTEM};
  size_t len;
  err_t e = fs_control_once(fd, &req, sizeof(req), out, sizeof(*out), &len);
  return ERROR_SUCCESS == e && len >= sizeof(*out);
}
