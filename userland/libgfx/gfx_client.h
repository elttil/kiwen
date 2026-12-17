// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef GFX_CLIENT_H
#define GFX_CLIENT_H
#include <error.h>
#include <stdbool.h>
#include <stddef.h>
#include <typedefs.h>

// A window is an xdg_toplevel on the Wayland compositor mounted at
// "/wayland". The windows of a process share one connection, made by
// the first gfx_window_open() and closed with the last window.

struct wl_buffer;
struct wl_surface;
struct xdg_surface;
struct xdg_toplevel;

#define KEY_NONE 0
#define KEY_UP 1
#define KEY_DOWN 2
#define KEY_LEFT 3
#define KEY_RIGHT 4
#define KEY_HOME 5
#define KEY_END 6
#define KEY_PAGE_UP 7
#define KEY_PAGE_DOWN 8
#define KEY_INSERT 9
#define KEY_DELETE 10
// F1..F12 are KEY_F1 + n.
#define KEY_F1 11
#define KEY_F12 (KEY_F1 + 11)

struct key_event {
  char c;
  // shift (bit 0), alt (bit 1), ctrl (bit 2), key_set (bit 3)
  u8 mode;
  u8 release; // 0 pressed, 1 released
  // KEY_* when the key has no character, else KEY_NONE and `c` is set.
  u8 key;
};

struct mouse_event {
  u8 buttons;
  u8 reserved[3];
  // The origin is the window's top-left.
  i32 x;
  i32 y;
  i32 wheel; // notches, positive towards the user
};

#define GFX_KEY_QUEUE_MAX 64
#define GFX_MOUSE_QUEUE_MAX 64

struct gfx_buffer {
  struct wl_buffer *buffer;
  u32 *pixels;
  bool busy; // committed and not yet released by the compositor
};

struct gfx_window {
  bool open;
  bool want_keyboard;
  bool want_mouse;

  struct wl_surface *surface;
  struct xdg_surface *xdg_surface;
  struct xdg_toplevel *toplevel;

  // Both buffers live in one shared memory mapping of `bytes`.
  struct gfx_buffer buffers[2];
  void *map;
  u64 bytes;
  int front; // index of the buffer committed last, -1 for none at this size

  u32 width, height; // a row is width pixels

  // Set by xdg_toplevel.close or a lost connection and never cleared;
  // gfx_poll() returns false from then on.
  bool should_close;
  bool focused; // has the keyboard
  bool resized; // read with gfx_take_resized()

  // The latest configure, applied by gfx_poll().
  bool configure_pending;
  u32 configure_serial;
  i32 configure_width, configure_height;

  // gfx_set_target_fps(). 0 is unpaced.
  u64 frame_interval_us;
  u64 next_frame_us;

  // gfx_set_manual_dirty() / gfx_mark_dirty().
  bool manual_dirty;
  bool dirty;

  // gfx_set_damage(), sent with the next commit. x1/y1 are exclusive;
  // x0 >= x1 means the whole window.
  struct {
    i32 x0, y0, x1, y1;
  } damage;

  struct key_event keys[GFX_KEY_QUEUE_MAX];
  u32 key_head, key_count;

  struct mouse_event mice[GFX_MOUSE_QUEUE_MAX];
  u32 mouse_head, mouse_count;
  // The newest queued event only moved, so further movement may replace its
  // position. Meaningless while mouse_count is 0.
  bool mouse_tail_moved;
};

#define GFX_WANT_KEYBOARD (1 << 0)
#define GFX_WANT_MOUSE (1 << 1)

// Opens a window at the size of the compositor's first configure. Fails with
// ERROR_NO_FILE when no compositor is mounted, and with
// ERROR_OPERATION_NOT_SUPPORTED when GFX_WANT_KEYBOARD or GFX_WANT_MOUSE was
// asked for and the compositor has no keyboard or pointer.
WARN_UNUSED err_t gfx_window_open(int want, struct gfx_window *out);

// gfx_window_open() for a window that is always `width` x `height`: it asks
// the compositor for that as both its smallest and its largest size.
WARN_UNUSED err_t gfx_window_open_fixed(int want, u32 width, u32 height,
                                        struct gfx_window *out);

// gfx_window_open(), ignoring argv.
WARN_UNUSED err_t gfx_window_open_argv(int argc, char **argv, int want,
                                       struct gfx_window *out);

// Idempotent. Destroys the window's Wayland objects; the last window closes
// the connection.
void gfx_window_close(struct gfx_window *w);

// Drops every window and the connection without sending the compositor
// anything. A forked child calls this before exec: its requests would go out
// on the parent's connection.
void gfx_close_all(void);

// The buffer not committed last, w->width * w->height pixels. Waits for the
// compositor to release it if it still holds it. Draw it in full. Stale after
// the next gfx_poll(), which is where a resize replaces it.
u32 *gfx_begin_frame(struct gfx_window *w);

// Commits what gfx_begin_frame() returned, unless it is identical to the
// frame committed last. With gfx_set_target_fps(), then sleeps until the next
// frame is due.
void gfx_end_frame(struct gfx_window *w);

// For a program that knows when its frame changed: gfx_end_frame() then
// skips the pixel comparison and commits only if gfx_mark_dirty() was called
// since the last gfx_end_frame(). The first frame at a size is always
// committed.
void gfx_set_manual_dirty(struct gfx_window *w, bool manual);
void gfx_mark_dirty(struct gfx_window *w);

// What the next gfx_end_frame() changed. Reset to the whole frame after every
// commit.
void gfx_set_damage(struct gfx_window *w, i32 x0, i32 y0, i32 x1, i32 y1);

// False while the compositor holds the buffer gfx_begin_frame() would return,
// as of the last gfx_poll().
bool gfx_can_draw(struct gfx_window *w);

// The connection's od, for a program that sleeps until input instead of
// polling: once it is readable, gfx_poll() has something. Returns how many
// were written to `out`.
int gfx_pending_ods(struct gfx_window *w, int *out, int max);

// How long a program sleeping on gfx_pending_ods() may sleep before
// gfx_poll(), gfx_next_key() or gfx_next_mouse() has something without new
// input, such as the next repeat of a held key. 0 is now, -1 is no limit.
i32 gfx_wait_ms(struct gfx_window *w);

// Paces gfx_end_frame() to at most `fps` frames a second; 0 turns pacing
// off, which is the default. A frame that runs late resets the schedule
// rather than being caught up.
void gfx_set_target_fps(struct gfx_window *w, u32 fps);

// Reads and handles what the compositor sent, without waiting, including
// taking a new size, so call it before anything that reads the buffer or
// the size. False once the window should close:
//
//   while (gfx_poll(&win)) {
//     u32 *px = gfx_begin_frame(&win);
//     ... draw ...
//     gfx_end_frame(&win);
//     msleep(16);
//   }
//   gfx_window_close(&win);
bool gfx_poll(struct gfx_window *w);

// True once per completed resize, clearing it. The new buffer starts blank.
bool gfx_take_resized(struct gfx_window *w);

// Never waits: false means no key is queued, or GFX_WANT_KEYBOARD was not
// asked for. A held key repeats as further presses.
bool gfx_next_key(struct gfx_window *w, struct key_event *out);

// Never waits: false means nothing is queued, or GFX_WANT_MOUSE was not asked
// for. Each event is the pointer's position in the window, the buttons held
// (left 1, right 2, middle 4) and the wheel turned after one change. Movement
// while nothing reads it comes out as one event at the latest position; a
// press, release or wheel turn is never merged and keeps the position it
// happened at. On the window's border x or y is one outside the buffer (-1,
// width or height). Nothing is sent when the pointer leaves the window, except
// a release of whatever buttons were still held.
bool gfx_next_mouse(struct gfx_window *w, struct mouse_event *out);

// Sends `title` with xdg_toplevel.set_title.
WARN_UNUSED err_t gfx_set_title(struct gfx_window *w, const char *title);

#endif // GFX_CLIENT_H
