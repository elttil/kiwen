// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <sys/thread.h>

err_t sa_thread_create(struct thread_start *start, int alloc_od,
                                               int handle_alloc_od,
                                               int* od,
                                               u64* tid);
err_t sa_thread_self(int *od, u64 *tid);
