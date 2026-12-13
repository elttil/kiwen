// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef THEME_FIELDS_H
#define THEME_FIELDS_H
#include <typedefs.h>

// A desktop palette, every field 0xAARRGGBB with alpha not blended.
struct wm_theme {
  u32 desktop;
  u32 cursor;

  u32 border; // 1px outline around the whole frame

  u32 title_bg;
  u32 title_bg_unfocused;
  u32 title_text;
  u32 title_text_unfocused;

  // Light on the top/left edge, dark on the bottom/right.
  u32 bevel_light;
  u32 bevel_dark;
  u32 bevel_light_unfocused;
  u32 bevel_dark_unfocused;

  u32 button_glyph;
  u32 button_hover_bg;

  // Left-to-right gradient across the resize bar.
  u32 resize_left;
  u32 resize_right;
  // The groove between the bar's drag handles: one dark pixel, one light.
  u32 resize_groove_dark;
  u32 resize_groove_light;
  // The outline dragged during a resize.
  u32 resize_outline;
};

// The fields of struct wm_theme with their labels, in presentation order.
#define THEME_FIELDS(X)                                                        \
  X(desktop, "Desktop background")                                             \
  X(cursor, "Cursor")                                                          \
  X(border, "Window border")                                                   \
  X(title_bg, "Title bar")                                                     \
  X(title_bg_unfocused, "Title bar (unfocused)")                               \
  X(title_text, "Title text")                                                  \
  X(title_text_unfocused, "Title text (unfocused)")                            \
  X(bevel_light, "Bevel light")                                                \
  X(bevel_dark, "Bevel dark")                                                  \
  X(bevel_light_unfocused, "Bevel light (unfocused)")                          \
  X(bevel_dark_unfocused, "Bevel dark (unfocused)")                            \
  X(button_glyph, "Close glyph")                                               \
  X(button_hover_bg, "Close button hover")                                     \
  X(resize_left, "Resize bar, left")                                           \
  X(resize_right, "Resize bar, right")                                         \
  X(resize_groove_dark, "Resize groove dark")                                  \
  X(resize_groove_light, "Resize groove light")                                \
  X(resize_outline, "Resize outline")

#endif // THEME_FIELDS_H
