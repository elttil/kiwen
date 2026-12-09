// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef GFX_SCREEN_H
#define GFX_SCREEN_H
#include <error.h>
#include <stddef.h>
#include <sys/gfxproto.h>
#include <typedefs.h>

// The host side of gfxproto for a display driver: one window, the screen,
// claimed by one client at a time. "keyboard"/"mouse" are not served here;
// guisetup answers those itself.

struct gfx_screen {
  int frame_od;                   // handed out for every "frame" open
  struct gfx_frame_header *frame; // this process's own mapping of it
  // A WM_REQ_PRESENT arrived: frame->front_index names the new frame. The
  // host calls gfx_screen_presented(seq) once it is done with the old one.
  void (*present)(u32 index, const struct gfx_damage *damage, u32 seq);
  // Optional; set GFX_FRAME_CURSOR alongside it.
  void (*cursor)(i32 x, i32 y, const struct gfx_cursor *cursor);
  // Optional: reads on the top-level connection itself.
  err_t (*read)(void *buf, size_t count, size_t offset, size_t *out_len);
};

void gfx_screen_presented(u32 seq);

// Never returns. `poll` is fs_server_run's, may be NULL.
void gfx_screen_run(int serve_reader, struct gfx_screen *screen,
                    void (*poll)(void));

#endif // GFX_SCREEN_H
