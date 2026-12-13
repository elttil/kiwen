// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef UI_WINDOW_H
#define UI_WINDOW_H
#include "ui.h"

// One window on whichever backend the program is linked with: backend_gfx.c
// on Salsola, backend_sdl2.c on a host. Optional - ui_init() takes any
// struct ui_backend.

struct ui_window_opts {
  int width, height; // 0 leaves it to the backend; backend_gfx.c ignores both
  const char *title; // NULL for none
};

// Takes the options libui handles out of argv, leaving the program's own
// arguments in order: --width N, --height N, --width=N, --height=N. Stops at
// "--", which stays in argv. False on a malformed value.
bool ui_window_parse_args(struct ui_window_opts *opts, int *argc, char **argv);

#ifdef __salsola__
#include "backend_gfx.h"

struct ui_window {
  struct gfx_window win;
  struct backend_gfx state;
  struct ui_backend backend;
};
#else
struct sdl_ctx;

struct ui_window {
  struct sdl_ctx *c;
  struct ui_backend backend;
};
#endif

// Initialises *w in place. It must not move while open: the backend points
// into it.
err_t ui_window_open(struct ui_window *w, const struct ui_window_opts *opts);
void ui_window_close(struct ui_window *w);
bool ui_window_set_title(struct ui_window *w, const char *title);
// For ui_init(); valid until ui_window_close().
struct ui_backend ui_window_backend(struct ui_window *w);
// True once whoever owns the screen has asked the window to go away.
bool ui_window_closed(const struct ui_window *w);

#endif // UI_WINDOW_H
