// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <typedefs.h>

bool hwrng_init(void);
bool hwrng_get(u64 *output);
