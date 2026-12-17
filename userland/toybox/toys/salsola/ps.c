// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
/* ps.c - one snapshot of every process, from usaged

USE_PS(NEWTOY(ps, 0, TOYFLAG_BIN))

config PS
  bool "ps"
  default y
  help
    usage: ps

    List every process: its id, its parent's id, its state (W waiting,
    R running, D dead), the CPU time it has used, its private and shared
    memory, and its name.
*/

#define FOR_ps
#include "toys.h"
#include <async_fs.h>
#include <mount_table.h>
#include <sys/usageproto.h>

static struct usage_processes_reply reply;

void ps_main(void) {
  int fd;
  const char *remainder;
  if (-1 == mount_table_resolve("/ipc/usage", &fd, &remainder)) {
    error_exit("no \"/ipc/usage\" in the mount table");
  }
  if ('\0' != *remainder) {
    error_exit("no \"/ipc/usage\" in the mount table");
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
      error_exit("request failed: %s (%d)", error_name(e), e);
    }
    for (u64 i = 0; i < reply.count; i++) {
      const struct usage_process *p = &reply.records[i];
      printf(
          "%5lu %5lu %s %9lu %8lu %8lu %.*s\n", (unsigned long)p->pid,
          (unsigned long)p->parent_pid, p->state < 3 ? states[p->state] : "?",
          (unsigned long)(p->cpu_us / 1000),
          (unsigned long)(p->private_frames * 4),
          (unsigned long)(p->shared_frames * 4), (int)p->name_length, p->name);
    }
    req.index += reply.count;
    if (0 == reply.count) {
      break;
    }
    if (req.index >= reply.total) {
      break;
    }
  }
}
