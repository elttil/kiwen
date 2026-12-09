// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/shm.h>
#include <sys/framebuffer.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../libgfx/gfx_screen.h"

#define LOG(fmt, ...) logmsg("fbd", fmt, ##__VA_ARGS__)

// The firmware framebuffer as a display host (see gfx_screen.h). It cannot
// flip, so every present is a copy from the front buffer to the screen.

static u8 *fb;
static u32 fb_pitch;
static struct gfx_screen screen;
static u32 last_seq = 0;
static u32 shown_index = 0;

static bool cursor_shown = false;
static i32 cursor_x, cursor_y;
static struct gfx_cursor cursor;

static void clip_square(i32 x, i32 y, u32 size, i32 *x0, i32 *y0, i32 *x1,
                        i32 *y1) {
  struct gfx_frame_header *h = screen.frame;
  *x0 = x - (i32)size / 2;
  *y0 = y - (i32)size / 2;
  *x1 = *x0 + (i32)size;
  *y1 = *y0 + (i32)size;
  *x0 = *x0 < 0 ? 0 : *x0;
  *y0 = *y0 < 0 ? 0 : *y0;
  *x1 = *x1 > (i32)h->width ? (i32)h->width : *x1;
  *y1 = *y1 > (i32)h->height ? (i32)h->height : *y1;
}

static void draw_cursor(void) {
  i32 x0, y0, x1, y1;
  clip_square(cursor_x, cursor_y, cursor.size, &x0, &y0, &x1, &y1);
  for (i32 y = y0; y < y1; y++) {
    u32 *row = (u32 *)(fb + (size_t)y * fb_pitch);
    for (i32 x = x0; x < x1; x++) {
      row[x] = cursor.colour;
    }
  }
}

// Frames never contain the pointer, so the last one shown is what is under it.
static void erase_cursor(void) {
  struct gfx_frame_header *h = screen.frame;
  i32 x0, y0, x1, y1;
  clip_square(cursor_x, cursor_y, cursor.size, &x0, &y0, &x1, &y1);
  u8 *src = (u8 *)gfx_buffer(h, shown_index);
  for (i32 y = y0; y < y1; y++) {
    memcpy(fb + (size_t)y * fb_pitch + (size_t)x0 * 4,
           src + (size_t)y * h->pitch + (size_t)x0 * 4, (size_t)(x1 - x0) * 4);
  }
}

static void fbd_cursor(i32 x, i32 y, const struct gfx_cursor *c) {
  if (cursor_shown) {
    erase_cursor();
  }
  cursor_x = x;
  cursor_y = y;
  cursor = *c;
  cursor.size = cursor.size > 64 ? 64 : cursor.size;
  cursor_shown = true;
  draw_cursor();
}

static void fbd_present(u32 index, const struct gfx_damage *damage, u32 seq) {
  struct gfx_frame_header *h = screen.frame;
  i32 x0 = 0, y0 = 0, x1 = (i32)h->width, y1 = (i32)h->height;
  if (seq == last_seq + 1 && damage->x0 < damage->x1) {
    x0 = damage->x0 < 0 ? 0 : damage->x0;
    y0 = damage->y0 < 0 ? 0 : damage->y0;
    x1 = damage->x1 > x1 ? x1 : damage->x1;
    y1 = damage->y1 > y1 ? y1 : damage->y1;
  }
  last_seq = seq;
  shown_index = index;

  u8 *src = (u8 *)gfx_buffer(h, index);
  for (i32 y = y0; y < y1; y++) {
    memcpy(fb + (size_t)y * fb_pitch + (size_t)x0 * 4,
           src + (size_t)y * h->pitch + (size_t)x0 * 4,
           (size_t)(x1 - x0) * 4);
  }
  if (cursor_shown) {
    draw_cursor();
  }
  gfx_screen_presented(seq);
}

int main(int argc, char **argv) {
  if (argc < 3) {
    printf("usage: %s <serve-path> <framebuffer-path>\n",
           argc > 0 ? argv[0] : "fbd");
    return 1;
  }

  LOG("started\n");

  int serve_reader, framebuffer;
  if (-1 == mount_table_resolve(argv[1], &serve_reader, NULL) ||
      -1 == mount_table_resolve(argv[2], &framebuffer, NULL)) {
    LOG("one of our expected capabilities isn't in our mount table: %s "
        "(errno %d)\n",
        strerror(errno), errno);
    return 1;
  }

  u32 width, height;
  u8 bpp;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_framebuffer_get_info(
                            framebuffer, &width, &height, &bpp, &fb_pitch))) {
    LOG("framebuffer_get_info failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  size_t fb_size = ((size_t)fb_pitch * height + 0xFFF) & ~(size_t)0xFFF;
  if (ERROR_SUCCESS !=
      (e = sa_mmap(NULL, fb_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                   framebuffer, 0, (void **)&fb))) {
    LOG("framebuffer mmap failed: %s (%d)\n", error_name(e), e);
    return 1;
  }

  u64 size = gfx_frame_bytes(width, height);
  int frame_od;
  if (ERROR_SUCCESS != (e = sa_shm_create(size, &frame_od)) ||
      ERROR_SUCCESS !=
          (e = sa_mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, frame_od,
                       0, (void **)&screen.frame))) {
    LOG("frame alloc failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  memset(screen.frame, 0, size);
  screen.frame->magic = GFX_FRAME_MAGIC;
  screen.frame->version = GFX_FRAME_VERSION;
  screen.frame->width = width;
  screen.frame->height = height;
  screen.frame->pitch = width * 4;
  screen.frame->flags = GFX_FRAME_PRESENT | GFX_FRAME_CURSOR;
  screen.frame_od = frame_od;
  screen.present = fbd_present;
  screen.cursor = fbd_cursor;

  LOG("serving '%s', %ux%u\n", argv[1], width, height);

  gfx_screen_run(serve_reader, &screen, NULL);
}
