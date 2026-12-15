// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <error.h>
#include <fcntl.h>
#include <mount_table.h>
#include <string.h>
#include <sys/gfxproto.h>
#include <sys/inputproto.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <typedefs.h>
#include <unistd.h>

#include "platform.h"

// Where wl_display_connect() looks when WAYLAND_DISPLAY is unset.
#define WAYLAND_PATH "/wayland"
// What the unit provides as "wayland": the door that services which require
// it connect through.
#define WAYLAND_SERVICE_PATH "/ipc/wayland"

// A file of fixed-size events. One read is kept waiting on it, which its
// server answers once it has events.
struct stream {
  int od;
  bool pending;
  int reply_od;
  u32 have, pos;
  u8 buf[512];
};

// The screen's two buffers behind one header, shared with the display
// driver.
static struct gfx_frame_header *frame;
// Holds the screen for this process while it is open.
static int claim_od;
// struct wm_request is written to the display driver and struct wm_event
// read from it.
static struct stream ctl;
// struct input_key and struct input_mouse from ps2d.
static struct stream keyboard, mouse;
// The frame_seq of the newest frame the display driver is done reading.
static u32 presented_seq;
// The mouse only says how far it moved; where the pointer is, is kept here.
static int32_t pointer_x, pointer_y;
static uint32_t buttons; // OUTPUT_BUTTON_* held now

// The od mounted at `path`, which the programs started from here then no
// longer find by that name.
static bool take_mount(const char *path, int *out_od) {
  const char *remainder;
  if (-1 == mount_table_resolve(path, out_od, &remainder)) {
    LOG("no %s in the mount table\n", path);
    return false;
  }
  if ('\0' != *remainder) {
    LOG("no %s in the mount table\n", path);
    return false;
  }
  mount_table_remove(path);
  return true;
}

static bool open_on(int od, const char *path, int *out_od) {
  int reply_od;
  int connection;
  err_t e;
  if (-1 == open_async_on(od, path, O_RDWR, &reply_od, &connection)) {
    LOG("could not ask for \"%s\"\n", path);
    return false;
  }
  if (ERROR_SUCCESS != (e = open_result_status(reply_od, connection, out_od))) {
    LOG("could not open \"%s\": %s (%d)\n", path, error_name(e), e);
    return false;
  }
  return true;
}

// Marks `od` close-on-exec: without it every program started from here
// holds a copy.
static bool keep_private(int od) {
  if (-1 == fcntl(od, F_SETFD, FD_CLOEXEC)) {
    LOG("could not mark od %d close-on-exec: %s (errno %d)\n", od,
        strerror(errno), errno);
    return false;
  }
  return true;
}

// Maps the screen. The header is mapped alone first: it says how large the
// whole mapping is.
static bool frame_map(int frame_od) {
  struct gfx_frame_header *header;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_mmap(NULL, GFX_FRAME_HEADER_SIZE, PROT_READ | PROT_WRITE,
                   MAP_SHARED, frame_od, 0, (void **)&header))) {
    LOG("mmap of the frame header failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  u32 width = header->width;
  u32 height = header->height;
  u64 bytes = gfx_frame_bytes_pitched(header->pitch, height);
  UNUSED(sa_munmap(header, GFX_FRAME_HEADER_SIZE));
  if (ERROR_SUCCESS !=
      (e = sa_mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, frame_od, 0,
                   (void **)&frame))) {
    LOG("mmap of the frame failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  if (!gfx_frame_valid(frame, width, height)) {
    LOG("the display driver's frame header is not one this was built for\n");
    return false;
  }
  return true;
}

bool output_open(void) {
  int display, frame_od;
  if (!take_mount("/ipc/display", &display)) {
    return false;
  }
  if (!take_mount("/ipc/keyboard", &keyboard.od)) {
    return false;
  }
  if (!take_mount("/ipc/mouse", &mouse.od)) {
    return false;
  }
  if (!open_on(display, "claim", &claim_od)) {
    return false;
  }
  sa_close(display);
  if (!open_on(claim_od, "ctl", &ctl.od)) {
    return false;
  }
  if (!open_on(claim_od, "frame", &frame_od)) {
    return false;
  }
  if (!keep_private(keyboard.od)) {
    return false;
  }
  if (!keep_private(mouse.od)) {
    return false;
  }
  if (!keep_private(claim_od)) {
    return false;
  }
  if (!keep_private(ctl.od)) {
    return false;
  }
  if (!frame_map(frame_od)) {
    return false;
  }
  sa_close(frame_od);
  presented_seq = frame->frame_seq;
  pointer_x = (int32_t)frame->width / 2;
  pointer_y = (int32_t)frame->height / 2;
  return true;
}

// The next `size`-byte event of `s`, never waiting. False if there is none
// yet.
static bool stream_next(struct stream *s, void *out, size_t size) {
  size_t want = sizeof(s->buf) / size * size;
  if (s->pos + size > s->have) {
    s->have = 0;
    s->pos = 0;
    if (s->pending) {
      size_t n = 0;
      if (0 == pread_result_poll(s->reply_od, s->buf, want, &n)) {
        return false;
      }
      s->pending = false;
      s->have = (u32)n;
    }
    if (-1 != read_async(s->od, want, &s->reply_od)) {
      s->pending = true;
      // The answer arrives on an od of its own.
      keep_private(s->reply_od);
    }
    if (s->pos + size > s->have) {
      return false;
    }
  }
  memcpy(out, s->buf + s->pos, size);
  s->pos += (u32)size;
  return true;
}

bool output_poll(struct output_events *out) {
  out->resized = false;
  out->num_keys = 0;
  out->num_pointer = 0;
  out->pointer_tail_is_motion = false;
  // WM_EVENT_PRESENTED is the one event a display driver sends.
  struct wm_event presented;
  for (; stream_next(&ctl, &presented, sizeof(presented));) {
    presented_seq = presented.a;
  }
  for (; out->num_keys < OUTPUT_MAX_KEYS;) {
    struct input_key key;
    if (!stream_next(&keyboard, &key, sizeof(key))) {
      break;
    }
    // A Wayland client repeats a held key itself.
    if (INPUT_KEY_REPEATED == key.value) {
      continue;
    }
    out->keys[out->num_keys].code = key.code;
    out->keys[out->num_keys].pressed = INPUT_KEY_PRESSED == key.value;
    out->num_keys++;
  }
  for (; out->num_pointer < OUTPUT_MAX_POINTER;) {
    struct input_mouse moved;
    if (!stream_next(&mouse, &moved, sizeof(moved))) {
      break;
    }
    pointer_x += moved.dx;
    pointer_y += moved.dy;
    if (pointer_x < 0) {
      pointer_x = 0;
    }
    if (pointer_y < 0) {
      pointer_y = 0;
    }
    if (pointer_x >= (int32_t)frame->width) {
      pointer_x = (int32_t)frame->width - 1;
    }
    if (pointer_y >= (int32_t)frame->height) {
      pointer_y = (int32_t)frame->height - 1;
    }
    // INPUT_MOUSE_* and OUTPUT_BUTTON_* are the same bits.
    bool is_motion = moved.buttons == buttons;
    buttons = moved.buttons;
    output_pointer_add(out, pointer_x, pointer_y, buttons, is_motion);
  }
  return true;
}

void output_warp_pointer(int32_t x, int32_t y) {
  if (x >= (int32_t)frame->width) {
    x = (int32_t)frame->width - 1;
  }
  if (y >= (int32_t)frame->height) {
    y = (int32_t)frame->height - 1;
  }
  if (x < 0) {
    x = 0;
  }
  if (y < 0) {
    y = 0;
  }
  pointer_x = x;
  pointer_y = y;
}

// A display driver with GFX_FRAME_CURSOR could, but only as a square of one
// color.
bool output_draws_pointer(void) {
  return false;
}

bool output_can_draw(void) {
  return presented_seq == frame->frame_seq;
}

void output_size(int32_t *out_width, int32_t *out_height) {
  *out_width = (int32_t)frame->width;
  *out_height = (int32_t)frame->height;
}

void output_begin(struct frame *out) {
  out->pixels = gfx_back_buffer(frame);
  out->width = (int32_t)frame->width;
  out->height = (int32_t)frame->height;
  out->stride = (int32_t)(frame->pitch / sizeof(u32));
}

void output_end(struct rect changed) {
  frame->front_index = 1 - (frame->front_index & 1);
  // After the index: this is what publishes the frame.
  frame->frame_seq++;
  struct wm_request request;
  memset(&request, 0, sizeof(request));
  request.type = WM_REQ_PRESENT;
  request.a = frame->frame_seq;
  struct gfx_damage damage = {changed.x0, changed.y0, changed.x1, changed.y1};
  memcpy(request.data, &damage, sizeof(damage));
  // The reply says nothing WM_EVENT_PRESENTED does not, and waiting for it
  // would hold us for as long as the host takes to show the frame.
  int reply_od;
  if (-1 != write_async(ctl.od, &request, sizeof(request), &reply_od)) {
    sa_close(reply_od);
  }
}

bool platform_listen(struct wl_display *display) {
  int reader, writer;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_channel(&reader, &writer))) {
    LOG("channel failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  if (!keep_private(reader)) {
    sa_close(reader);
    sa_close(writer);
    return false;
  }
  // A client connects with an sa_ipc_call() on `writer`, which the programs
  // started from here inherit through the mount table.
  if (-1 == mount_table_add(WAYLAND_PATH, writer)) {
    LOG("could not mount %s\n", WAYLAND_PATH);
    sa_close(reader);
    sa_close(writer);
    return false;
  }
  if (-1 == wl_display_add_socket_fd(display, reader)) {
    LOG("wl_display_add_socket_fd() failed: %s (errno %d)\n", strerror(errno),
        errno);
    mount_table_remove(WAYLAND_PATH);
    sa_close(reader);
    sa_close(writer);
    return false;
  }
  int service;
  if (!take_mount(WAYLAND_SERVICE_PATH, &service)) {
    return false;
  }
  if (!keep_private(service)) {
    sa_close(service);
    return false;
  }
  if (-1 == wl_display_add_socket_fd(display, service)) {
    LOG("wl_display_add_socket_fd() failed: %s (errno %d)\n", strerror(errno),
        errno);
    sa_close(service);
    return false;
  }
  LOG("listening at %s and %s\n", WAYLAND_PATH, WAYLAND_SERVICE_PATH);
  return true;
}

int platform_shared_file(const void *data, size_t size) {
  int od;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_shm_create(size, &od))) {
    LOG("shm of %zu bytes failed: %s (%d)\n", size, error_name(e), e);
    return -1;
  }
  void *map;
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, size, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, od, 0, &map))) {
    LOG("mmap of %zu bytes failed: %s (%d)\n", size, error_name(e), e);
    sa_close(od);
    return -1;
  }
  memcpy(map, data, size);
  UNUSED(sa_munmap(map, size));
  if (!keep_private(od)) {
    sa_close(od);
    return -1;
  }
  return od;
}
