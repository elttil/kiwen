// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef WLCOMP_PLATFORM_H
#define WLCOMP_PLATFORM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <wayland-server-core.h>

#ifdef __salsola__
#include <log.h>
#define LOG(fmt, ...) logmsg("wlcomp", fmt, ##__VA_ARGS__)
#else
#define LOG(fmt, ...) fprintf(stderr, "[wlcomp] " fmt, ##__VA_ARGS__)
#endif

// The pixels from (x0, y0) up to but not including (x1, y1). Empty when
// x0 >= x1 or y0 >= y1.
struct rect {
  int32_t x0, y0, x1, y1;
};

// XRGB8888, `stride` pixels from one row to the next.
struct frame {
  uint32_t *pixels;
  int32_t width, height;
  int32_t stride;
};

// The one window everything is drawn into.
bool output_open(void);

// Follows THEME_PATH from here on: before the theme is first read, or a
// change in between is missed.
void platform_theme_watch(void);
// THEME_PATH changed since the last call.
bool platform_theme_changed(void);

// A key going down or up. `code` is the key's Linux input event code, which
// is where it sits on the keyboard (the A key is 30), not what it types. It
// is below OUTPUT_KEY_CODES.
#define OUTPUT_KEY_CODES 256
struct output_key {
  uint32_t code;
  bool pressed;
};

#define OUTPUT_MAX_KEYS 16

#define OUTPUT_BUTTON_LEFT (1u << 0)
#define OUTPUT_BUTTON_RIGHT (1u << 1)
#define OUTPUT_BUTTON_MIDDLE (1u << 2)

// The pointer after one of its events: where it is in the frame, and which
// buttons are held.
struct output_pointer {
  int32_t x, y;
  uint32_t buttons; // OUTPUT_BUTTON_*
  int32_t wheel;    // notches, positive towards the user
};

#define OUTPUT_MAX_POINTER 16

// What the window's host sent since the last output_poll().
struct output_events {
  bool resized; // the next frame has another size than the last
  // In the order they happened. Keys past OUTPUT_MAX_KEYS wait for the next
  // output_poll().
  struct output_key keys[OUTPUT_MAX_KEYS];
  size_t num_keys;
  // The same for the pointer, through output_pointer_add().
  struct output_pointer pointer[OUTPUT_MAX_POINTER];
  size_t num_pointer;
  bool pointer_tail_is_motion;
};

// Appends the pointer's new state. Movement replaces the newest state while
// that is movement itself: replacing a press or release would move where it
// happened. The caller has checked that there is room.
static inline void output_pointer_add(struct output_events *out, int32_t x,
                                      int32_t y, uint32_t buttons,
                                      int32_t wheel, bool is_motion) {
  if (is_motion && out->pointer_tail_is_motion && out->num_pointer > 0) {
    out->pointer[out->num_pointer - 1].x = x;
    out->pointer[out->num_pointer - 1].y = y;
    out->pointer[out->num_pointer - 1].wheel += wheel;
    return;
  }
  out->pointer_tail_is_motion = is_motion;
  out->pointer[out->num_pointer].x = x;
  out->pointer[out->num_pointer].y = y;
  out->pointer[out->num_pointer].buttons = buttons;
  out->pointer[out->num_pointer].wheel = wheel;
  out->num_pointer++;
}

// Handles what the window's host sent and fills *out with it. False once the
// window was closed.
bool output_poll(struct output_events *out);

void output_warp_pointer(int32_t x, int32_t y);

// The size of the frame output_begin() gives next.
void output_size(int32_t *out_width, int32_t *out_height);

// True if the host shows a pointer of its own over the window. Otherwise the
// pointer has to be part of the frame.
bool output_draws_pointer(void);

// False while the host is still reading the frame output_begin() would give.
bool output_can_draw(void);

// The frame to draw into, holding what was shown one or two output_end()s
// ago. Valid until output_end(), which shows it. `changed` is where it
// differs from the frame shown before it.
void output_begin(struct frame *out);
void output_end(struct rect changed);

// Makes `display` reachable by the programs this process starts afterwards.
bool platform_listen(struct wl_display *display);

// An od of a new file holding the `size` bytes at `data`, which a client maps
// shared to read. -1 on failure.
int platform_shared_file(const void *data, size_t size);

#endif // WLCOMP_PLATFORM_H
