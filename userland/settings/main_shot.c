// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// Renders the settings panel headlessly and writes it out as a PPM,
// optionally driving it with a scripted sequence of input first.
//
//   ./settings-shot out.ppm                 - just draw it
//   ./settings-shot out.ppm click 300 120   - click, then draw
//   ./settings-shot out.ppm type A0B0C0     - type into the focused field
#include "panel.h"

#include "../libui/backend_headless.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
  const char *out = (argc > 1) ? argv[1] : "panel.ppm";
  const char *font_path = getenv("UI_FONT")
                              ? getenv("UI_FONT")
                              : "../../thirdparty/fonts/Iosevka-Regular.ttf";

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
  struct headless_ctx *hl = backend_headless_init(&backend, 420, 460);
  struct ui_ctx ui;
  ui_init(&ui, backend, font);

  struct wm_theme theme = defaults;
  struct panel_state st;

  // An empty frame first, so widgets exist before input aims at them.
  ui_begin(&ui);
  settings_panel(&ui, &theme, &st);
  ui_end(&ui);

  for (int i = 2; i < argc;) {
    if (0 == strcmp(argv[i], "click") && i + 2 < argc) {
      backend_headless_move(hl, atoi(argv[i + 1]), atoi(argv[i + 2]));
      backend_headless_click(hl, atoi(argv[i + 1]), atoi(argv[i + 2]));
      i += 3;
    } else if (0 == strcmp(argv[i], "move") && i + 2 < argc) {
      backend_headless_move(hl, atoi(argv[i + 1]), atoi(argv[i + 2]));
      i += 3;
    } else if (0 == strcmp(argv[i], "type") && i + 1 < argc) {
      backend_headless_type(hl, argv[i + 1]);
      i += 2;
    } else if (0 == strcmp(argv[i], "back")) {
      backend_headless_key(hl, UI_KEY_BACKSPACE);
      i += 1;
    } else {
      fprintf(stderr, "unknown step '%s'\n", argv[i]);
      return 1;
    }
    ui_begin(&ui);
    settings_panel(&ui, &theme, &st);
    if (st.revert) {
      theme = defaults;
    }
    ui_end(&ui);
  }

  // One more with no input, so hover/press states settle.
  ui_begin(&ui);
  settings_panel(&ui, &theme, &st);
  ui_end(&ui);

  if (!backend_headless_write_ppm(hl, out)) {
    fprintf(stderr, "could not write %s: %s (errno %d)\n", out, strerror(errno),
            errno);
    return 1;
  }
  printf("wrote %s  (desktop=%06X title_bg=%06X)\n", out,
         theme.desktop & 0xFFFFFF, theme.title_bg & 0xFFFFFF);
  return 0;
}
