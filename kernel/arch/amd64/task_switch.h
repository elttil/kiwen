// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <task.h>
#include <typedefs.h>

void *switch_to_task(struct task *old_task, struct task *new_task);
