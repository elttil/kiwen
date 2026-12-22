// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef CPU_H
#define CPU_H
#include <stdbool.h>
void cpu_init_values(void);
bool cpu_is_amd(void);
bool cpu_is_intel(void);
#endif // CPU_H
