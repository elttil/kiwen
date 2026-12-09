// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef BACKEND_GFX_H
#define BACKEND_GFX_H
#include "../libgfx/gfx_client.h"
#include "ui.h"

#define BACKEND_GFX_EVQ_MAX 64

// Caller-held, so a program can drive more than one window.
struct backend_gfx {
  struct gfx_window *win;
  struct ui_event q[BACKEND_GFX_EVQ_MAX];
  int q_len, q_pos;
  // wmx reports button state, libui wants edges.
  bool prev_left;
  bool prev_right;
  bool closed;
};

// Binds a libui context to an already-open libgfx window. `state` must
// outlive the ui_backend it fills in.
void backend_gfx_init(struct ui_backend *out, struct backend_gfx *state,
                      struct gfx_window *win);

// True once the window manager has asked this window to close, which is
// why ui_begin() returned false.
bool backend_gfx_closed(const struct backend_gfx *state);

#endif // BACKEND_GFX_H
