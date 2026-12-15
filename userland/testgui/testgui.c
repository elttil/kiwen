// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <log.h>
#include <stdio.h>
#include <unistd.h>

#include "../libgfx/gfx_client.h"

#define LOG(fmt, ...) logmsg("testgui", fmt, ##__VA_ARGS__)

static int clampi(int v, int lo, int hi) {
  if (hi < lo) {
    return lo;
  }
  return v < lo ? lo : (v > hi ? hi : v);
}

static void fill_rect(u32 *px, u32 fb_w, u32 fb_h, int x, int y, int w, int h,
                      u32 color) {
  if (x < 0) {
    w += x;
    x = 0;
  }
  if (y < 0) {
    h += y;
    y = 0;
  }
  if (x + w > (int)fb_w) {
    w = (int)fb_w - x;
  }
  if (y + h > (int)fb_h) {
    h = (int)fb_h - y;
  }
  if (w <= 0 || h <= 0) {
    return;
  }
  for (int row = y; row < y + h; row++) {
    for (int col = x; col < x + w; col++) {
      px[(size_t)row * fb_w + (size_t)col] = color;
    }
  }
}

// Draws the whole frame: each buffer is only touched every other frame.
static void draw_frame(u32 *px, u32 width, u32 height, int bx, int by,
                       int box) {
  fill_rect(px, width, height, 0, 0, (int)width, (int)height, 0xFF202830);
  fill_rect(px, width, height, (int)width / 8, (int)height / 8, (int)width / 4,
            (int)height / 4, 0xFFE06C75);
  fill_rect(px, width, height, (int)width / 2, (int)height / 8, (int)width / 4,
            (int)height / 4, 0xFF61AFEF);
  fill_rect(px, width, height, (int)width / 4, (int)height / 2, (int)width / 2,
            (int)height / 4, 0xFF98C379);
  fill_rect(px, width, height, bx, by, box, box, 0xFFD19A66);
}

int main(void) {
  LOG("started\n");

  struct gfx_window win;
  err_t err = gfx_window_open(0, &win);
  if (ERROR_SUCCESS != err) {
    LOG("could not open a window: %s (%d)\n", error_name(err), err);
    return 1;
  }
  UNUSED(gfx_set_title(&win, "testgui"));

  LOG("got %ux%u frame, drawing\n", win.width, win.height);

  int box = (int)((win.width < win.height ? win.width : win.height) / 10);
  if (box < 8) {
    box = 8;
  }
  int bx = 0, by = 0;
  int dx = 4, dy = 3;

  // gfx_poll() as the loop condition is what makes the close button work.
  while (gfx_poll(&win)) {
    if (gfx_take_resized(&win)) {
      box = (int)((win.width < win.height ? win.width : win.height) / 10);
      if (box < 8) {
        box = 8;
      }
      bx = clampi(bx, 0, (int)win.width - box);
      by = clampi(by, 0, (int)win.height - box);
      LOG("resized to %ux%u\n", win.width, win.height);
    }

    bx += dx;
    by += dy;
    if (bx <= 0 || bx + box >= (int)win.width) {
      dx = -dx;
      bx += dx;
    }
    if (by <= 0 || by + box >= (int)win.height) {
      dy = -dy;
      by += dy;
    }

    draw_frame(gfx_begin_frame(&win), win.width, win.height, bx, by, box);
    gfx_end_frame(&win);

    msleep(16);
  }

  LOG("closing\n");
  gfx_window_close(&win);
  return 0;
}
