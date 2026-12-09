// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "panel.h"

#include <stdio.h>

void settings_panel(struct ui_ctx *ui, struct wm_theme *theme,
                    struct panel_state *st) {
  st->changed = false;
  st->apply = false;
  st->revert = false;

  ui_label(ui, "Desktop colours");
  ui_spacer(ui, 2);

  // The list takes whatever the Apply/Revert row below leaves.
  int footer = ui_font_height(ui->font) + 24;
  int list_h = ui->fb_h - ui->cursor_y - footer;
  if (list_h < 60) {
    list_h = 60;
  }

  ui_scroll_begin(ui, UI_ID, list_h);
#define FIELD(name, label)                                                     \
  if (ui_hex_field(ui, UI_IDX(__COUNTER__), label, &theme->name)) {            \
    st->changed = true;                                                        \
  }
  THEME_FIELDS(FIELD)
#undef FIELD
  ui_scroll_end(ui);

  ui_spacer(ui, 4);
  if (ui_button(ui, UI_ID, "Apply")) {
    st->apply = true;
  }
  ui_same_line(ui);
  if (ui_button(ui, UI_ID, "Revert")) {
    st->revert = true;
  }
}
