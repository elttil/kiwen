// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#include <typedefs.h>

void cmos_init(void);
int cmos_start_call(int is_read, int *done, i64 *time);
