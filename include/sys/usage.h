// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_USAGE_H
#define SYS_USAGE_H
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include <typedefs.h>

// Rights on an OBJECT_TYPE_PROCESS handle. Fork and self handles carry
// them all; SYS_PROCESS_MINT gives out fewer.
#define PROCESS_RIGHT_WAIT (1u << 0)
#define PROCESS_RIGHT_SIGNAL (1u << 1)
#define PROCESS_RIGHT_INSPECT (1u << 2)
// Moving the process into or out of a process group.
#define PROCESS_RIGHT_GROUPING (1u << 3)
#define PROCESS_RIGHTS_ALL                                                     \
  (PROCESS_RIGHT_WAIT | PROCESS_RIGHT_SIGNAL | PROCESS_RIGHT_INSPECT |         \
   PROCESS_RIGHT_GROUPING)

#define USAGE_NAME_MAX 32
#define USAGE_MAX_CORES 16
#define USAGE_SNAPSHOT_MAX 4096

enum usage_state {
  USAGE_STATE_WAITING = 0,
  USAGE_STATE_RUNNING,
  USAGE_STATE_DEAD,
};

// private_frames are this directory's alone; shared_frames are MAP_SHARED,
// DMA, framebuffer and device pages. virtual_pages adds unbacked lazy pages.
struct usage_process {
  u64 pid;
  u64 parent_pid; // 0 for a task with no parent
  u64 cpu_us;
  // Every reaped descendant's cpu_us, folded in as each one is reaped.
  u64 reaped_cpu_us;
  u64 private_frames;
  u64 shared_frames;
  u64 virtual_pages;
  u32 state; // enum usage_state
  u32 name_length;
  char name[USAGE_NAME_MAX]; // not NUL-terminated
};
_Static_assert(56 == offsetof(struct usage_process, state),
               "usage_process is ABI");
_Static_assert(64 + USAGE_NAME_MAX == sizeof(struct usage_process),
               "usage_process is ABI");

// SYS_SYSTEM_USAGE. A core's busy time is everything charged to a task
// on it, the kernel's own time on that task's behalf included.
struct usage_system {
  u64 uptime_us;
  u64 cores_online; // bit n set: core n has run the scheduler
  u64 core_busy_us[USAGE_MAX_CORES];
  u64 core_idle_us[USAGE_MAX_CORES];
  u64 total_frames;
  u64 free_frames;
  u64 kheap_pages;
  u64 kheap_extents;
  u64 page_table_bytes;
  u64 frame_owner_bytes;
  u64 live_objects;
  u64 task_count;
};
_Static_assert(16 == offsetof(struct usage_system, core_busy_us),
               "usage_system is ABI");
_Static_assert(80 + 2 * 8 * USAGE_MAX_CORES == sizeof(struct usage_system),
               "usage_system is ABI");

// SYS_SYSTEM_LOG: `length` bytes copied, starting at console byte
// `position`. A position later than asked for means older bytes are gone.
struct usage_log_span {
  u64 position;
  u64 length;
};
_Static_assert(16 == sizeof(struct usage_log_span), "usage_log_span is ABI");

#ifndef KERNEL
#include <error.h>
err_t sa_process_self(int *out_od);
err_t sa_process_mint(int od, u32 rights, int *out_od);
err_t sa_process_from_pid(int od, i64 pid, int *out_od);
err_t sa_group_create(int *out_od);
err_t sa_group_attach(int group, int process);
err_t sa_group_detach(int process);
err_t sa_group_self(int *out_od);
err_t sa_process_snapshot(int od, struct usage_process *buf, u64 capacity,
                          u64 *out_total);
err_t sa_system_usage(int od, struct usage_system *out);
err_t sa_system_log(int od, u64 position, char *buf, u64 capacity,
                    struct usage_log_span *out);
#endif

#ifdef __cplusplus
}
#endif
#endif // SYS_USAGE_H
