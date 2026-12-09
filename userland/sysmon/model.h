// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYSMON_MODEL_H
#define SYSMON_MODEL_H
#include <stdbool.h>
#include <sys/usage.h>

// What the panel shows, built from successive usaged samples. Platform-free,
// so the headless renderer feeds it the same way the real program does.

#define SYSMON_HISTORY 120
#define SYSMON_PROCS_MAX 256

struct sysmon_proc {
  u64 pid;
  u64 parent_pid;
  u32 state;        // enum usage_state
  u32 cpu_permille; // of one core, over the last interval
  u64 cpu_us;
  u64 private_kb;
  u64 shared_kb;
  char name[USAGE_NAME_MAX + 1];
};

struct sysmon_model {
  bool have_sample;
  struct usage_system sys;
  u64 cores_online;
  u32 core_permille[USAGE_MAX_CORES];
  u32 cpu_permille; // mean over online cores

  // Oldest first once full: history[(head + i) % SYSMON_HISTORY].
  u32 cpu_history[SYSMON_HISTORY];
  u32 mem_history[SYSMON_HISTORY]; // used, permille of total
  int history_len;
  int history_head;

  // Sorted by cpu_permille, highest first.
  struct sysmon_proc procs[SYSMON_PROCS_MAX];
  int proc_count;
  u64 proc_total; // including any past SYSMON_PROCS_MAX
};

void sysmon_model_init(struct sysmon_model *m);
// The first sample only fills in the totals: CPU shares need two.
void sysmon_model_sample(struct sysmon_model *m, const struct usage_system *sys,
                         const struct usage_process *procs, u64 count,
                         u64 total);

#endif // SYSMON_MODEL_H
