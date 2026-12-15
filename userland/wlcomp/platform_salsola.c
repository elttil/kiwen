// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <error.h>
#include <fcntl.h>
#include <mount_table.h>
#include <stdlib.h>
#include <string.h>
#include <sys/displayproto.h>
#include <sys/inputproto.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <typedefs.h>
#include <unistd.h>

#include "../libtheme/theme_watch.h"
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

// struct display_request is sent to the display driver on it.
static int display_od;
// The screen's size.
static struct display_info info;
// A buffer the display driver handed out, mapped here.
struct buffer {
  u32 *pixels;
  u32 index; // what the display driver calls it
  u32 pitch;
};
static struct buffer buffers[2];
// The place in buffers[] of the one presented last.
static u32 front = 1;
// The reply to the present not answered yet, -1 for none.
static int present_reply = -1;
// The display driver sends a struct display_event on it when the screen
// changes.
static int listener;
// struct input_key and struct input_mouse from ps2d.
static struct stream keyboard, mouse;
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

// Sends `req` to the display driver and waits for its answer. *out_od is
// the od attached to it; `out_od` is NULL when none is.
static bool display_call(const struct display_request *req,
                         struct display_reply *reply, int *out_od) {
  int reply_od;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_ipc_call(display_od, req, sizeof(*req), NULL, 0,
                                        &reply_od, TIMEOUT_IPC_DEFAULT))) {
    LOG("could not send request %u to the display driver: %s (%d)\n", req->type,
        error_name(e), e);
    return false;
  }
  int od = -1;
  u64 length = 0;
  u64 od_count = 0;
  e = sa_ipc_recv(reply_od, reply, sizeof(*reply), &length, &od, 1, &od_count,
                  TIMEOUT_IPC_FOREVER);
  sa_close(reply_od);
  if (ERROR_SUCCESS != e) {
    LOG("no answer to request %u from the display driver: %s (%d)\n", req->type,
        error_name(e), e);
    return false;
  }
  if (sizeof(*reply) != length) {
    LOG("the display driver answered request %u with %lu bytes\n", req->type,
        (unsigned long)length);
    sa_close(od);
    return false;
  }
  if (ERROR_SUCCESS != reply->status) {
    LOG("the display driver refused request %u: %s (%d)\n", req->type,
        error_name(reply->status), reply->status);
    sa_close(od);
    return false;
  }
  u64 expected = 0;
  if (out_od) {
    expected = 1;
  }
  if (expected != od_count) {
    LOG("the display driver attached %lu ods to request %u\n",
        (unsigned long)od_count, req->type);
    sa_close(od);
    return false;
  }
  if (out_od) {
    *out_od = od;
  }
  return true;
}

// Asks the display driver for a buffer and maps it.
static bool buffer_get(struct buffer *out) {
  struct display_request req;
  memset(&req, 0, sizeof(req));
  req.type = DISPLAY_REQ_GET_BUFFER;
  struct display_reply reply;
  int od;
  if (!display_call(&req, &reply, &od)) {
    return false;
  }
  struct display_buffer *b = &reply.buffer;
  if (b->pitch < info.width * sizeof(u32)) {
    LOG("the display driver's buffer has %u-byte rows\n", b->pitch);
    goto err_buffer_get;
  }
  if (0 != b->pitch % sizeof(u32)) {
    LOG("the display driver's buffer has %u-byte rows\n", b->pitch);
    goto err_buffer_get;
  }
  if (b->size < (u64)b->pitch * info.height) {
    LOG("the display driver's buffer is %lu bytes\n", (unsigned long)b->size);
    goto err_buffer_get;
  }
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, od, 0,
                   (void **)&out->pixels))) {
    LOG("mmap of a buffer failed: %s (%d)\n", error_name(e), e);
    goto err_buffer_get;
  }
  sa_close(od);
  out->index = b->index;
  out->pitch = b->pitch;
  return true;
err_buffer_get:
  sa_close(od);
  return false;
}

bool output_open(void) {
  if (!take_mount("/ipc/display", &display_od)) {
    return false;
  }
  if (!take_mount("/ipc/keyboard", &keyboard.od)) {
    return false;
  }
  if (!take_mount("/ipc/mouse", &mouse.od)) {
    return false;
  }
  if (!keep_private(display_od)) {
    return false;
  }
  if (!keep_private(keyboard.od)) {
    return false;
  }
  if (!keep_private(mouse.od)) {
    return false;
  }

  struct display_request req;
  memset(&req, 0, sizeof(req));
  req.type = DISPLAY_REQ_INFO;
  struct display_reply reply;
  if (!display_call(&req, &reply, NULL)) {
    return false;
  }
  info = reply.info;

  memset(&req, 0, sizeof(req));
  req.type = DISPLAY_REQ_LISTEN;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_ipc_call(display_od, &req, sizeof(req), NULL, 0,
                                        &listener, TIMEOUT_IPC_DEFAULT))) {
    LOG("could not listen to the display driver: %s (%d)\n", error_name(e), e);
    return false;
  }
  if (!keep_private(listener)) {
    return false;
  }

  for (u32 i = 0; i < 2; i++) {
    if (!buffer_get(&buffers[i])) {
      return false;
    }
  }
  pointer_x = (int32_t)info.width / 2;
  pointer_y = (int32_t)info.height / 2;
  return true;
}

// Takes the answer to the present in flight, if it is there yet.
static bool present_poll(void) {
  struct display_reply reply;
  u64 length = 0;
  err_t e = sa_ipc_recv(present_reply, &reply, sizeof(reply), &length, NULL, 0,
                        NULL, 0);
  if (ERROR_READ_WOULD_BLOCK == e) {
    return true;
  }
  sa_close(present_reply);
  present_reply = -1;
  if (ERROR_SUCCESS != e) {
    LOG("no answer to a present from the display driver: %s (%d)\n",
        error_name(e), e);
    return false;
  }
  if (sizeof(reply) != length) {
    LOG("the display driver answered a present with %lu bytes\n",
        (unsigned long)length);
    return false;
  }
  if (ERROR_SUCCESS != reply.status) {
    LOG("the display driver refused a present: %s (%d)\n",
        error_name(reply.status), reply.status);
    return false;
  }
  return true;
}

// False once the display driver changed the screen or went away.
static bool listener_poll(void) {
  struct display_event event;
  u64 length = 0;
  err_t e =
      sa_ipc_recv(listener, &event, sizeof(event), &length, NULL, 0, NULL, 0);
  if (ERROR_READ_WOULD_BLOCK == e) {
    return true;
  }
  if (ERROR_SUCCESS != e) {
    LOG("listening to the display driver failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  // TODO: on DISPLAY_EVENT_MODE, unmap and destroy the buffers, get new
  // ones and set output_events.resized.
  LOG("the display driver sent event %u, which this does not follow yet\n",
      event.type);
  return false;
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
  if (-1 != present_reply) {
    if (!present_poll()) {
      return false;
    }
  }
  if (!listener_poll()) {
    return false;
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
    if (pointer_x >= (int32_t)info.width) {
      pointer_x = (int32_t)info.width - 1;
    }
    if (pointer_y >= (int32_t)info.height) {
      pointer_y = (int32_t)info.height - 1;
    }
    // INPUT_MOUSE_* and OUTPUT_BUTTON_* are the same bits.
    bool is_motion = moved.buttons == buttons;
    buttons = moved.buttons;
    output_pointer_add(out, pointer_x, pointer_y, buttons, is_motion);
  }
  return true;
}

void output_warp_pointer(int32_t x, int32_t y) {
  if (x >= (int32_t)info.width) {
    x = (int32_t)info.width - 1;
  }
  if (y >= (int32_t)info.height) {
    y = (int32_t)info.height - 1;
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

// A display driver with DISPLAY_INFO_CURSOR could, but only as a square of one
// color.
bool output_draws_pointer(void) {
  return false;
}

bool output_can_draw(void) {
  return -1 == present_reply;
}

void output_size(int32_t *out_width, int32_t *out_height) {
  *out_width = (int32_t)info.width;
  *out_height = (int32_t)info.height;
}

void output_begin(struct frame *out) {
  struct buffer *back = &buffers[1 - front];
  out->pixels = back->pixels;
  out->width = (int32_t)info.width;
  out->height = (int32_t)info.height;
  out->stride = (int32_t)(back->pitch / sizeof(u32));
}

void output_end(struct rect changed) {
  u32 back = 1 - front;
  struct display_request req;
  memset(&req, 0, sizeof(req));
  req.type = DISPLAY_REQ_PRESENT;
  req.present.index = buffers[back].index;
  req.present.damage.x0 = changed.x0;
  req.present.damage.y0 = changed.y0;
  req.present.damage.x1 = changed.x1;
  req.present.damage.y1 = changed.y1;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_ipc_call(display_od, &req, sizeof(req), NULL, 0,
                                        &present_reply, TIMEOUT_IPC_DEFAULT))) {
    // The damage of every later present would be relative to a frame the
    // display driver never got.
    LOG("could not present: %s (%d)\n", error_name(e), e);
    exit(1);
  }
  front = back;
  // Answered once the buffer presented before is free.
  if (!keep_private(present_reply)) {
    exit(1);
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

static int theme_od = -1;

void platform_theme_watch(void) {
  err_t e;
  if (ERROR_SUCCESS != (e = theme_watch(&theme_od))) {
    LOG("not following %s: %s (%d)\n", THEME_PATH, error_name(e), e);
  }
}

bool platform_theme_changed(void) {
  if (-1 == theme_od) {
    return false;
  }
  bool changed;
  err_t e;
  if (ERROR_SUCCESS != (e = theme_watch_take(theme_od, &changed))) {
    LOG("stopped following %s: %s (%d)\n", THEME_PATH, error_name(e), e);
    sa_close(theme_od);
    theme_od = -1;
  }
  return changed;
}
