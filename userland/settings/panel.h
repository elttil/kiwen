// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef PANEL_H
#define PANEL_H
#include <sys/gfxproto.h>

#include "../libui/theme_fields.h"
#include "../libui/ui.h"

struct panel_state {
  bool changed; // a field was edited this frame
  bool apply;   // Apply was clicked
  bool revert;  // Revert was clicked
};

// One frame of the settings panel, on whatever backend `ui` has.
void settings_panel(struct ui_ctx *ui, struct wm_theme *theme,
                    struct panel_state *st);

#endif // PANEL_H
