// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef THEME_WATCH_H
#define THEME_WATCH_H
#include <async_fs.h>
#include <error.h>
#include <stdbool.h>
#include <typedefs.h>
#include <unistd.h>

#include "theme.h"

// Before theme_load(), or a change in between is missed.
static inline err_t theme_watch(int *out_od) {
  return fs_watch(THEME_PATH, out_od);
}

// Takes every queued message without waiting, so a burst is one reload.
// Anything but ERROR_SUCCESS: the watch ended, and `od` is the caller's to
// close.
static inline err_t theme_watch_take(int od, bool *out_changed) {
  *out_changed = false;
  for (;;) {
    u8 empty;
    u64 length;
    err_t e;
    if (ERROR_SUCCESS == (e = sa_ipc_recv(od, &empty, sizeof(empty), &length,
                                          NULL, 0, NULL, 0))) {
      *out_changed = true;
      continue;
    }
    if (ERROR_READ_WOULD_BLOCK == e) {
      return ERROR_SUCCESS;
    }
    if (ERROR_TIMEOUT == e) {
      return ERROR_SUCCESS;
    }
    return e;
  }
}

#endif // THEME_WATCH_H
