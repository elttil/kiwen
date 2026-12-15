// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef THEME_H
#define THEME_H
#include <stdbool.h>
#include <stdint.h>

#define THEME_PATH "/share/theme"
#define THEME_FONT_MAX 64
#define THEME_WALLPAPER_MAX 128
#define THEME_MSG_MAX 8
#define THEME_MSG_LEN 128

// Colours are 0xAARRGGBB with alpha 0xff. Lengths are in pixels.
struct theme {
  uint32_t color_bg, color_surface, color_overlay, color_fg, color_dim,
      color_accent;

  char font[THEME_FONT_MAX];
  int32_t font_size;

  uint32_t desktop;
  char wallpaper[THEME_WALLPAPER_MAX];

  int32_t window_gap_inner, window_gap_outer;
  int32_t window_border, window_radius;
  // How far a window's shadow reaches past its edge, and how dark it is
  // right at the edge, in percent.
  int32_t window_shadow, window_shadow_opacity;
  // How much darker an unfocused window is drawn, in percent.
  int32_t window_dim;
  uint32_t window_border_focus, window_border_normal;

  int32_t bar_margin, bar_radius;
  int32_t bar_font_size;
  // The thickness of the outline round each part of the bar.
  int32_t bar_border;
  // 1 to show the clock's seconds, and 1 to show empty workspaces.
  int32_t bar_clock_seconds, bar_workspaces_empty;
  int32_t bar_padding_x, bar_padding_y;
  int32_t bar_spacing, bar_pill_radius;
  uint32_t bar_bg, bar_fg;
  uint32_t bar_current_bg, bar_current_fg;
  uint32_t bar_occupied_bg, bar_occupied_fg;
  // An empty workspace's digit, and the clock's time of day.
  uint32_t bar_empty_fg, bar_time_fg;
  uint32_t bar_border_color;

  int32_t terminal_padding;
  // Pixels between one line of text and the next.
  int32_t terminal_line_gap;
  uint32_t terminal_bg, terminal_fg, terminal_cursor;
  uint32_t terminal_colors[16];

  uint32_t ui_window, ui_text, ui_text_dim;
  uint32_t ui_control, ui_control_hot, ui_control_active;
  uint32_t ui_bevel_light, ui_bevel_dark, ui_focus;
};

// What was wrong with the file, one line each. `dropped` counts the ones
// past THEME_MSG_MAX.
struct theme_msgs {
  int count;
  int dropped;
  char line[THEME_MSG_MAX][THEME_MSG_LEN];
};

// Fills `out` from the file at `path` laid over the built-in theme. A key the
// file leaves out takes the value of the key it falls back to, or the
// built-in one. A bad line is reported in `msgs` and otherwise ignored.
// False, with `out` the built-in theme, when the file could not be opened.
bool theme_load(const char *path, struct theme *out, struct theme_msgs *msgs);

#endif // THEME_H
