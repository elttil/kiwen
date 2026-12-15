// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/framebuffer.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <unistd.h>

#include "../libdisplay/display_server.h"

#define LOG(fmt, ...) logmsg("fbd", fmt, ##__VA_ARGS__)

// The firmware framebuffer as a display driver (see display_server.h). It
// cannot flip, so every present is a copy from the buffer to the screen.

static u8 *fb;
static u32 fb_pitch;
static struct display_server screen;
// This process's own mapping of each buffer, by index; NULL for none.
static u8 **buffers;
static u32 n_buffers = 0;
// The index of the buffer shown, -1 before the first present.
static i64 shown_index = -1;

static bool cursor_shown = false;
static struct display_cursor cursor;

static void clip_square(i32 x, i32 y, u32 size, i32 *x0, i32 *y0, i32 *x1,
                        i32 *y1) {
  *x0 = x - (i32)size / 2;
  *y0 = y - (i32)size / 2;
  *x1 = *x0 + (i32)size;
  *y1 = *y0 + (i32)size;
  *x0 = *x0 < 0 ? 0 : *x0;
  *y0 = *y0 < 0 ? 0 : *y0;
  *x1 = *x1 > (i32)screen.info.width ? (i32)screen.info.width : *x1;
  *y1 = *y1 > (i32)screen.info.height ? (i32)screen.info.height : *y1;
}

static void draw_cursor(void) {
  i32 x0, y0, x1, y1;
  clip_square(cursor.x, cursor.y, cursor.size, &x0, &y0, &x1, &y1);
  for (i32 y = y0; y < y1; y++) {
    u32 *row = (u32 *)(fb + (size_t)y * fb_pitch);
    for (i32 x = x0; x < x1; x++) {
      row[x] = cursor.colour;
    }
  }
}

// Copies the pixels from (x0, y0) up to (x1, y1) of buffer `index` to the
// screen.
static u32 buffer_pitch(void) {
  return screen.info.width * 4;
}

static u64 buffer_size(void) {
  return ((u64)buffer_pitch() * screen.info.height + 0xFFF) & ~(u64)0xFFF;
}

static void copy(u32 index, i32 x0, i32 y0, i32 x1, i32 y1) {
  u8 *src = buffers[index];
  u32 pitch = buffer_pitch();
  for (i32 y = y0; y < y1; y++) {
    memcpy(fb + (size_t)y * fb_pitch + (size_t)x0 * 4,
           src + (size_t)y * pitch + (size_t)x0 * 4, (size_t)(x1 - x0) * 4);
  }
}

// Buffers never contain the pointer, so the one shown is what is under it.
static void erase_cursor(void) {
  i32 x0, y0, x1, y1;
  // Before the first present the firmware's picture is under it, which no
  // buffer holds; the square stays.
  if (-1 == shown_index) {
    return;
  }
  clip_square(cursor.x, cursor.y, cursor.size, &x0, &y0, &x1, &y1);
  copy((u32)shown_index, x0, y0, x1, y1);
}

static void fbd_cursor(const struct display_cursor *c) {
  if (cursor_shown) {
    erase_cursor();
  }
  cursor = *c;
  cursor.size = cursor.size > 64 ? 64 : cursor.size;
  cursor_shown = true;
  draw_cursor();
}

static bool fbd_create(u32 index, struct display_server_buffer *out) {
  if (index >= n_buffers) {
    u8 **grown = realloc(buffers, ((size_t)index + 1) * sizeof(*grown));
    if (!grown) {
      return false;
    }
    for (u32 i = n_buffers; i <= index; i++) {
      grown[i] = NULL;
    }
    buffers = grown;
    n_buffers = index + 1;
  }
  u64 size = buffer_size();
  int od;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_shm_create(size, &od))) {
    LOG("buffer alloc failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  if (ERROR_SUCCESS !=
      (e = sa_mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, od, 0,
                   (void **)&buffers[index]))) {
    LOG("buffer mmap failed: %s (%d)\n", error_name(e), e);
    sa_close(od);
    return false;
  }
  memset(buffers[index], 0, size);
  out->od = od;
  out->pitch = buffer_pitch();
  out->size = size;
  return true;
}

static void fbd_destroy(u32 index) {
  UNUSED(sa_munmap(buffers[index], buffer_size()));
  buffers[index] = NULL;
}

static void fbd_present(u32 index, struct display_damage damage) {
  shown_index = index;
  if (damage.x0 < damage.x1) {
    if (damage.y0 < damage.y1) {
      copy(index, damage.x0, damage.y0, damage.x1, damage.y1);
    }
  }
  if (cursor_shown) {
    draw_cursor();
  }
  display_server_presented();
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

  screen.info.width = width;
  screen.info.height = height;
  screen.info.flags = DISPLAY_INFO_CURSOR;
  screen.create = fbd_create;
  screen.destroy = fbd_destroy;
  screen.present = fbd_present;
  screen.cursor = fbd_cursor;

  LOG("serving '%s', %ux%u\n", argv[1], width, height);

  display_server_run(serve_reader, &screen, NULL);
}
