// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>
#include <time.h>
#include <unistd.h>

err_t sa_ipc_recv(int od, void *buf, u64 length, u64 *out_len, int *ods,
                  u64 od_capacity, u64 *out_od_count, u64 timeout) {
  u64 len, count;
  struct timespec left = {.tv_sec = (time_t)(timeout / 1000),
                          .tv_nsec = (long)(timeout % 1000) * 1000000};
  if (TIMEOUT_IPC_DEFAULT == timeout) {
    left = (struct timespec){.tv_sec = TIMEOUT_DEFAULT_SEC};
  }
  u64 left_addr = (TIMEOUT_IPC_FOREVER == timeout) ? 0 : (u64)&left;
  // ERROR_RESTART: a signal handler ran mid-call and the kernel wrote back
  // what is left of `timeout`, so re-issuing verbatim keeps the deadline.
  for (;;) {
    err_t err = syscall_long(SYS_IPC_RECV, od, (u64)buf, length, (u64)&len,
                             (u64)ods, od_capacity, (u64)&count, left_addr,
                             (u64)sa_default_allocator(), 0);
    if (ERROR_RESTART != err) {
      if (ERROR_SUCCESS == err) {
        if (out_len) {
          *out_len = len;
        }
        if (out_od_count) {
          *out_od_count = count;
        }
      }
      return err;
    }
  }
}
