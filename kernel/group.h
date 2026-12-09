// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef GROUP_H
#define GROUP_H
#include <error.h>
#include <typedefs.h>
#include <ubuf.h>

struct object;
struct process;

WARN_UNUSED err_t group_create(int alloc_od, struct ubuf out_od);
WARN_UNUSED err_t group_attach(int group_od, int process_od);
WARN_UNUSED err_t group_detach(int process_od);
WARN_UNUSED err_t group_self(int alloc_od, struct ubuf out_od);
WARN_UNUSED err_t group_signal(struct object *group, u64 signo);
// Before the child can run.
void group_inherit(struct process *parent, struct process *child);
// Before `p` can be reaped.
void group_leave_for_good(struct process *p);
#endif // GROUP_H
