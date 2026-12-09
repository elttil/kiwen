// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef KPRINTF_H
#define KPRINTF_H
#include <sb.h>
#include <stdarg.h>

int kprintf(const char *format, ...) __attribute__((format(printf, 1, 2)));
void kprintf_panic_force_unlock(void);
int vkprintf(const char *format, va_list ap)
    __attribute__((format(printf, 1, 0)));
// `prefix`, the formatted text and a newline in one piece, which another
// core's output cannot split under 256 bytes. No prefix and no newline when
// `prefix` is NULL.
int vkprintf_line(const char *prefix, const char *format, va_list ap)
    __attribute__((format(printf, 2, 0)));
int vksbprintf(struct sb *ctx, const char *format, va_list ap)
    __attribute__((format(printf, 2, 0)));
int ksbprintf(struct sb *ctx, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
#endif // KPRINTF_H
