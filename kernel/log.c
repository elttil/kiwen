// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <drivers/framebuffer.h>
#include <drivers/serial.h>
#include <kprintf.h>
#include <lock.h>
#include <log.h>
#include <panic.h>
#include <stdarg.h>

struct stackframe {
  struct stackframe *ebp;
  u32 eip;
};

static u32 x = 0;
static u32 y = 0;

static bool log_to_screen = false;

#define RED 0xFF0000
#define BLACK 0x000000
#define ERROR_BACKGROUND RED
#define NORMAL_BACKGROUND BLACK

void log_enable_screen(bool error) {
  if (log_to_screen) {
    return;
  }
  x = 0;
  y = 0;
  log_to_screen = true;
  framebuffer_clear_screen(error ? ERROR_BACKGROUND : NORMAL_BACKGROUND);
  klog(LOG_NOTE, "Logging Enabled");
}

void log_disable_screen(void) {
  if (!log_to_screen) {
    return;
  }
  log_to_screen = false;
  framebuffer_clear_screen(BLACK);
}

static lock_t screen_lock;

void log_print(const char *s, size_t length) {
  serial_print(s, length);
  if (!log_to_screen) {
    return;
  }
  // A core that finds the screen taken leaves its text to the serial port; a
  // panic draws over whoever was stopped holding it.
  bool locked = lock_try(&screen_lock);
  if (!locked && !panic_in_progress()) {
    return;
  }
  for (size_t i = 0; i < length; i++) {
    if ('\n' == s[i]) {
      x = 0;
      y += 8;
      continue;
    }
    framebuffer_drawfont(x, y, (u8)s[i]);
    x += 8;
  }
  if (locked) {
    lock_release(&screen_lock);
  }
}

void klog(enum log_level level, const char *fmt, ...) {
  const char *prefix;
  switch (level) {
  case LOG_SUCCESS:
    prefix = "[SUCCESS] ";
    break;
  case LOG_NOTE:
    prefix = "[NOTE] ";
    break;
  case LOG_WARN:
    prefix = "[WARN] ";
    break;
  case LOG_ERROR:
    prefix = "[ERROR] ";
    break;
  default:
    panic("klog: unknown level %d", (int)level);
  }
  va_list list;
  va_start(list, fmt);
  vkprintf_line(prefix, fmt, list);
  va_end(list);
}
