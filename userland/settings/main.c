// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "panel.h"

#include "../libui/backend_gfx.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <log.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LOG(fmt, ...) logmsg("settings", fmt, ##__VA_ARGS__)

#define SETTINGS_FACE "Iosevka-Regular.ttf"
#define SETTINGS_FONT_PX 15

static int theme_fd = -1;

static bool theme_load(struct wm_theme *out) {
  if (-1 == theme_fd) {
    LOG("could not read the current theme: read-only\n");
    return false;
  }
  ssize_t n = read(theme_fd, out, sizeof(*out));
  if (-1 == n) {
    LOG("could not read the current theme: %s (errno %d)\n", strerror(errno),
        errno);
    return false;
  }
  if ((ssize_t)sizeof(*out) != n) {
    LOG("could not read the current theme: got %ld of %lu bytes\n", (long)n,
        (unsigned long)sizeof(*out));
    return false;
  }
  return true;
}

static bool theme_store(const struct wm_theme *t) {
  if (-1 == theme_fd) {
    LOG("could not write the theme: read-only\n");
    return false;
  }
  ssize_t n = write(theme_fd, t, sizeof(*t));
  if (-1 == n) {
    LOG("could not write the theme: %s (errno %d)\n", strerror(errno), errno);
    return false;
  }
  if ((ssize_t)sizeof(*t) != n) {
    LOG("could not write the theme: wrote %ld of %lu bytes\n", (long)n,
        (unsigned long)sizeof(*t));
    return false;
  }
  return true;
}

int main(void) {
  LOG("started\n");

  struct gfx_window win;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = gfx_window_open(GFX_WANT_KEYBOARD | GFX_WANT_MOUSE, &win))) {
    LOG("could not open a window: %s (%d)\n", error_name(e), e);
    return 1;
  }
  UNUSED(gfx_set_title(&win, "settings"));
  gfx_set_target_fps(&win, 30);

  struct ui_font font;
  if (ERROR_SUCCESS !=
      (e = ui_font_open_fontd(&font, SETTINGS_FACE, SETTINGS_FONT_PX))) {
    LOG("could not open %s at %dpx: %s (%d)\n", SETTINGS_FACE,
        SETTINGS_FONT_PX, error_name(e), e);
    gfx_window_close(&win);
    return 1;
  }
  LOG("font: %s at %dpx\n", SETTINGS_FACE, SETTINGS_FONT_PX);

  theme_fd = open("/graphics/wm/theme", O_RDWR);
  if (-1 == theme_fd) {
    LOG("no desktop control capability: %s (errno %d) - running read-only\n",
        strerror(errno), errno);
  }

  struct wm_theme theme;
  memset(&theme, 0, sizeof(theme));
  theme_load(&theme);
  // Revert restores the theme as it was at startup, not a compiled-in default.
  struct wm_theme original = theme;

  struct ui_backend backend;
  struct backend_gfx backend_state;
  backend_gfx_init(&backend, &backend_state, &win);
  struct ui_ctx ui;
  ui_init(&ui, backend, &font);

  LOG("running at %ux%u\n", win.width, win.height);

  for (;;) {
    if (!ui_begin(&ui)) {
      break;
    }
    struct panel_state st;
    settings_panel(&ui, &theme, &st);
    if (st.revert) {
      theme = original;
    }
    // Applied on every edit, so the desktop follows the digits as typed.
    if (st.changed || st.apply || st.revert) {
      theme_store(&theme);
    }
    ui_end(&ui);
  }

  LOG("closing\n");
  ui_font_close(&font);
  if (-1 != theme_fd) {
    close(theme_fd);
  }
  gfx_window_close(&win);
  return 0;
}
