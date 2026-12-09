// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_GFXPROTO_H
#define SYS_GFXPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <stdbool.h>
#include <stddef.h>
#include <typedefs.h>

// The window-system protocol. A client reaches its window at "/graphics/self/":
//   frame     the shared-memory surface below; reopen it after a resize
//   keyboard  this window's key events
//   mouse     this window's mouse events
//   ctl       read struct wm_event, write struct wm_request
//   claim     a connection to this window, or to a new one stacked over it if
//             another client holds it; every client opens this first
//   new       a connection to a new, unrelated window
// A window lives while some process holds its ctl, keyboard or mouse.
// "/graphics/" holds screen, <id>/frame, <id>/info and new.

// ---------------------------------------------------------------- frame

#define GFX_FRAME_MAGIC 0x3058464Du // "MFX0"
#define GFX_FRAME_VERSION 3

// The host wants WM_REQ_PRESENT after every publish and answers each with
// WM_EVENT_PRESENTED. Set by display hosts, never by wmx.
#define GFX_FRAME_PRESENT (1u << 0)

// The host draws the pointer over whatever it shows, from WM_REQ_CURSOR, so
// the client leaves it out of its frames.
#define GFX_FRAME_CURSOR (1u << 1)

// A whole page, so both pixel buffers start page-aligned.
#define GFX_FRAME_HEADER_SIZE 4096

struct gfx_frame_header {
  u32 magic;
  u32 version;
  // What the server allocated; both sides check it against what they expect.
  u32 width;
  u32 height;
  // Which buffer holds a complete frame. Only the client writes it, after
  // drawing into the other one. No fences: relies on x86-TSO store order.
  volatile u32 front_index;
  // Bumped by the client on every publish, after front_index. Compared for
  // inequality only.
  volatile u32 frame_seq;
  // Bytes per row of both buffers.
  u32 pitch;
  u32 flags; // GFX_FRAME_*
};
_Static_assert(16 == offsetof(struct gfx_frame_header, front_index),
               "gfx_frame_header is ABI");
_Static_assert(32 == sizeof(struct gfx_frame_header),
               "gfx_frame_header is ABI");

static inline u64 gfx_buffer_stride(u32 pitch, u32 height) {
  u64 bytes = (u64)pitch * height;
  return (bytes + 4095) & ~(u64)4095;
}

static inline u64 gfx_frame_bytes_pitched(u32 pitch, u32 height) {
  return GFX_FRAME_HEADER_SIZE + 2 * gfx_buffer_stride(pitch, height);
}

static inline u64 gfx_frame_bytes(u32 width, u32 height) {
  return gfx_frame_bytes_pitched(width * (u32)sizeof(u32), height);
}

static inline u32 *gfx_buffer(struct gfx_frame_header *h, u32 index) {
  u64 stride = gfx_buffer_stride(h->pitch, h->height);
  return (u32 *)((u8 *)h + GFX_FRAME_HEADER_SIZE + (index & 1) * stride);
}

static inline u32 *gfx_front_buffer(struct gfx_frame_header *h) {
  return gfx_buffer(h, h->front_index);
}

static inline u32 *gfx_back_buffer(struct gfx_frame_header *h) {
  return gfx_buffer(h, 1 - (h->front_index & 1));
}

// Both sides check this on map.
static inline bool gfx_frame_valid(const struct gfx_frame_header *h,
                                   u32 width, u32 height) {
  return GFX_FRAME_MAGIC == h->magic && GFX_FRAME_VERSION == h->version &&
         width == h->width && height == h->height && 0 != width &&
         0 != height && h->pitch >= width * sizeof(u32) &&
         0 == h->pitch % sizeof(u32);
}

// ------------------------------------------------------- input events

// Produced by ps2d, routed per window by the window manager.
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
_Static_assert(4 == sizeof(struct key_event), "key_event is ABI");

struct mouse_event {
  u8 buttons;
  u8 reserved[3];
  // Window-local: the origin is the content area's top-left.
  i32 x;
  i32 y;
};
_Static_assert(4 == offsetof(struct mouse_event, x), "mouse_event is ABI");
_Static_assert(12 == sizeof(struct mouse_event), "mouse_event is ABI");

// --------------------------------------------------------- ctl: events

// Read from "ctl". The window manager talking to the application.

// Asks the window to go away. A client that ignores it keeps its window.
#define WM_EVENT_CLOSE 1
// a = 1 gained focus, 0 lost it.
#define WM_EVENT_FOCUS 2
// The window manager suggests a x b. Only the client's WM_REQ_RESIZE changes
// the size.
#define WM_EVENT_RESIZE 3
// a = 1 this window's surface is on screen, 0 a window stacked over it hides
// it. A hidden window may keep drawing.
#define WM_EVENT_VISIBLE 4
// The user picked one of this window's title-bar menu entries. a = the id
// given to WM_REQ_ADD_MENU_ITEM.
#define WM_EVENT_MENU 5
// a = the frame_seq of a WM_REQ_PRESENT the host is finished with: the
// buffer that was front before that publish may be drawn into again.
// Only sent by a host that set GFX_FRAME_PRESENT.
#define WM_EVENT_PRESENTED 6

struct wm_event {
  u32 type;
  u32 a;
  u32 b;
};
_Static_assert(12 == sizeof(struct wm_event), "wm_event is ABI");

// ------------------------------------------------------- ctl: requests

// Written to "ctl". The application talking to the window manager.

// data[] holds the title, NUL-terminated.
#define WM_REQ_SET_TITLE 1
// "I am now a x b", the only thing that changes a window's size. The server
// bounds it; when the write returns the new buffer exists, and reopening
// "frame" collects it.
#define WM_REQ_RESIZE 2

// Adds an entry to this window's title-bar menu. a = an id of the client's
// choosing, data[] = the label, NUL-terminated. Picking it sends
// WM_EVENT_MENU with that id. Entries die with the window.
#define WM_REQ_ADD_MENU_ITEM 3

// "front_index now names a new frame." a = its frame_seq, data[] = struct
// gfx_damage. Only sent to a host that set GFX_FRAME_PRESENT.
#define WM_REQ_PRESENT 4

// The pointer's centre is now (a, b), data[] = struct gfx_cursor. Only sent
// to a host that set GFX_FRAME_CURSOR.
#define WM_REQ_CURSOR 5

struct gfx_cursor {
  u32 colour; // 0xAARRGGBB
  u32 size;   // a size x size square
};
_Static_assert(8 == sizeof(struct gfx_cursor), "gfx_cursor is ABI");

// What changed since the previous publish, in pixels, x1/y1 exclusive.
// x0 >= x1 means the whole frame.
struct gfx_damage {
  i32 x0, y0, x1, y1;
};
_Static_assert(16 == sizeof(struct gfx_damage), "gfx_damage is ABI");

// The window manager's palette, every field 0xAARRGGBB with alpha not
// blended. Opening "theme" on "/graphics/wm/" gives a channel whose reads
// return the palette and whose writes replace it from the next frame.
struct wm_theme {
  u32 desktop;
  u32 cursor;

  u32 border; // 1px outline around the whole frame

  u32 title_bg;
  u32 title_bg_unfocused;
  u32 title_text;
  u32 title_text_unfocused;

  // Light on the top/left edge, dark on the bottom/right.
  u32 bevel_light;
  u32 bevel_dark;
  u32 bevel_light_unfocused;
  u32 bevel_dark_unfocused;

  u32 button_glyph;
  u32 button_hover_bg;

  // Left-to-right gradient across the resize bar.
  u32 resize_left;
  u32 resize_right;
  // The groove between the bar's drag handles: one dark pixel, one light.
  u32 resize_groove_dark;
  u32 resize_groove_light;
  // The outline dragged during a resize.
  u32 resize_outline;
};
_Static_assert(72 == sizeof(struct wm_theme), "wm_theme is ABI");

// One message on the channel open("/graphics/wm/wallpaper") returns: this,
// then the writer end of a reply channel, then the pixels' shm unless the
// mode is WM_WALLPAPER_NONE. The reply is one u32 err_t. The pixels are
// 0xAARRGGBB, `height` rows of `stride` bytes from offset 0.
#define WM_WALLPAPER_NONE 0
#define WM_WALLPAPER_CENTER 1
#define WM_WALLPAPER_MAXIMIZE 2
#define WM_WALLPAPER_STRETCH 3
#define WM_WALLPAPER_TILE 4
#define WM_WALLPAPER_ZOOM 5

#define WM_WALLPAPER_MAX_SIDE 8192

#define WM_WALLPAPER_REPLY 0
#define WM_WALLPAPER_PIXELS 1

struct wm_wallpaper {
  u32 mode;
  u32 width;
  u32 height;
  u32 stride;
};
_Static_assert(16 == sizeof(struct wm_wallpaper), "wm_wallpaper is ABI");

#define WM_TITLE_MAX 64

// What a read on "/graphics/<id>/info" returns. `id` is never reused.
struct wm_window_info {
  u32 id;
  i32 x, y;
  u32 width, height;
  u32 visible;
  char title[WM_TITLE_MAX];
};
_Static_assert(24 == offsetof(struct wm_window_info, title),
               "wm_window_info is ABI");
_Static_assert(24 + WM_TITLE_MAX == sizeof(struct wm_window_info),
               "wm_window_info is ABI");

struct wm_request {
  u32 type;
  u32 a;
  u32 b;
  char data[WM_TITLE_MAX];
};
_Static_assert(12 + WM_TITLE_MAX == sizeof(struct wm_request),
               "wm_request is ABI");

#ifdef __cplusplus
}
#endif
#endif // SYS_GFXPROTO_H
