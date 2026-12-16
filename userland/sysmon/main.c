// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "panel.h"

#include "../libtheme/theme.h"
#include "../libtheme/theme_watch.h"
#include "../libui/backend_gfx.h"

#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <mount_table.h>
#include <string.h>
#include <sys/kpoll.h>
#include <sys/uptime.h>
#include <sys/usageproto.h>
#include <unistd.h>

#define LOG(fmt, ...) logmsg("sysmon", fmt, ##__VA_ARGS__)

#define SAMPLE_MS 1000

static struct sysmon_model model;
static struct usage_process records[SYSMON_PROCS_MAX];
static struct usage_processes_reply reply;

// The watch on THEME_PATH, -1 for none.
static int theme_od = -1;

// kevent identifiers.
enum { WAIT_COMPOSITOR, WAIT_THEME };

static bool theme_read(struct theme *theme) {
  struct theme_msgs msgs;
  bool read = theme_load(THEME_PATH, theme, &msgs);
  for (int i = 0; i < msgs.count; i++) {
    LOG("theme: %s\n", msgs.line[i]);
  }
  if (msgs.dropped > 0) {
    LOG("theme: %d more problems in %s\n", msgs.dropped, THEME_PATH);
  }
  return read;
}

// THEME_PATH changed since the last call.
static bool theme_poll(int kpoll_od) {
  if (-1 == theme_od) {
    return false;
  }
  bool changed;
  err_t e;
  if (ERROR_SUCCESS != (e = theme_watch_take(theme_od, &changed))) {
    LOG("stopped following %s: %s (%d)\n", THEME_PATH, error_name(e), e);
    struct kevent ev;
    memset(&ev, 0, sizeof(ev));
    ev.od = theme_od;
    ev.mod = KEVENT_DEL_OD;
    ev.identifier = WAIT_THEME;
    UNUSED(kpoll(kpoll_od, &ev, 1, NULL, 0));
    sa_close(theme_od);
    theme_od = -1;
  }
  return changed;
}

// A face that does not open keeps the one there was.
static void theme_reload(struct theme *theme, struct ui_font *font) {
  struct theme next;
  // A file missing in the middle of a save keeps the theme there was.
  if (!theme_read(&next)) {
    return;
  }
  char font_was[THEME_FONT_MAX];
  int32_t size_was = theme->font_size;
  strcpy(font_was, theme->font);
  *theme = next;
  ui_style_from_theme(theme);
  if (0 == strcmp(font_was, theme->font)) {
    if (size_was == theme->font_size) {
      return;
    }
  }
  struct ui_font opened;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = ui_font_open_fontd(&opened, theme->font, theme->font_size))) {
    LOG("could not open %s at %dpx, keeping the old font: %s (%d)\n",
        theme->font, theme->font_size, error_name(e), e);
    return;
  }
  ui_font_close(font);
  *font = opened;
}

static bool sample(int usage) {
  struct usage_request req = {.op = USAGE_OP_SYSTEM};
  struct usage_system sys;
  size_t len;
  if (ERROR_SUCCESS !=
          fs_control_once(usage, &req, sizeof(req), &sys, sizeof(sys), &len) ||
      len != sizeof(sys)) {
    return false;
  }
  u64 count = 0, total = 0;
  req.op = USAGE_OP_PROCESSES;
  for (;;) {
    req.index = count;
    if (ERROR_SUCCESS != fs_control_once(usage, &req, sizeof(req), &reply,
                                         sizeof(reply), &len)) {
      return false;
    }
    total = reply.total;
    for (u64 i = 0; i < reply.count && count < SYSMON_PROCS_MAX; i++) {
      records[count++] = reply.records[i];
    }
    if (0 == reply.count || count >= total || count >= SYSMON_PROCS_MAX) {
      break;
    }
  }
  sysmon_model_sample(&model, &sys, records, count, total);
  return true;
}

// Has kpoll() on `kpoll_od` wake for the compositor and the theme.
static bool kpoll_watch(int kpoll_od, struct gfx_window *win) {
  int od;
  if (1 != gfx_pending_ods(win, &od, 1)) {
    LOG("no connection to the compositor\n");
    return false;
  }
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = od;
  ev.mod = KEVENT_ADD_OD;
  ev.flags = KEVENT_CAN_READ;
  ev.identifier = WAIT_COMPOSITOR;
  err_t e;
  if (ERROR_SUCCESS != (e = kpoll(kpoll_od, &ev, 1, NULL, 0))) {
    LOG("watching the compositor failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  if (-1 == theme_od) {
    return true;
  }
  memset(&ev, 0, sizeof(ev));
  ev.od = theme_od;
  ev.mod = KEVENT_ADD_OD;
  ev.flags = KEVENT_CAN_READ;
  ev.identifier = WAIT_THEME;
  if (ERROR_SUCCESS != (e = kpoll(kpoll_od, &ev, 1, NULL, 0))) {
    LOG("not following %s: %s (%d)\n", THEME_PATH, error_name(e), e);
    sa_close(theme_od);
    theme_od = -1;
  }
  return true;
}

int main(void) {
  struct gfx_window win;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = gfx_window_open(GFX_WANT_KEYBOARD | GFX_WANT_MOUSE, &win))) {
    LOG("could not open a window: %s (%d)\n", error_name(e), e);
    return 1;
  }
  UNUSED(gfx_set_title(&win, "System monitor"));

  if (ERROR_SUCCESS != (e = theme_watch(&theme_od))) {
    LOG("not following %s: %s (%d)\n", THEME_PATH, error_name(e), e);
  }
  struct theme theme;
  theme_read(&theme);
  ui_style_from_theme(&theme);

  struct ui_font font;
  if (ERROR_SUCCESS !=
      (e = ui_font_open_fontd(&font, theme.font, theme.font_size))) {
    LOG("could not open %s at %dpx: %s (%d)\n", theme.font, theme.font_size,
        error_name(e), e);
    gfx_window_close(&win);
    return 1;
  }

  sysmon_model_init(&model);
  struct ui_backend backend;
  struct backend_gfx backend_state;
  backend_gfx_init(&backend, &backend_state, &win);
  struct ui_ctx ui;
  ui_init(&ui, backend, &font);

  int kpoll_od;
  if (ERROR_SUCCESS != (e = sa_kpoll_create(&kpoll_od))) {
    LOG("kpoll_create failed: %s (%d)\n", error_name(e), e);
    goto err_font;
  }
  if (!kpoll_watch(kpoll_od, &win)) {
    goto err_kpoll;
  }

  // Redraws only after a sample, input or a theme change: nothing else moves
  // what is on screen.
  int usage = -1;
  // The first sample is due at once. Wraps if uptime is under SAMPLE_MS, and
  // the subtraction below wraps back.
  u64 last_sample = uptime_ms() - SAMPLE_MS;
  for (;;) {
    if (theme_poll(kpoll_od)) {
      theme_reload(&theme, &font);
    }
    u64 now = uptime_ms();
    if (now - last_sample >= SAMPLE_MS) {
      last_sample = now;
      if (-1 == usage) {
        const char *remainder;
        if (-1 == mount_table_resolve("/ipc/usage", &usage, &remainder) ||
            '\0' != *remainder) {
          usage = -1;
        }
      }
      if (-1 != usage && !sample(usage)) {
        usage = -1;
      }
    }
    if (!ui_begin(&ui)) {
      break;
    }
    sysmon_panel(&ui, &model);
    ui_end(&ui);

    u64 since = uptime_ms() - last_sample;
    i32 timeout_ms = since < SAMPLE_MS ? (i32)(SAMPLE_MS - since) : 0;
    i32 window_ms = gfx_wait_ms(&win);
    if (-1 != window_ms && window_ms < timeout_ms) {
      timeout_ms = window_ms;
    }
    struct kevent ev[2];
    memset(ev, 0, sizeof(ev));
    size_t n = 0;
    if (ERROR_SUCCESS != (e = kpoll(kpoll_od, ev, 2, &n, timeout_ms))) {
      LOG("kpoll failed: %s (%d)\n", error_name(e), e);
      goto err_kpoll;
    }
  }

  sa_close(kpoll_od);
  ui_font_close(&font);
  gfx_window_close(&win);
  return 0;
err_kpoll:
  sa_close(kpoll_od);
err_font:
  ui_font_close(&font);
  gfx_window_close(&win);
  return 1;
}
