// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "panel.h"

#include "../libtheme/theme.h"
#include "../libui/backend_gfx.h"

#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <mount_table.h>
#include <string.h>
#include <sys/uptime.h>
#include <sys/usageproto.h>
#include <unistd.h>

#define LOG(fmt, ...) logmsg("sysmon", fmt, ##__VA_ARGS__)

#define SAMPLE_MS 1000

static struct sysmon_model model;
static struct usage_process records[SYSMON_PROCS_MAX];
static struct usage_processes_reply reply;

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

int main(void) {
  struct gfx_window win;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = gfx_window_open(GFX_WANT_KEYBOARD | GFX_WANT_MOUSE, &win))) {
    LOG("could not open a window: %s (%d)\n", error_name(e), e);
    return 1;
  }
  UNUSED(gfx_set_title(&win, "System monitor"));
  gfx_set_target_fps(&win, 20);

  struct theme theme;
  struct theme_msgs msgs;
  theme_load(THEME_PATH, &theme, &msgs);
  for (int i = 0; i < msgs.count; i++) {
    LOG("theme: %s\n", msgs.line[i]);
  }
  if (msgs.dropped > 0) {
    LOG("theme: %d more problems in %s\n", msgs.dropped, THEME_PATH);
  }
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

  int usage = -1;
  u64 last_sample = 0;
  for (;;) {
    u64 now = uptime_ms();
    if (!model.have_sample || now - last_sample >= SAMPLE_MS) {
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
  }

  ui_font_close(&font);
  gfx_window_close(&win);
  return 0;
}
