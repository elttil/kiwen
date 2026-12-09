// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef BACKEND_SDL2_H
#define BACKEND_SDL2_H
#include "ui.h"

// Host-only.
bool backend_sdl2_init(struct ui_backend *out, const char *title, int w,
                       int h);

#endif // BACKEND_SDL2_H
