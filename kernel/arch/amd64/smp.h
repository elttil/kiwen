// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include "multiboot2.h"
#include <csprng.h>
#include <mmu.h>
#include <task.h>
#include <typedefs.h>

// A core's GS base points at its own entry whenever it runs in ring 0.
struct kernel_thread {
  struct mmu_directory *active_directory;
  struct task *current_task;
  u64 kernel_stack_top;
  u64 user_rsp;
  u64 core_id;
  struct csprng_state csprng;
  struct csprng_fast_pool entropy;
};

#define MAX_CORES 64
extern struct kernel_thread kernel_threads[MAX_CORES];

void smp_init(struct multiboot_tag *tags);
void percpu_init(u8 apic_id);
u8 bspid_get(void);
u8 core_id_get(void);
// Called once by each core as it comes up.
void smp_core_alive(void);
u32 smp_cores_alive(void);
void ap_startup(void);
