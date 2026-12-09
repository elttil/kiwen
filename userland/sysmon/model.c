// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "model.h"

#include <stdlib.h>
#include <string.h>

void sysmon_model_init(struct sysmon_model *m) { memset(m, 0, sizeof(*m)); }

static u32 permille(u64 part, u64 whole) {
  if (0 == whole) {
    return 0;
  }
  u64 p = part * 1000 / whole;
  return p > 1000 ? 1000 : (u32)p;
}

static const struct sysmon_proc *find_prev(const struct sysmon_proc *prev,
                                           int n, u64 pid) {
  for (int i = 0; i < n; i++) {
    if (prev[i].pid == pid) {
      return &prev[i];
    }
  }
  return NULL;
}

static int by_cpu(const void *a, const void *b) {
  const struct sysmon_proc *x = a, *y = b;
  if (x->cpu_permille != y->cpu_permille) {
    return x->cpu_permille < y->cpu_permille ? 1 : -1;
  }
  return x->pid < y->pid ? -1 : (x->pid > y->pid);
}

static struct sysmon_proc prev[SYSMON_PROCS_MAX];

void sysmon_model_sample(struct sysmon_model *m, const struct usage_system *sys,
                         const struct usage_process *procs, u64 count,
                         u64 total) {
  bool first = !m->have_sample;
  u64 wall = first ? 0 : sys->uptime_us - m->sys.uptime_us;

  m->cores_online = sys->cores_online;
  u64 busy_sum = 0, span_sum = 0;
  for (int c = 0; c < USAGE_MAX_CORES; c++) {
    if (!(sys->cores_online & ((u64)1 << c))) {
      continue;
    }
    u64 busy = sys->core_busy_us[c] - (first ? 0 : m->sys.core_busy_us[c]);
    u64 idle = sys->core_idle_us[c] - (first ? 0 : m->sys.core_idle_us[c]);
    m->core_permille[c] = permille(busy, busy + idle);
    busy_sum += busy;
    span_sum += busy + idle;
  }
  m->cpu_permille = permille(busy_sum, span_sum);

  int prev_n = m->proc_count;
  memcpy(prev, m->procs, sizeof(struct sysmon_proc) * (size_t)prev_n);

  int n = count < SYSMON_PROCS_MAX ? (int)count : SYSMON_PROCS_MAX;
  for (int i = 0; i < n; i++) {
    const struct usage_process *p = &procs[i];
    struct sysmon_proc *o = &m->procs[i];
    o->pid = p->pid;
    o->parent_pid = p->parent_pid;
    o->state = p->state;
    o->cpu_us = p->cpu_us;
    o->private_kb = p->private_frames * 4;
    o->shared_kb = p->shared_frames * 4;
    size_t len = p->name_length < USAGE_NAME_MAX ? p->name_length
                                                 : USAGE_NAME_MAX;
    memcpy(o->name, p->name, len);
    o->name[len] = '\0';
    const struct sysmon_proc *before = find_prev(prev, prev_n, p->pid);
    u64 delta = (before && p->cpu_us >= before->cpu_us)
                    ? p->cpu_us - before->cpu_us
                    : 0;
    o->cpu_permille = first ? 0 : permille(delta, wall);
  }
  m->proc_count = n;
  m->proc_total = total;
  qsort(m->procs, (size_t)n, sizeof(m->procs[0]), by_cpu);

  if (!first) {
    u64 used = sys->total_frames - sys->free_frames;
    int slot = (m->history_head + m->history_len) % SYSMON_HISTORY;
    m->cpu_history[slot] = m->cpu_permille;
    m->mem_history[slot] = permille(used, sys->total_frames);
    if (m->history_len < SYSMON_HISTORY) {
      m->history_len++;
    } else {
      m->history_head = (m->history_head + 1) % SYSMON_HISTORY;
    }
  }

  m->sys = *sys;
  m->have_sample = true;
}
