// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <error.h>
#include <sys/kpoll.h>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>
#include <time.h>

err_t kpoll_once(int od, struct kevent *events, size_t nevents,
                 size_t *nchanges, i32 timeout) {
  struct timespec ts = {.tv_sec = timeout / 1000,
                        .tv_nsec = (long)(timeout % 1000) * 1000000};
  return syscall(SYS_KPOLL, od, (u64)events, nevents, (u64)nchanges,
                 (0 > timeout) ? 0 : (u64)&ts);
}

err_t kpoll(int od, struct kevent *events, size_t nevents, size_t *nchanges,
            i32 timeout) {
  err_t err = kpoll_once(od, events, nevents, nchanges, timeout);
  // A handler ran mid-wait: no events, as when the wait times out.
  if (ERROR_RESTART == err) {
    if (nchanges) {
      *nchanges = 0;
    }
    return ERROR_SUCCESS;
  }
  return err;
}

err_t sa_kpoll_create(int *out_od) {
  return sa_kpoll_create_from(sa_default_allocator(), out_od);
}

err_t sa_kpoll_create_from(int allocator, int *out_od) {
  // allocator rather than a 0 pad: od 0 is a real od.
  return syscall(SYS_KPOLL_CREATE, (u64)out_od, allocator, 0, 0, 0);
}

int kpoll_create(void) {
  int od;
  err_t err = sa_kpoll_create(&od);
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
    return -1;
  }
  return od;
}
