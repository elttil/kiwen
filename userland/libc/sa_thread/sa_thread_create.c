// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sathread.h>
#include <syscall.h>
#include <syscalls.h>

err_t sa_thread_create(struct thread_start *start, int alloc_od,
                                               int handle_alloc_od,
                                               int* od,
                                               u64* tid) {
	return syscall(SYS_THREAD_CREATE, (vaddr_t)start, alloc_od, handle_alloc_od, (vaddr_t)od, (vaddr_t)tid);
}
