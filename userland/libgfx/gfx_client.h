// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef GFX_CLIENT_H
#define GFX_CLIENT_H
#include <error.h>
#include <stdbool.h>
#include <sys/gfxproto.h>
#include <typedefs.h>

// Client half of the window protocol in <sys/gfxproto.h>: the open/mmap
// handshake, the back-buffer flip, and the window manager's events.

// One of a window's event files (ctl, keyboard, mouse). A read is kept in
// flight on it, which wmx answers only once it has events, so waiting for
// input is waiting on that read's reply channel rather than asking wmx.
#define GFX_STREAM_BYTES 512
struct gfx_stream {
  bool pending;
  u64 request_id;
  u32 have, pos;
  u8 buf[GFX_STREAM_BYTES];
};

struct gfx_window {
  // False until gfx_window_open*() succeeds; without it, closing a zeroed
  // window would close od 0.
  bool open;

  // What every resource below was opened on. A claimed-over or
  // gfx_window_new() window is named only by this od. Closed last.
  int service_od;

  // The window manager learns this client is gone when its channels hit EOF.
  int ctl_od;
  int frame_od;
  int kb_od;    // -1 unless GFX_WANT_KEYBOARD was asked for
  int mouse_od; // -1 unless GFX_WANT_MOUSE was asked for

  struct gfx_frame_header *frame; // mapped base of the shared surface
  u32 width, height;              // content area, == frame->width/height
  u32 pitch;                      // bytes per row, == frame->pitch
  u64 bytes;                      // mapped length, for sa_munmap

  // Set by WM_EVENT_CLOSE and never cleared; gfx_poll() returns false
  // from then on. An app that refuses to close just keeps looping.
  bool should_close;
  bool focused; // WM_EVENT_FOCUS

  // WM_EVENT_VISIBLE: false while another client has claimed this window.
  // Drawing anyway is harmless.
  bool visible;

  bool resized; // read with gfx_take_resized()

  // gfx_poll() accepts WM_EVENT_RESIZE verbatim unless this is cleared;
  // see gfx_take_resize_request().
  bool auto_resize;

  bool has_request; // gfx_take_resize_request()
  u32 request_w, request_h;

  bool has_menu; // gfx_take_menu()
  u32 menu_id;

  // gfx_set_target_fps(). 0 is unpaced.
  u64 frame_interval_us;
  u64 next_frame_us;

  // gfx_set_manual_dirty() / gfx_mark_dirty().
  bool manual_dirty;
  bool dirty;

  // gfx_set_damage(), sent with the next WM_REQ_PRESENT.
  struct gfx_damage damage;
  // Newest WM_EVENT_PRESENTED; see gfx_can_draw().
  u32 presented_seq;

  struct gfx_stream ctl_in, kb_in, mouse_in;
};

#define GFX_WANT_KEYBOARD (1 << 0)
#define GFX_WANT_MOUSE (1 << 1)

// Claims the window at "/graphics/self/" (see "claim" in <sys/gfxproto.h>):
// either this process's own window or a new one stacked over its holder.
// The size is read from the frame header into out->width/out->height.
// Fails with ERROR_NO_FILE when nothing is mounted at "/graphics/self/".
WARN_UNUSED err_t gfx_window_open(int want, struct gfx_window *out);

// Same, on a window connection already in hand, e.g. from
// gfx_window_new_od().
WARN_UNUSED err_t gfx_window_open_on(int service_od, int want,
                                     struct gfx_window *out);

// An additional window. The window manager clamps width/height, so read
// the result back off out->width/out->height.
WARN_UNUSED err_t gfx_window_new(u32 width, u32 height, int want,
                                 struct gfx_window *out);

// Just the connection to a new window, for a launcher that mounts it at
// "/graphics/self/" in a child instead of drawing into it.
WARN_UNUSED err_t gfx_window_new_od(int *out_od);

// gfx_window_open(), ignoring argv.
WARN_UNUSED err_t gfx_window_open_argv(int argc, char **argv, int want,
                                       struct gfx_window *out);

// Idempotent. Releases the mapping and every od, control channel last.
void gfx_window_close(struct gfx_window *w);

// Releases every window this process has open. A forked child calls this
// before exec: a window lives while its objects are held, and the inherited
// "/graphics/self/" mount is enough for whatever it runs to claim one.
void gfx_close_all(void);

// The buffer the window manager is not reading. Draw it in full: each buffer
// is only touched every other frame. Stale after the next gfx_poll(), which
// is where a resize unmaps it.
u32 *gfx_begin_frame(struct gfx_window *w);

// Publishes what gfx_begin_frame() returned, unless it is identical to the
// frame already published. With gfx_set_target_fps(), then sleeps until the
// next frame is due.
void gfx_end_frame(struct gfx_window *w);

// For a program that knows when its frame changed: gfx_end_frame() then
// skips the pixel comparison and publishes only if gfx_mark_dirty() was
// called since the last gfx_end_frame(). The first frame is always
// published.
void gfx_set_manual_dirty(struct gfx_window *w, bool manual);
void gfx_mark_dirty(struct gfx_window *w);

// What the next gfx_end_frame() changed, for a host that wants to know (see
// GFX_FRAME_PRESENT). Reset to the whole frame after every publish.
void gfx_set_damage(struct gfx_window *w, i32 x0, i32 y0, i32 x1, i32 y1);

// False while the host may still be reading the buffer gfx_begin_frame()
// would return. Always true under a host that did not set
// GFX_FRAME_PRESENT.
bool gfx_can_draw(struct gfx_window *w);

// Only under a host that set GFX_FRAME_CURSOR.
void gfx_set_cursor(struct gfx_window *w, i32 x, i32 y,
                    const struct gfx_cursor *cursor);

// The reply channels of this window's in-flight event reads, for a program
// that sleeps until input instead of polling: once any is readable,
// gfx_poll()/gfx_next_key()/gfx_next_mouse() have something. They change
// as events are consumed, so ask again after each of those calls. Returns
// how many were written to `out`.
int gfx_pending_ods(struct gfx_window *w, int *out, int max);

// Paces gfx_end_frame() to at most `fps` frames a second; 0 turns pacing
// off, which is the default. A frame that runs late resets the schedule
// rather than being caught up.
void gfx_set_target_fps(struct gfx_window *w, u32 fps);

// Drains the control channel, including taking a new frame buffer after a
// resize, so call it before anything that reads the buffer or the size.
// False once the window should close:
//
//   while (gfx_poll(&win)) {
//     u32 *px = gfx_begin_frame(&win);
//     ... draw ...
//     gfx_end_frame(&win);
//     msleep(16);
//   }
//   gfx_window_close(&win);
bool gfx_poll(struct gfx_window *w);

// Declares this window's size, the only thing that changes it. On success
// the new buffer is mapped and w->width/w->height hold what the server
// clamped the request to.
WARN_UNUSED err_t gfx_window_set_size(struct gfx_window *w, u32 width,
                                      u32 height);

// True, clearing it, if the window manager suggested a size not yet
// answered. Only with `auto_resize` cleared; answer with
// gfx_window_set_size() or not at all.
bool gfx_take_resize_request(struct gfx_window *w, u32 *out_w, u32 *out_h);

// True once per completed resize, clearing it. The new buffer starts blank.
bool gfx_take_resized(struct gfx_window *w);

// Never wait: false means nothing is queued right now, or the stream was
// not requested at open time.
bool gfx_next_key(struct gfx_window *w, struct key_event *out);
bool gfx_next_mouse(struct gfx_window *w, struct mouse_event *out);

// Asks the window manager to show `title` in this window's title bar.
// Truncated to WM_TITLE_MAX - 1 characters.
WARN_UNUSED err_t gfx_set_title(struct gfx_window *w, const char *title);

// Adds a title-bar menu entry; `id` comes back through gfx_take_menu().
WARN_UNUSED err_t gfx_add_menu_item(struct gfx_window *w, u32 id,
                                    const char *label);

// True, clearing it, if a menu entry was picked and not yet collected.
bool gfx_take_menu(struct gfx_window *w, u32 *out_id);

#endif // GFX_CLIENT_H
