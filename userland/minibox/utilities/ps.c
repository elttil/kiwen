// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// ps - one snapshot of every process, from usaged
#include "include.h"
#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <mount_table.h>
#include <stdio.h>
#include <sys/usageproto.h>
#include <unistd.h>

static struct usage_processes_reply reply;

int ps_main(int argc, char **argv) {
  (void)argc;
  (void)argv;
  int fd;
  const char *remainder;
  if (-1 == mount_table_resolve("/ipc/usage", &fd, &remainder) ||
      '\0' != *remainder) {
    fprintf(stderr, "ps: no \"/ipc/usage\" in the mount table\n");
    return 1;
  }
  static const char *states[] = {"W", "R", "D"};
  printf("%5s %5s %s %9s %8s %8s %s\n", "PID", "PPID", "S", "TIME(ms)",
         "PRIV(K)", "SHR(K)", "NAME");
  struct usage_request req = {.op = USAGE_OP_PROCESSES};
  for (;;) {
    size_t len;
    err_t e;
    if (ERROR_SUCCESS != (e = fs_control_once(fd, &req, sizeof(req), &reply,
                                              sizeof(reply), &len))) {
      fprintf(stderr, "ps: request failed: %s (%d)\n", error_name(e), e);
      return 1;
    }
    for (u64 i = 0; i < reply.count; i++) {
      const struct usage_process *p = &reply.records[i];
      printf("%5lu %5lu %s %9lu %8lu %8lu %.*s\n", (unsigned long)p->pid,
             (unsigned long)p->parent_pid, p->state < 3 ? states[p->state] : "?",
             (unsigned long)(p->cpu_us / 1000),
             (unsigned long)(p->private_frames * 4),
             (unsigned long)(p->shared_frames * 4), (int)p->name_length,
             p->name);
    }
    req.index += reply.count;
    if (0 == reply.count || req.index >= reply.total) {
      break;
    }
  }
  return 0;
}
