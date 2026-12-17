// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
/* top.c - per-process CPU and memory, sampled from usaged

USE_TOP(NEWTOY(top, "d#=1000n#=1", TOYFLAG_BIN))

config TOP
  bool "top"
  default y
  help
    usage: top [-d MS] [-n ITERATIONS]

    Print the system's memory and each core's load, then every process
    with the share of CPU time it used over the last MS milliseconds.

    -d	Milliseconds between samples (default 1000)
    -n	How many times to sample and print (default 1)
*/

#define FOR_top
#include "toys.h"
#include <async_fs.h>
#include <mount_table.h>
#include <sys/usageproto.h>

// scripts/make.sh finds this block by its first and last line.
// clang-format off
GLOBALS(
  long n, d;
)
// clang-format on

struct sample {
  struct usage_system sys;
  u64 count;
  struct usage_process procs[USAGE_SNAPSHOT_MAX];
};

static struct sample samples[2];
static struct usage_processes_reply reply;

static err_t take_sample(int fd, struct sample *s) {
  struct usage_request req = {.op = USAGE_OP_SYSTEM};
  size_t len;
  err_t e;
  if (ERROR_SUCCESS != (e = fs_control_once(fd, &req, sizeof(req), &s->sys,
                                            sizeof(s->sys), &len))) {
    return e;
  }
  if (len != sizeof(s->sys)) {
    return ERROR_INVALID_FORMAT;
  }
  s->count = 0;
  req.op = USAGE_OP_PROCESSES;
  for (;;) {
    req.index = s->count;
    if (ERROR_SUCCESS != (e = fs_control_once(fd, &req, sizeof(req), &reply,
                                              sizeof(reply), &len))) {
      return e;
    }
    for (u64 i = 0; i < reply.count && s->count < USAGE_SNAPSHOT_MAX; i++) {
      s->procs[s->count++] = reply.records[i];
    }
    if (0 == reply.count || s->count >= reply.total) {
      return ERROR_SUCCESS;
    }
  }
}

static const struct usage_process *find(const struct sample *s, u64 pid) {
  for (u64 i = 0; i < s->count; i++) {
    if (s->procs[i].pid == pid) {
      return &s->procs[i];
    }
  }
  return NULL;
}

static unsigned long permille(u64 part, u64 whole) {
  return whole ? (unsigned long)(part * 1000 / whole) : 0;
}

static void print(const struct sample *a, const struct sample *b) {
  u64 wall = b->sys.uptime_us - a->sys.uptime_us;
  printf("up %lus, %lu tasks, mem %luK free of %luK, kheap %luK, "
         "page tables %luK\n",
         (unsigned long)(b->sys.uptime_us / 1000000),
         (unsigned long)b->sys.task_count,
         (unsigned long)(b->sys.free_frames * 4),
         (unsigned long)(b->sys.total_frames * 4),
         (unsigned long)(b->sys.kheap_pages * 4),
         (unsigned long)(b->sys.page_table_bytes / 1024));
  for (int c = 0; c < USAGE_MAX_CORES; c++) {
    if (!(b->sys.cores_online & ((u64)1 << c))) {
      continue;
    }
    u64 busy = b->sys.core_busy_us[c] - a->sys.core_busy_us[c];
    u64 idle = b->sys.core_idle_us[c] - a->sys.core_idle_us[c];
    unsigned long p = permille(busy, busy + idle);
    printf("cpu%d %3lu.%lu%% busy\n", c, p / 10, p % 10);
  }
  printf("%5s %5s %-3s %6s %9s %8s %8s %8s %s\n", "PID", "PPID", "S", "CPU%",
         "TIME(ms)", "PRIV(K)", "SHR(K)", "VIRT(K)", "NAME");
  static const char *states[] = {"W", "R", "D"};
  for (u64 i = 0; i < b->count; i++) {
    const struct usage_process *p = &b->procs[i];
    const struct usage_process *before = find(a, p->pid);
    u64 delta = before ? p->cpu_us - before->cpu_us : p->cpu_us;
    unsigned long pm = permille(delta, wall);
    printf("%5lu %5lu %-3s %4lu.%lu %9lu %8lu %8lu %8lu %.*s\n",
           (unsigned long)p->pid, (unsigned long)p->parent_pid,
           p->state < 3 ? states[p->state] : "?", pm / 10, pm % 10,
           (unsigned long)(p->cpu_us / 1000),
           (unsigned long)(p->private_frames * 4),
           (unsigned long)(p->shared_frames * 4),
           (unsigned long)(p->virtual_pages * 4), (int)p->name_length, p->name);
  }
  fflush(stdout);
}

void top_main(void) {
  int fd;
  const char *remainder;
  if (-1 == mount_table_resolve("/ipc/usage", &fd, &remainder)) {
    error_exit("no \"/ipc/usage\" in the mount table");
  }
  if ('\0' != *remainder) {
    error_exit("no \"/ipc/usage\" in the mount table");
  }
  err_t e;
  if (ERROR_SUCCESS != (e = take_sample(fd, &samples[0]))) {
    error_exit("sample failed: %s (%d)", error_name(e), e);
  }
  for (long i = 0; i < TT.n; i++) {
    struct sample *prev = &samples[i % 2];
    struct sample *next = &samples[(i + 1) % 2];
    msleep(TT.d);
    if (ERROR_SUCCESS != (e = take_sample(fd, next))) {
      error_exit("sample failed: %s (%d)", error_name(e), e);
    }
    print(prev, next);
  }
}
