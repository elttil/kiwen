// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

void __stdio_fork_lock(void);
void __stdio_fork_parent(void);
void __stdio_fork_child(void);
void __malloc_fork_lock(void);
void __malloc_fork_unlock(void);
void __mount_table_fork_lock(void);
void __mount_table_fork_unlock(void);
void __pthread_fork_child(void);
void __pthread_live_fork_lock(void);
void __pthread_live_fork_unlock(void);
void __cloexec_fork_lock(void);
void __cloexec_fork_unlock(void);
void __fs_buffer_fork_lock(void);
void __fs_buffer_fork_unlock(void);
void __fs_buffer_fork_child(void);

// No other thread may be inside libc's own state as the address space is
// copied. In nesting order: a flush under the stream list can allocate.
static err_t fork_locked(pid_t *pid, int *out_child, int allocator,
                         int handle_allocator) {
  __stdio_fork_lock();
  __malloc_fork_lock();
  __mount_table_fork_lock();
  __pthread_live_fork_lock();
  __cloexec_fork_lock();
  __fs_buffer_fork_lock();
  err_t e = syscall(SYS_FORK, (u64)pid, (u64)out_child, allocator,
                    handle_allocator, 0);
  __fs_buffer_fork_unlock();
  __cloexec_fork_unlock();
  __pthread_live_fork_unlock();
  __mount_table_fork_unlock();
  __malloc_fork_unlock();
  if (ERROR_SUCCESS == e && 0 == *pid) {
    __pthread_fork_child();
    __stdio_fork_child();
    __fs_buffer_fork_child();
  } else {
    __stdio_fork_parent();
  }
  return e;
}

err_t sa_fork_from(int allocator, pid_t *pid) {
  // No handle is asked for, so the kernel never reads its allocator.
  return fork_locked(pid, NULL, allocator, 0);
}

err_t sa_fork(pid_t *pid) {
  return sa_fork_from(sa_default_allocator(), pid);
}

err_t sa_fork_handle_from(int allocator, pid_t *pid, int *out_child) {
  // The handle lands in this process's od table, so it is always charged
  // here, however the child is funded.
  return fork_locked(pid, out_child, allocator, sa_default_allocator());
}

err_t sa_fork_handle(pid_t *pid, int *out_child) {
  return sa_fork_handle_from(sa_default_allocator(), pid, out_child);
}

pid_t fork(void) {
  pid_t pid;
  err_t err = sa_fork(&pid);
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
    return -1;
  }
  return pid;
}

pid_t fork_handle(int *out_child) {
  pid_t pid;
  // -1, not left alone: the child is never given a handle to itself,
  // so it must see a value it can tell apart from one.
  if (out_child) {
    *out_child = -1;
  }
  err_t err = sa_fork_handle(&pid, out_child);
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
    return -1;
  }
  return pid;
}
