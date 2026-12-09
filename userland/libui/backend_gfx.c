// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// Salsola backend: a libui surface is a libgfx window's shared buffer.
#include "backend_gfx.h"
#include "ui_window.h"

#include <stdlib.h>
#include <string.h>

static void push(struct backend_gfx *c, struct ui_event e) {
  if (c->q_len < BACKEND_GFX_EVQ_MAX) {
    c->q[c->q_len++] = e;
  }
}

static int named_key(u8 key) {
  switch (key) {
  case KEY_UP: return UI_KEY_UP;
  case KEY_DOWN: return UI_KEY_DOWN;
  case KEY_LEFT: return UI_KEY_LEFT;
  case KEY_RIGHT: return UI_KEY_RIGHT;
  case KEY_HOME: return UI_KEY_HOME;
  case KEY_END: return UI_KEY_END;
  case KEY_PAGE_UP: return UI_KEY_PAGE_UP;
  case KEY_PAGE_DOWN: return UI_KEY_PAGE_DOWN;
  default: return 0;
  }
}

static ui_color *gfx_ui_begin(void *vctx, int *out_w, int *out_h) {
  struct backend_gfx *c = vctx;

  // First, before anything reads the buffer: a resize swaps it here.
  if (!gfx_poll(c->win)) {
    c->closed = true;
    return NULL;
  }

  c->q_len = 0;
  c->q_pos = 0;

  struct mouse_event m;
  while (gfx_next_mouse(c->win, &m)) {
    bool left = (m.buttons & 1) != 0;
    bool right = (m.buttons & 2) != 0;
    struct ui_event e;
    memset(&e, 0, sizeof(e));
    e.x = m.x;
    e.y = m.y;
    e.type = UI_EVENT_MOUSE_MOVE;
    if (left != c->prev_left) {
      e.type = left ? UI_EVENT_MOUSE_DOWN : UI_EVENT_MOUSE_UP;
      e.button = UI_BUTTON_LEFT;
      c->prev_left = left;
      push(c, e);
    }
    if (right != c->prev_right) {
      e.type = right ? UI_EVENT_MOUSE_DOWN : UI_EVENT_MOUSE_UP;
      e.button = UI_BUTTON_RIGHT;
      c->prev_right = right;
      push(c, e);
    }
    if (UI_EVENT_MOUSE_MOVE == e.type) {
      push(c, e);
    }
  }

  struct key_event k;
  while (gfx_next_key(c->win, &k)) {
    if (k.release) {
      continue;
    }
    struct ui_event e;
    memset(&e, 0, sizeof(e));
    int named = named_key(k.key);
    if (0 != named) {
      e.type = UI_EVENT_KEY;
      e.key = named;
    } else if ('\x1B' == k.c) {
      e.type = UI_EVENT_KEY;
      e.key = UI_KEY_ESCAPE;
    } else if ('\n' == k.c) {
      e.type = UI_EVENT_KEY;
      e.key = UI_KEY_ENTER;
    } else if (8 == k.c) {
      e.type = UI_EVENT_KEY;
      e.key = UI_KEY_BACKSPACE;
    } else if ('\t' == k.c) {
      e.type = UI_EVENT_KEY;
      e.key = UI_KEY_TAB;
    } else if (k.c >= ' ' && k.c <= '~') {
      e.type = UI_EVENT_TEXT;
      e.ch = k.c;
    } else {
      continue;
    }
    push(c, e);
  }

  *out_w = (int)c->win->width;
  *out_h = (int)c->win->height;
  return gfx_begin_frame(c->win);
}

static void gfx_ui_end(void *vctx) {
  struct backend_gfx *c = vctx;
  gfx_end_frame(c->win);
}

static bool gfx_ui_next_event(void *vctx, struct ui_event *out) {
  struct backend_gfx *c = vctx;
  if (c->q_pos >= c->q_len) {
    return false;
  }
  *out = c->q[c->q_pos++];
  return true;
}

void backend_gfx_init(struct ui_backend *out, struct backend_gfx *state,
                      struct gfx_window *win) {
  memset(state, 0, sizeof(*state));
  state->win = win;
  out->begin_frame = gfx_ui_begin;
  out->end_frame = gfx_ui_end;
  out->next_event = gfx_ui_next_event;
  out->ctx = state;
}

bool backend_gfx_closed(const struct backend_gfx *state) {
  return state->closed;
}

// --- ui_window ---

err_t ui_window_open(struct ui_window *w, const struct ui_window_opts *opts) {
  memset(w, 0, sizeof(*w));
  err_t e;
  if (ERROR_SUCCESS !=
      (e = gfx_window_open(GFX_WANT_KEYBOARD | GFX_WANT_MOUSE, &w->win))) {
    return e;
  }
  if (opts->width > 0 || opts->height > 0) {
    u32 width = opts->width > 0 ? (u32)opts->width : w->win.width;
    u32 height = opts->height > 0 ? (u32)opts->height : w->win.height;
    UNUSED(gfx_window_set_size(&w->win, width, height));
  }
  if (opts->title) {
    UNUSED(gfx_set_title(&w->win, opts->title));
  }
  backend_gfx_init(&w->backend, &w->state, &w->win);
  return ERROR_SUCCESS;
}

void ui_window_close(struct ui_window *w) {
  gfx_window_close(&w->win);
}

bool ui_window_set_title(struct ui_window *w, const char *title) {
  return ERROR_SUCCESS == gfx_set_title(&w->win, title);
}

struct ui_backend ui_window_backend(struct ui_window *w) { return w->backend; }

bool ui_window_closed(const struct ui_window *w) {
  return backend_gfx_closed(&w->state);
}
