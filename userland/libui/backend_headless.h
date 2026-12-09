// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef BACKEND_HEADLESS_H
#define BACKEND_HEADLESS_H
#include "ui.h"

struct headless_ctx;

// A window-less backend: renders to memory, dumps PPM, and takes its
// input from whatever the caller posts.
struct headless_ctx *backend_headless_init(struct ui_backend *out, int w,
                                           int h);
void backend_headless_post(struct headless_ctx *c, struct ui_event ev);
void backend_headless_move(struct headless_ctx *c, int x, int y);
void backend_headless_click(struct headless_ctx *c, int x, int y);
void backend_headless_type(struct headless_ctx *c, const char *s);
void backend_headless_key(struct headless_ctx *c, int key);
bool backend_headless_write_ppm(struct headless_ctx *c, const char *path);

#endif // BACKEND_HEADLESS_H
