// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// Host build of the settings panel, on SDL2 with a local theme.
#include "panel.h"

#include "../libui/backend_sdl2.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void *read_file(const char *path, size_t *out_len) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    return NULL;
  }
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  void *buf = malloc((size_t)n);
  if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
    free(buf);
    fclose(f);
    return NULL;
  }
  fclose(f);
  *out_len = (size_t)n;
  return buf;
}

static const struct wm_theme defaults = {
    .desktop = 0xFF1E1E1E,
    .cursor = 0xFFFFFF00,
    .border = 0xFF222121,
    .title_bg = 0xFFA39D80,
    .title_bg_unfocused = 0xFF6E6A5A,
    .title_text = 0xFFCECAB7,
    .title_text_unfocused = 0xFF9A9684,
    .bevel_light = 0xFFD1CCB9,
    .bevel_dark = 0xFF454030,
    .bevel_light_unfocused = 0xFF8C8878,
    .bevel_dark_unfocused = 0xFF3A382F,
    .button_glyph = 0xFFDCD8C6,
    .button_hover_bg = 0xFFB9B396,
    .resize_left = 0xFF3D3C3F,
    .resize_right = 0xFFB2B2B6,
    .resize_groove_dark = 0xFF2A2A2C,
    .resize_groove_light = 0xFFD8D8DC,
    .resize_outline = 0xFFD1CCB9,
};

int main(int argc, char **argv) {
  const char *font_path = (argc > 1)
                              ? argv[1]
                              : "thirdparty/fonts/Iosevka-Regular.ttf";
  size_t ttf_len;
  void *ttf = read_file(font_path, &ttf_len);
  if (!ttf) {
    fprintf(stderr, "could not read %s: %s (errno %d)\n", font_path,
            strerror(errno), errno);
    return 1;
  }
  struct ui_font font_storage;
  struct ui_font *font = &font_storage;
  err_t e;
  if (ERROR_SUCCESS != (e = ui_font_load(font, ttf, ttf_len, 15))) {
    fprintf(stderr, "could not load the font: error %d\n", e);
    return 1;
  }

  struct ui_backend backend;
  if (!backend_sdl2_init(&backend, "Salsola settings", 420, 460)) {
    return 1;
  }

  struct ui_ctx ui;
  ui_init(&ui, backend, font);

  struct wm_theme theme = defaults;
  for (;;) {
    if (!ui_begin(&ui)) {
      break;
    }
    struct panel_state st;
    settings_panel(&ui, &theme, &st);
    if (st.revert) {
      theme = defaults;
    }
    if (st.apply) {
      printf("apply: desktop=%06X title=%06X border=%06X\n",
             theme.desktop & 0xFFFFFF, theme.title_bg & 0xFFFFFF,
             theme.border & 0xFFFFFF);
    }
    ui_end(&ui);
    usleep(16000);
  }
  return 0;
}
