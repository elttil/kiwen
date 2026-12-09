// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <stddef.h>
#include <typedefs.h>

#define LOG_NOTE 3
#define LOG_WARN 2
#define LOG_ERROR 1
#define LOG_SUCCESS 0

void log_char(const char c);
void klog(int code, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void dump_backtrace(u32 max_frames);
void log_enable_screen(bool error);
void log_disable_screen(void);
void log_print(const char *s, size_t length);
