// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <time.h>
#include <unistd.h>

#include <syscall.h>
#include <syscalls.h>

// A signal cuts the sleep short and the kernel writes back what is left;
// sleeping the remainder hides the interruption.
void msleep(u64 ms) {
  struct timespec left = {.tv_sec = (time_t)(ms / 1000),
                          .tv_nsec = (long)(ms % 1000) * 1000000};
  while (0 != left.tv_sec || 0 != left.tv_nsec) {
    if (ERROR_SUCCESS != syscall(SYS_SLEEP, (u64)&left, 0, 0, 0, 0)) {
      return;
    }
  }
}
