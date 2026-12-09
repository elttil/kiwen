// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// A backend with no window: renders into memory and writes a PPM.
#include "backend_headless.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EVQ_MAX 256

struct headless_ctx {
  ui_color *pixels;
  int w, h;
  struct ui_event q[EVQ_MAX];
  int q_len, q_pos;
};

static ui_color *hl_begin(void *vctx, int *out_w, int *out_h) {
  struct headless_ctx *c = vctx;
  c->q_pos = 0;
  *out_w = c->w;
  *out_h = c->h;
  return c->pixels;
}

static void hl_end(void *vctx) {
  struct headless_ctx *c = vctx;
  // Each event belongs to one frame, or a posted press would stay held.
  c->q_len = 0;
}

static bool hl_next_event(void *vctx, struct ui_event *out) {
  struct headless_ctx *c = vctx;
  if (c->q_pos >= c->q_len) {
    return false;
  }
  *out = c->q[c->q_pos++];
  return true;
}

struct headless_ctx *backend_headless_init(struct ui_backend *out, int w,
                                           int h) {
  struct headless_ctx *c = calloc(1, sizeof(*c));
  if (!c) {
    return NULL;
  }
  c->w = w;
  c->h = h;
  c->pixels = calloc((size_t)w * h, sizeof(ui_color));
  if (!c->pixels) {
    free(c);
    return NULL;
  }
  out->begin_frame = hl_begin;
  out->end_frame = hl_end;
  out->next_event = hl_next_event;
  out->ctx = c;
  return c;
}

void backend_headless_post(struct headless_ctx *c, struct ui_event ev) {
  if (c->q_len < EVQ_MAX) {
    c->q[c->q_len++] = ev;
  }
}

void backend_headless_move(struct headless_ctx *c, int x, int y) {
  struct ui_event e = {.type = UI_EVENT_MOUSE_MOVE, .x = x, .y = y};
  backend_headless_post(c, e);
}

void backend_headless_click(struct headless_ctx *c, int x, int y) {
  struct ui_event d = {.type = UI_EVENT_MOUSE_DOWN, .x = x, .y = y};
  struct ui_event u = {.type = UI_EVENT_MOUSE_UP, .x = x, .y = y};
  backend_headless_post(c, d);
  backend_headless_post(c, u);
}

void backend_headless_type(struct headless_ctx *c, const char *s) {
  for (int i = 0; s[i]; i++) {
    struct ui_event e = {.type = UI_EVENT_TEXT, .ch = s[i]};
    backend_headless_post(c, e);
  }
}

void backend_headless_key(struct headless_ctx *c, int key) {
  struct ui_event e = {.type = UI_EVENT_KEY, .key = key};
  backend_headless_post(c, e);
}

bool backend_headless_write_ppm(struct headless_ctx *c, const char *path) {
  FILE *f = fopen(path, "wb");
  if (!f) {
    return false;
  }
  fprintf(f, "P6\n%d %d\n255\n", c->w, c->h);
  for (int i = 0; i < c->w * c->h; i++) {
    ui_color p = c->pixels[i];
    unsigned char rgb[3] = {(unsigned char)(p >> 16), (unsigned char)(p >> 8),
                            (unsigned char)p};
    fwrite(rgb, 1, 3, f);
  }
  fclose(f);
  return true;
}
