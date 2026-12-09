// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <log.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/uptime.h>
#include <unistd.h>

// Never stdout: in a shell pipeline that is the next stage's data.

// One line, one write(): stderr is unbuffered, so building on the stream is a
// syscall per byte and two loggers interleave per byte.
#define LOG_LINE_MAX 256

void logmsg(const char *tag, const char *fmt, ...) {
  char line[LOG_LINE_MAX];
  int n = snprintf(line, sizeof(line), "[%7lu] [%s] ",
                   (unsigned long)uptime_ms(), tag);
  if (n < 0 || n >= (int)sizeof(line)) {
    return;
  }

  va_list ap;
  va_start(ap, fmt);
  int m = vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
  va_end(ap);
  if (m < 0) {
    return;
  }
  n += m;
  // Truncated rather than split: a partial line is still readable,
  // and splitting it would reintroduce the interleaving this avoids.
  if (n > (int)sizeof(line)) {
    n = (int)sizeof(line);
  }

  // fd 2, not stderr: a FILE would go back to a write per byte.
  UNUSED(write(2, line, (size_t)n));
}
