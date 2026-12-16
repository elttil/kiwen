// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef USAGE_H
#define USAGE_H
#include <error.h>
#include <object.h>
#include <sys/usage.h>
#include <typedefs.h>
#include <ubuf.h>

struct task;
struct process;

// Charges `t` for this core's time since the last charge or idle end.
// Interrupts must be masked.
void usage_charge(struct task *t);
// Credits this core's time since the last usage_charge() as idle.
void usage_idle_end(void);
// Called by `parent` as it reaps `child`.
void usage_reap(struct process *parent, struct process *child);
// Until this returns a snapshot may still be walking p->directory. Call
// after `p` is off the process list, so no new walk can start.
void usage_wait_unpinned(struct process *p);

WARN_UNUSED err_t usage_process_self(int alloc_od, struct ubuf out_od);
WARN_UNUSED err_t usage_process_mint(int od, u32 rights, int alloc_od,
                                     struct ubuf out_od);
WARN_UNUSED err_t usage_process_from_pid(int od, i64 pid, int alloc_od,
                                         struct ubuf out_od);
WARN_UNUSED err_t usage_process_pid(int od, struct ubuf out_pid);
WARN_UNUSED err_t usage_process_parent_pid(struct ubuf out_pid);
// `buf` holds `capacity` records.
WARN_UNUSED err_t usage_process_snapshot(int od, struct ubuf buf, u64 capacity,
                                         struct ubuf out_total, int alloc_od);
WARN_UNUSED struct object *
usage_system_info_object_create(struct object *alloc);
WARN_UNUSED err_t usage_system(int od, struct ubuf out);
WARN_UNUSED err_t usage_system_log(int od, u64 position, struct ubuf buf,
                                   struct ubuf out);
#endif // USAGE_H
