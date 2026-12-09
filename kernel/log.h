// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#ifndef LOG_H
#define LOG_H
#include <stdbool.h>
#include <stddef.h>
#include <typedefs.h>

enum log_level {
  LOG_SUCCESS,
  LOG_ERROR,
  LOG_WARN,
  LOG_NOTE,
};

void klog(enum log_level level, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
void dump_backtrace(u32 max_frames);
void log_enable_screen(bool error);
void log_disable_screen(void);
void log_print(const char *s, size_t length);
#endif // LOG_H
