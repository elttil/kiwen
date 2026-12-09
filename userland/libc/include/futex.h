// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <time.h>
#include <typedefs.h>

err_t futex_wake(u32 *word, u64 count, u64 *out_woken);
// NULL waits forever. `timeout` is left holding what remains of it.
err_t futex_wait(u32 *word, u32 expected, struct timespec *timeout);
