// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <syscall.h>
#include <syscalls.h>
#include <time.h>
#include <unistd.h>

err_t sa_ipc_send(int od, const void *buf, u64 length, const int *ods,
                  u64 od_count, u64 *out, u64 timeout) {
  u64 sent = 0;
  struct timespec left = {.tv_sec = (time_t)(timeout / 1000),
                          .tv_nsec = (long)(timeout % 1000) * 1000000};
  if (TIMEOUT_IPC_DEFAULT == timeout) {
    left = (struct timespec){.tv_sec = TIMEOUT_DEFAULT_SEC};
  }
  u64 left_addr = (TIMEOUT_IPC_FOREVER == timeout) ? 0 : (u64)&left;
  // ERROR_RESTART: a signal handler ran mid-call and the kernel wrote back
  // what is left of `timeout`, so re-issuing verbatim keeps the deadline.
  for (;;) {
    err_t err = syscall_long(SYS_IPC_SEND, od, (u64)buf, length, (u64)ods,
                             od_count, (u64)&sent, left_addr, 0, 0, 0);
    if (ERROR_RESTART != err) {
      if (out) {
        *out = sent;
      }
      return err;
    }
  }
}
