// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/uptime.h>
#include <string.h>
#include <font8x8.h>
#include <sys/shm.h>
#include <sys/gfxproto.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"
#include "../libgfx/gfx_client.h"

#define LOG(fmt, ...) logmsg("wmx", fmt, ##__VA_ARGS__)

// Off by default: it fetches 21MB and holds a core for thirty seconds.
#ifndef WMX_SPAWN_VIDPLAY
#define WMX_SPAWN_VIDPLAY 0
#endif
// gfxtool's selftest: claiming, creation, lifetime, "/graphics/". A test.
#ifndef WMX_SPAWN_GFXTOOL
#define WMX_SPAWN_GFXTOOL 0
#endif
// A second wmx inside a window of the first. A test.
#ifndef WMX_SPAWN_NESTED
#define WMX_SPAWN_NESTED 0
#endif
#define WMX_VIDPLAY_CLIP "/av_480.ts"
#define WMX_VIDPLAY_W 640
#define WMX_VIDPLAY_H 480

// A window lives while its "ctl", "keyboard" and "mouse" are held, never
// while a name reaches it: every descendant of a client inherits the name.

#define WMX_WIN_KEY_EVENT_MAX 64
#define WMX_WIN_MOUSE_EVENT_MAX 32
// Discrete state changes, not a stream.
#define WMX_WIN_WM_EVENT_MAX 8
#define WMX_DRAIN_MAX 32
#define WMX_CURSOR_SIZE 8

// --- window frame geometry ---
// A window's own size is its content area; the frame wraps around it.
//
//   (w->x, w->y)
//     +--------------------------------------+  WMX_BORDER
//     | +----------------------------------+ |
//     | | [title]  centred title      [x]  | |  WMX_TITLEBAR_HEIGHT
//     | +----------------------------------+ |
//     | |                                  | |
//     | |          client content          | |  w->height
//     | |                                  | |
//     | +----------------------------------+ |  WMX_BORDER
//     | |  resize  |    bar     |  resize  | |  WMX_RESIZEBAR_HEIGHT
//     | +----------------------------------+ |
//     +--------------------------------------+
#define WMX_BORDER 1
#define WMX_TITLEBAR_HEIGHT 20
#define WMX_RESIZEBAR_HEIGHT 8
// The resize bar's ends move a side and the bottom, its middle only the bottom.
#define WMX_RESIZE_CORNER 28

#define WMX_RESIZE_LEFT 0
#define WMX_RESIZE_MIDDLE 1
#define WMX_RESIZE_RIGHT 2

// A zero or negative size would be an invalid shm allocation.
#define WMX_MIN_CONTENT_W 80
#define WMX_MIN_CONTENT_H 40

#define WMX_FRAME_EXTRA_W (2 * WMX_BORDER)
#define WMX_FRAME_EXTRA_H                                                      \
  (3 * WMX_BORDER + WMX_TITLEBAR_HEIGHT + WMX_RESIZEBAR_HEIGHT)

// The most of the screen a frame gets at its client's own request, rather
// than the user's.
#define WMX_CLIENT_SIZE_PERCENT 90

#define WMX_CLOSE_BUTTON_INSET 1
#define WMX_CLOSE_BUTTON_SIZE (WMX_TITLEBAR_HEIGHT - 2 * WMX_CLOSE_BUTTON_INSET)
#define WMX_CLOSE_GLYPH_INSET 4

#define WMX_MENU_ITEM_H 18
#define WMX_MENU_PAD_X 10
#define WMX_MENU_BUTTON 2 // right, per ps2d's packet (left is 1)

#define WMX_TITLE_PAD_X 6
#define WMX_TITLE_CELL_W 8
#define WMX_TITLE_CELL_H 8

static struct wm_theme theme = {
    .desktop = 0xFF1E1E1E,
    .cursor = 0xFFFFFF00,

    .border = 0xFF222121,

    .title_bg = 0xFFA39D80,
    .title_bg_unfocused = 0xFF6E6A5A,
    .title_text = 0xFFCECAB7,
    .title_text_unfocused = 0xFF9A9684,

    .bevel_light = 0xFFD1CCB9,
    .bevel_dark = 0xFF454030,
    .bevel_light_unfocused = 0xFF8C8878,
    .bevel_dark_unfocused = 0xFF3A382F,

    .button_glyph = 0xFFDCD8C6,
    .button_hover_bg = 0xFFB9B396,

    .resize_left = 0xFF3D3C3F,
    .resize_right = 0xFFB2B2B6,
    .resize_groove_dark = 0xFF2A2A2C,
    .resize_groove_light = 0xFFD8D8DC,
    .resize_outline = 0xFFD1CCB9,
};

// Hardcoded: there is no notion of an installed application.
struct program_entry {
  const char *label;
  const char *path;
  const char *name;
  u32 width, height;
};

static const struct program_entry programs[] = {
    {"Terminal", "/bin/terminal", "terminal", 640, 384},
    {"Settings", "/bin/settings", "settings", 420, 460},
    {"System monitor", "/bin/sysmon", "sysmon", 480, 560},
    {"Test window", "/bin/testgui", "testgui", 400, 300},
};

#define WMX_PROGRAM_COUNT ((int)(sizeof(programs) / sizeof(*programs)))

// Built when a menu opens. The desktop's and a title bar's differ only in
// their items, so one drawing and hit-testing path serves both.
enum menu_kind {
  MENU_SPAWN,  // launch programs[index]
  MENU_CLOSE,  // ask windows[slot] to close
  MENU_CLIENT, // tell windows[slot] its own entry `id` was picked
};

struct menu_item {
  char label[WM_TITLE_MAX];
  int kind;
  int index;   // MENU_SPAWN
  int slot;    // MENU_CLOSE, MENU_CLIENT
  u32 win_id;  // which window that slot held when the menu opened
  u32 id;      // MENU_CLIENT
};

// Entries a client registered for its own title bar (WM_REQ_ADD_MENU_ITEM).
#define WMX_WIN_MENU_MAX 8

#define WMX_MENU_MAX (WMX_WIN_MENU_MAX + 4)

static bool menu_open = false;
static int menu_x = 0, menu_y = 0;
// -1 for none. Hover only: a press dismisses the menu, leaving it does not.
static int menu_hover = -1;
static struct menu_item menu_items[WMX_MENU_MAX];
static int menu_count = 0;

struct parked_read {
  bool active;
  struct fs_server_request *r;
};

struct window {
  bool in_use;

  int shm;           // -1 until the client opens "frame"
  void *pixels;      // a gfx_frame_header region: see window_front_buffer()
  u32 width, height; // content size

  int x, y; // top-left of the whole frame, screen coordinates

  int kb_conn; // -1 until the client opens "keyboard"
  int mouse_conn;
  int ctl_conn;

  // Reads that found nothing queued, answered by deliver_parked().
  struct parked_read park_kb, park_mouse, park_ctl;

  // Never used to kill: closing is cooperative. Held for waitod(), so a
  // dead client is reaped here rather than left for pid 1.
  int proc;

  // What "/graphics/<id>/" names. Not the slot index: slots are reused.
  u32 id;

  // -1 normally. A claim gets its own slot over its parent's, since two
  // clients cannot share one region's front_index.
  int stacked_on;
  int stack_child;

  // False once nobody holds the window. in_use stays set until every
  // channel's wmx_close() arrives, or stragglers land on a reused slot.
  bool alive;

  // Until set, handles alone hold the window up, so an app that dies before
  // its first open still takes its window with it.
  bool had_client;

  char title[WM_TITLE_MAX];

  struct {
    u32 id;
    char label[WM_TITLE_MAX];
  } menu[WMX_WIN_MENU_MAX];
  size_t menu_count;

  // A left-edge resize is pending: window_apply_size() keeps the right edge.
  bool resize_anchor_right;
  // The next size the client declares answers the user's drag.
  bool resize_from_user;

  struct key_event kb_queue[WMX_WIN_KEY_EVENT_MAX];
  size_t kb_head, kb_count;
  struct mouse_event mouse_queue[WMX_WIN_MOUSE_EVENT_MAX];
  size_t mouse_head, mouse_count;
  struct wm_event ev_queue[WMX_WIN_WM_EVENT_MAX];
  size_t ev_head, ev_count;
};

// Not one per app: each claim stacks another slot.
#define WMX_MAX_WINDOWS 32

// Placeholder: a "new" client declares its size over "ctl" before "frame".
#define WMX_NEW_CONTENT_W 320
#define WMX_NEW_CONTENT_H 200

#define WMX_MAX_SPAWN_ARGS 4
static struct window windows[WMX_MAX_WINDOWS];

// Visible windows only, back-to-front. Drawing, the change hash and
// hit-testing walk only this, so removing a window from it hides it.
static int z_order[WMX_MAX_WINDOWS];
static size_t z_count = 0;

static u32 next_window_id = 1;

// Under the cursor, re-evaluated on every mouse event; -1 is the desktop.
static int focused_slot = -1;
static bool dragging = false;
static int drag_slot = -1;
static int drag_offset_x = 0, drag_offset_y = 0;

// A content-area press grabs the pointer until every button is up, or the
// client misses the release and thinks the button is still held.
static int mouse_grab_slot = -1;

// Nothing is reallocated until the button comes up; only an outline moves.
static bool resizing = false;
static int resize_slot = -1;
static int resize_segment_held = WMX_RESIZE_MIDDLE;
static int resize_anchor_x = 0, resize_anchor_y = 0; // cursor at press
static int resize_orig_x = 0, resize_orig_y = 0;     // window pos at press
static u32 resize_orig_w = 0, resize_orig_h = 0;     // content size at press
// The live outline, and what gets committed on release.
static int resize_new_x = 0, resize_new_y = 0;
static u32 resize_new_w = 0, resize_new_h = 0;

static int cursor_x = 0, cursor_y = 0;
// Every button: a press on any of them can take the grab.
static u8 prev_buttons = 0;
static int wmx_next_cascade = 0;

static u32 fb_width, fb_height;
static u32 *fb_pixels;      // the host window's back buffer
static u32 fb_stride;       // fb_pixels row length in pixels
static u32 *back_fb_pixels; // wmx's own off-screen composite target
// A gfx_frame_header region like a window's, so "/graphics/0/frame" has the
// same shape and a reader only ever sees a finished, flipped screen.
static int back_fb = -1;
static struct gfx_frame_header *screen_region = NULL;
static u64 screen_region_bytes = 0;

// "--root": the desktop guisetup started, rather than a wmx inside a window.
static bool root = false;
static struct gfx_window host;

static bool host_draws_cursor(void) {
  return host.frame && (host.frame->flags & GFX_FRAME_CURSOR);
}

static int clampi(int v, int lo, int hi) {
  if (hi < lo) {
    return lo;
  }
  if (v < lo) {
    return lo;
  }
  if (v > hi) {
    return hi;
  }
  return v;
}

// Half-open, x0 <= x < x1.
struct drect {
  int x0, y0, x1, y1;
};

// Everything the primitives below draw is clipped to this as well as to the
// surface, so wmx_composite() can redraw just the damaged part of a screen.
static struct drect draw_clip = {-0x7FFFFFFF, -0x7FFFFFFF, 0x7FFFFFFF,
                                 0x7FFFFFFF};

static bool in_draw_clip(int x, int y) {
  return x >= draw_clip.x0 && x < draw_clip.x1 && y >= draw_clip.y0 &&
         y < draw_clip.y1;
}

static void fill_rect(u32 *px, u32 fb_w, u32 fb_h, int x, int y, int w, int h,
                      u32 color) {
  int x0 = x > draw_clip.x0 ? x : draw_clip.x0;
  int y0 = y > draw_clip.y0 ? y : draw_clip.y0;
  int x1 = x + w < draw_clip.x1 ? x + w : draw_clip.x1;
  int y1 = y + h < draw_clip.y1 ? y + h : draw_clip.y1;
  x = x0 < 0 ? 0 : x0;
  y = y0 < 0 ? 0 : y0;
  w = (x1 > (int)fb_w ? (int)fb_w : x1) - x;
  h = (y1 > (int)fb_h ? (int)fb_h : y1) - y;
  if (w <= 0 || h <= 0) {
    return;
  }
  for (int row = y; row < y + h; row++) {
    for (int col = x; col < x + w; col++) {
      px[(size_t)row * fb_w + (size_t)col] = color;
    }
  }
}

// --- frame geometry ---
// Everything that locates a window's pieces goes through these.

static int frame_width(const struct window *w) {
  return (int)w->width + WMX_FRAME_EXTRA_W;
}

static int frame_height(const struct window *w) {
  return (int)w->height + WMX_FRAME_EXTRA_H;
}

static int content_x(const struct window *w) { return w->x + WMX_BORDER; }

static int content_y(const struct window *w) {
  return w->y + WMX_BORDER + WMX_TITLEBAR_HEIGHT;
}

static int titlebar_y(const struct window *w) { return w->y + WMX_BORDER; }

// A border below the content, or the gradient's dark end merges with a
// dark client.
static int resizebar_y(const struct window *w) {
  return content_y(w) + (int)w->height + WMX_BORDER;
}

// Which of the three handles `px` falls in, for a press already known
// to be on this window's resize bar.
static int resize_segment(const struct window *w, int px) {
  int bar_left = w->x + WMX_BORDER;
  int offset = px - bar_left;
  if (offset < WMX_RESIZE_CORNER) {
    return WMX_RESIZE_LEFT;
  }
  if (offset >= (int)w->width - WMX_RESIZE_CORNER) {
    return WMX_RESIZE_RIGHT;
  }
  return WMX_RESIZE_MIDDLE;
}

static bool in_resizebar(const struct window *w, int px, int py) {
  int y = resizebar_y(w);
  return py >= y && py < y + WMX_RESIZEBAR_HEIGHT &&
         px >= w->x + WMX_BORDER && px < w->x + WMX_BORDER + (int)w->width;
}

// --- drawing primitives ---

static void draw_bevel(u32 *px, u32 fb_w, u32 fb_h, int x, int y, int w, int h,
                       u32 fill, u32 light, u32 dark) {
  if (w <= 0 || h <= 0) {
    return;
  }
  fill_rect(px, fb_w, fb_h, x, y, w, h, fill);
  fill_rect(px, fb_w, fb_h, x, y, w, 1, light);              // top
  fill_rect(px, fb_w, fb_h, x, y, 1, h, light);              // left
  fill_rect(px, fb_w, fb_h, x, y + h - 1, w, 1, dark);       // bottom
  fill_rect(px, fb_w, fb_h, x + w - 1, y, 1, h, dark);       // right
}

static void draw_outline(u32 *px, u32 fb_w, u32 fb_h, int x, int y, int w,
                         int h, u32 color) {
  if (w <= 0 || h <= 0) {
    return;
  }
  fill_rect(px, fb_w, fb_h, x, y, w, 1, color);
  fill_rect(px, fb_w, fb_h, x, y + h - 1, w, 1, color);
  fill_rect(px, fb_w, fb_h, x, y, 1, h, color);
  fill_rect(px, fb_w, fb_h, x + w - 1, y, 1, h, color);
}

static void draw_hgradient(u32 *px, u32 fb_w, u32 fb_h, int x, int y, int w,
                           int h, u32 from, u32 to) {
  if (w <= 0 || h <= 0 || y + h <= draw_clip.y0 || y >= draw_clip.y1) {
    return;
  }
  int span = (w > 1) ? (w - 1) : 1;
  int first = draw_clip.x0 > x ? draw_clip.x0 - x : 0;
  int end = draw_clip.x1 < x + w ? draw_clip.x1 - x : w;
  for (int col = first; col < end; col++) {
    u32 c = 0xFF000000;
    for (int shift = 0; shift <= 16; shift += 8) {
      u32 a = (from >> shift) & 0xFF;
      u32 b = (to >> shift) & 0xFF;
      u32 v = a + (u32)(((int)b - (int)a) * col / span);
      c |= (v & 0xFF) << shift;
    }
    fill_rect(px, fb_w, fb_h, x + col, y, 1, h, c);
  }
}

// Clipped per pixel: the title strip's right edge cuts glyphs in half.
static void draw_char(u32 *px, u32 fb_w, u32 fb_h, int x, int y, char c,
                      u32 color, int clip_right) {
  const unsigned char *bitmap = font8x8_basic[(unsigned char)c & 0x7F];
  for (int row = 0; row < WMX_TITLE_CELL_H; row++) {
    int sy = y + row;
    if (sy < 0 || sy >= (int)fb_h) {
      continue;
    }
    for (int col = 0; col < WMX_TITLE_CELL_W; col++) {
      if (!(bitmap[row] & (1 << col))) {
        continue;
      }
      int sx = x + col;
      if (sx < 0 || sx >= (int)fb_w || sx >= clip_right ||
          !in_draw_clip(sx, sy)) {
        continue;
      }
      px[(size_t)sy * fb_w + (size_t)sx] = color;
    }
  }
}

// Stops at clip_right, so a long title never reaches the close button.
static void draw_string(u32 *px, u32 fb_w, u32 fb_h, int x, int y,
                        const char *str, u32 color, int clip_right) {
  for (int i = 0; str[i]; i++) {
    int cx = x + i * WMX_TITLE_CELL_W;
    if (cx >= clip_right) {
      return;
    }
    draw_char(px, fb_w, fb_h, cx, y, str[i], color, clip_right);
  }
}

static void draw_close_glyph(u32 *px, u32 fb_w, u32 fb_h, int bx, int by,
                             int size, u32 color) {
  int lo = WMX_CLOSE_GLYPH_INSET;
  int hi = size - WMX_CLOSE_GLYPH_INSET - 1;
  for (int i = lo; i <= hi; i++) {
    // i down the first diagonal, hi + lo - i back up the second; t is 2px.
    int rows[2] = {by + i, by + (hi + lo - i)};
    for (int d = 0; d < 2; d++) {
      for (int t = 0; t < 2; t++) {
        int sx = bx + i + t;
        int sy = rows[d];
        if (sx < 0 || sx >= (int)fb_w || sy < 0 || sy >= (int)fb_h ||
            !in_draw_clip(sx, sy)) {
          continue;
        }
        px[(size_t)sy * fb_w + (size_t)sx] = color;
      }
    }
  }
}

// No handle keeps its window alive. Keyed by od, sound only because
// window_die() closes every one.
#define WMX_MAX_HANDLES (3 * WMX_MAX_WINDOWS)

static struct {
  int od;
  int slot;
} win_handles[WMX_MAX_HANDLES];

static int find_window_by_conn(int conn) {
  for (int i = 0; i < WMX_MAX_HANDLES; i++) {
    if (-1 != win_handles[i].od && win_handles[i].od == conn) {
      return win_handles[i].slot;
    }
  }
  return -1;
}

static bool remember_handle(int conn, int slot) {
  for (int i = 0; i < WMX_MAX_HANDLES; i++) {
    if (-1 == win_handles[i].od) {
      win_handles[i].od = conn;
      win_handles[i].slot = slot;
      return true;
    }
  }
  return false;
}

static bool handles_available(void) {
  for (int i = 0; i < WMX_MAX_HANDLES; i++) {
    if (-1 == win_handles[i].od) {
      return true;
    }
  }
  return false;
}

// Any handle on this window; none is distinguishable from another.
static int slot_handle(int slot) {
  for (int i = 0; i < WMX_MAX_HANDLES; i++) {
    if (-1 != win_handles[i].od && win_handles[i].slot == slot) {
      return win_handles[i].od;
    }
  }
  return -1;
}

static void forget_handle(int conn) {
  for (int i = 0; i < WMX_MAX_HANDLES; i++) {
    if (win_handles[i].od == conn) {
      win_handles[i].od = -1;
      win_handles[i].slot = -1;
    }
  }
}

static int find_window_by_id(u32 id) {
  for (int i = 0; i < WMX_MAX_WINDOWS; i++) {
    if (windows[i].in_use && windows[i].alive && windows[i].id == id) {
      return i;
    }
  }
  return -1;
}

static int find_window_by_kb_conn(int conn) {
  for (int i = 0; i < WMX_MAX_WINDOWS; i++) {
    if (windows[i].in_use && windows[i].kb_conn == conn) {
      return i;
    }
  }
  return -1;
}

static int find_window_by_mouse_conn(int conn) {
  for (int i = 0; i < WMX_MAX_WINDOWS; i++) {
    if (windows[i].in_use && windows[i].mouse_conn == conn) {
      return i;
    }
  }
  return -1;
}

// --- the desktop capabilities ---
// "/graphics/wm/" is the desktop itself; "/graphics/" is every live window,
// and holding it means reading and writing anyone's pixels.
#define WMX_MAX_WM_CONNS WMX_MAX_WINDOWS

// Connections handed out as "/graphics/wm/".
static int wm_conns[WMX_MAX_WM_CONNS];
// Channels minted by opening "theme" on one of those.
static int theme_conns[WMX_MAX_WM_CONNS];
// Connections handed out as "/graphics/".
static int root_conns[WMX_MAX_WM_CONNS];
// Channels minted by opening "<id>/info". Keyed by id, not slot, so one that
// outlives its window reads as gone. Id 0 is the desktop.
static struct {
  int od;
  u32 id;
} info_conns[WMX_MAX_WM_CONNS];

static bool is_wm_conn(int conn) {
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    if (-1 != wm_conns[i] && wm_conns[i] == conn) {
      return true;
    }
  }
  return false;
}

static bool is_root_conn(int conn) {
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    if (-1 != root_conns[i] && root_conns[i] == conn) {
      return true;
    }
  }
  return false;
}

static bool is_info_conn(int conn) {
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    if (-1 != info_conns[i].od && info_conns[i].od == conn) {
      return true;
    }
  }
  return false;
}

// -1 for the desktop and for a window since gone: info_conn_is_desktop()
// and is_info_conn() tell those apart.
static int find_window_by_info_conn(int conn) {
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    if (-1 != info_conns[i].od && info_conns[i].od == conn) {
      return (0 == info_conns[i].id) ? -1 : find_window_by_id(info_conns[i].id);
    }
  }
  return -1;
}

static bool info_conn_is_desktop(int conn) {
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    if (-1 != info_conns[i].od && info_conns[i].od == conn) {
      return 0 == info_conns[i].id;
    }
  }
  return false;
}

static bool remember_info_conn(int conn, u32 id) {
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    if (-1 == info_conns[i].od) {
      info_conns[i].od = conn;
      info_conns[i].id = id;
      return true;
    }
  }
  return false;
}

static bool is_theme_conn(int conn) {
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    if (-1 != theme_conns[i] && theme_conns[i] == conn) {
      return true;
    }
  }
  return false;
}

static bool remember_theme_conn(int conn) {
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    if (-1 == theme_conns[i]) {
      theme_conns[i] = conn;
      return true;
    }
  }
  return false;
}

static void forget_wm_conn(int conn) {
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    if (wm_conns[i] == conn) {
      wm_conns[i] = -1;
    }
    if (theme_conns[i] == conn) {
      theme_conns[i] = -1;
    }
    if (root_conns[i] == conn) {
      root_conns[i] = -1;
    }
    if (info_conns[i].od == conn) {
      info_conns[i].od = -1;
      info_conns[i].id = 0;
    }
  }
}

// --- the wallpaper ---
// The source stays in the client's shm, charged to its allocator; wmx pays
// only for `desktop_px`, which is screen-sized whatever the client sent.

static struct {
  int od;
  bool doomed;
} wallpaper_conns[WMX_MAX_WM_CONNS];

static struct wm_wallpaper wallpaper = {WM_WALLPAPER_NONE, 0, 0, 0};
static const u8 *wallpaper_px;
static size_t wallpaper_mapped;
static u32 wallpaper_generation = 0;

// fb_width x fb_height, rebuilt whenever its key below goes stale. NULL
// draws theme.desktop.
static u32 *desktop_px;
static u32 desktop_w, desktop_h, desktop_colour, desktop_generation;
static bool desktop_keyed = false;

static u32 blend_over(u32 px, u32 under) {
  u32 a = px >> 24;
  if (255 == a) {
    return px;
  }
  u32 r = (((px >> 16) & 0xFF) * a + ((under >> 16) & 0xFF) * (255 - a)) / 255;
  u32 g = (((px >> 8) & 0xFF) * a + ((under >> 8) & 0xFF) * (255 - a)) / 255;
  u32 b = ((px & 0xFF) * a + (under & 0xFF) * (255 - a)) / 255;
  return 0xFF000000 | r << 16 | g << 8 | b;
}

static const u32 *wallpaper_row(u32 y) {
  return (const u32 *)(wallpaper_px + (size_t)y * wallpaper.stride);
}

static u32 lerp_px(u32 p, u32 q, u32 f) {
  u32 out = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    u32 a = (p >> shift) & 0xFF;
    u32 b = (q >> shift) & 0xFF;
    out |= ((a * (65536 - f) + b * f) >> 16) << shift;
  }
  return out;
}

// 16.16 position of output index i's centre, in [0, src - 1].
static u32 sample_at(u32 i, u32 src, u32 dst) {
  i64 s = (i64)((2 * (u64)i + 1) * src * 65536 / (2 * (u64)dst)) - 32768;
  i64 max = (i64)(src - 1) << 16;
  return (u32)(s < 0 ? 0 : s > max ? max : s);
}

// Source rect (cx, cy, cw, ch) onto desktop_px at (dx, dy, dw, dh): box
// average shrinking, bilinear enlarging.
static void wallpaper_scale(u32 cx, u32 cy, u32 cw, u32 ch, u32 dx, u32 dy,
                            u32 dw, u32 dh) {
  bool enlarge = cw <= dw && ch <= dh && (cw < dw || ch < dh);
  for (u32 r = 0; r < dh; r++) {
    u32 *out = &desktop_px[(size_t)(dy + r) * desktop_w + dx];
    if (enlarge) {
      u32 sy = sample_at(r, ch, dh);
      u32 y0 = cy + (sy >> 16);
      u32 y1 = y0 + 1 < cy + ch ? y0 + 1 : y0;
      const u32 *top = wallpaper_row(y0);
      const u32 *bottom = wallpaper_row(y1);
      for (u32 c = 0; c < dw; c++) {
        u32 sx = sample_at(c, cw, dw);
        u32 x0 = cx + (sx >> 16);
        u32 x1 = x0 + 1 < cx + cw ? x0 + 1 : x0;
        u32 upper = lerp_px(top[x0], top[x1], sx & 0xFFFF);
        u32 lower = lerp_px(bottom[x0], bottom[x1], sx & 0xFFFF);
        out[c] = blend_over(lerp_px(upper, lower, sy & 0xFFFF), desktop_colour);
      }
      continue;
    }
    u32 y0 = cy + (u32)((u64)r * ch / dh);
    u32 y1 = cy + (u32)((u64)(r + 1) * ch / dh);
    y1 = y1 > y0 ? y1 : y0 + 1;
    for (u32 c = 0; c < dw; c++) {
      u32 x0 = cx + (u32)((u64)c * cw / dw);
      u32 x1 = cx + (u32)((u64)(c + 1) * cw / dw);
      x1 = x1 > x0 ? x1 : x0 + 1;
      u64 sum[4] = {0, 0, 0, 0};
      for (u32 y = y0; y < y1; y++) {
        const u32 *row = wallpaper_row(y);
        for (u32 x = x0; x < x1; x++) {
          u32 p = row[x];
          sum[0] += p & 0xFF;
          sum[1] += (p >> 8) & 0xFF;
          sum[2] += (p >> 16) & 0xFF;
          sum[3] += p >> 24;
        }
      }
      u64 n = (u64)(y1 - y0) * (x1 - x0);
      u32 p = (u32)(sum[0] / n) | (u32)(sum[1] / n) << 8 |
              (u32)(sum[2] / n) << 16 | (u32)(sum[3] / n) << 24;
      out[c] = blend_over(p, desktop_colour);
    }
  }
}

// One axis of --center: crop what overflows, centre what does not.
static void center_span(u32 src, u32 dst, u32 *crop_at, u32 *len,
                        u32 *place_at) {
  *len = src < dst ? src : dst;
  *crop_at = src > dst ? (src - dst) / 2 : 0;
  *place_at = dst > src ? (dst - src) / 2 : 0;
}

static void desktop_paint(void) {
  u32 fw = desktop_w, fh = desktop_h;
  u32 sw = wallpaper.width, sh = wallpaper.height;
  for (size_t i = 0; i < (size_t)fw * fh; i++) {
    desktop_px[i] = desktop_colour;
  }
  switch (wallpaper.mode) {
  case WM_WALLPAPER_CENTER: {
    u32 cx, cw, dx, cy, ch, dy;
    center_span(sw, fw, &cx, &cw, &dx);
    center_span(sh, fh, &cy, &ch, &dy);
    wallpaper_scale(cx, cy, cw, ch, dx, dy, cw, ch);
    break;
  }
  case WM_WALLPAPER_MAXIMIZE: {
    u32 dw = fw, dh = fh;
    if ((u64)sw * fh > (u64)sh * fw) {
      dh = (u32)((u64)sh * fw / sw);
    } else {
      dw = (u32)((u64)sw * fh / sh);
    }
    dw = dw ? dw : 1;
    dh = dh ? dh : 1;
    wallpaper_scale(0, 0, sw, sh, (fw - dw) / 2, (fh - dh) / 2, dw, dh);
    break;
  }
  case WM_WALLPAPER_STRETCH:
    wallpaper_scale(0, 0, sw, sh, 0, 0, fw, fh);
    break;
  case WM_WALLPAPER_TILE:
    for (u32 y = 0; y < fh; y++) {
      const u32 *row = wallpaper_row(y % sh);
      u32 *out = &desktop_px[(size_t)y * fw];
      for (u32 x = 0; x < fw; x++) {
        out[x] = blend_over(row[x % sw], desktop_colour);
      }
    }
    break;
  case WM_WALLPAPER_ZOOM: {
    u32 cw = sw, ch = sh;
    if ((u64)sw * fh > (u64)sh * fw) {
      cw = (u32)((u64)sh * fw / fh);
    } else {
      ch = (u32)((u64)sw * fh / fw);
    }
    cw = cw ? cw : 1;
    ch = ch ? ch : 1;
    wallpaper_scale((sw - cw) / 2, (sh - ch) / 2, cw, ch, 0, 0, fw, fh);
    break;
  }
  }
}

// False if desktop_px could not be had; the desktop is then plain.
static bool desktop_fit(void) {
  if (desktop_keyed && desktop_w == fb_width && desktop_h == fb_height &&
      desktop_colour == theme.desktop &&
      desktop_generation == wallpaper_generation) {
    return WM_WALLPAPER_NONE == wallpaper.mode || desktop_px;
  }
  bool resized = desktop_w != fb_width || desktop_h != fb_height;
  desktop_keyed = true;
  desktop_w = fb_width;
  desktop_h = fb_height;
  desktop_colour = theme.desktop;
  desktop_generation = wallpaper_generation;
  if (WM_WALLPAPER_NONE == wallpaper.mode || resized) {
    free(desktop_px);
    desktop_px = NULL;
  }
  if (WM_WALLPAPER_NONE == wallpaper.mode) {
    return true;
  }
  if (!desktop_px &&
      !(desktop_px = malloc((size_t)desktop_w * desktop_h * sizeof(u32)))) {
    LOG("no memory for a %ux%u wallpaper\n", desktop_w, desktop_h);
    return false;
  }
  desktop_paint();
  return true;
}

static void wallpaper_unmap(void) {
  if (wallpaper_px) {
    UNUSED(sa_munmap((void *)wallpaper_px, wallpaper_mapped));
  }
  wallpaper_px = NULL;
  wallpaper_mapped = 0;
  wallpaper.mode = WM_WALLPAPER_NONE;
  wallpaper_generation++;
}

static err_t wallpaper_apply(const struct wm_wallpaper *req, int shm) {
  if (WM_WALLPAPER_NONE == req->mode) {
    wallpaper_unmap();
    UNUSED(desktop_fit());
    LOG("wallpaper cleared\n");
    return ERROR_SUCCESS;
  }
  if (req->mode > WM_WALLPAPER_ZOOM || -1 == shm || 0 == req->width ||
      0 == req->height || req->width > WM_WALLPAPER_MAX_SIDE ||
      req->height > WM_WALLPAPER_MAX_SIDE || 0 != req->stride % 4 ||
      req->stride / 4 < req->width ||
      req->stride / 4 > WM_WALLPAPER_MAX_SIDE) {
    return ERROR_INVALID_ARGUMENT;
  }
  size_t length = (size_t)req->stride * req->height;
  void *map;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_mmap(NULL, length, PROT_READ, MAP_SHARED, shm, 0, &map))) {
    return e;
  }
  wallpaper_unmap();
  wallpaper = *req;
  wallpaper_px = map;
  wallpaper_mapped = length;
  if (!desktop_fit()) {
    wallpaper_unmap();
    UNUSED(desktop_fit());
    return ERROR_NO_MEMORY;
  }
  LOG("wallpaper %ux%u, mode %u\n", req->width, req->height, req->mode);
  return ERROR_SUCCESS;
}

// Closed next tick, as window handles are: this runs inside dispatch.
static void wallpaper_conn_doom(int od) {
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    if (wallpaper_conns[i].od == od) {
      wallpaper_conns[i].doomed = true;
      return;
    }
  }
  close(od);
}

static void wallpaper_close_doomed(void) {
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    if (-1 != wallpaper_conns[i].od && wallpaper_conns[i].doomed) {
      close(wallpaper_conns[i].od);
      wallpaper_conns[i].od = -1;
      wallpaper_conns[i].doomed = false;
    }
  }
}

static void wallpaper_ready(int od) {
  union {
    struct wm_wallpaper req;
    u8 bytes[64];
  } msg;
  int ods[2] = {-1, -1};
  u64 len = 0, count = 0;
  err_t e = sa_ipc_recv(od, &msg, sizeof(msg), &len, ods, 2, &count, 0);
  if (ERROR_READ_WOULD_BLOCK == e) {
    if (!fs_server_watch_od(od, wallpaper_ready)) {
      wallpaper_conn_doom(od);
    }
    return;
  }
  if (ERROR_SUCCESS != e) {
    wallpaper_conn_doom(od);
    return;
  }
  int reply = count > WM_WALLPAPER_REPLY ? ods[WM_WALLPAPER_REPLY] : -1;
  int shm = count > WM_WALLPAPER_PIXELS ? ods[WM_WALLPAPER_PIXELS] : -1;
  e = sizeof(msg.req) == len ? wallpaper_apply(&msg.req, shm)
                             : ERROR_INVALID_ARGUMENT;
  if (ERROR_SUCCESS != e) {
    LOG("wallpaper refused: %s (%d)\n", error_name(e), e);
  }
  if (-1 != shm) {
    close(shm);
  }
  if (-1 != reply) {
    u32 status = (u32)e;
    UNUSED(sa_ipc_send(reply, &status, sizeof(status), NULL, 0, NULL, 0));
    close(reply);
  }
  if (!fs_server_watch_od(od, wallpaper_ready)) {
    wallpaper_conn_doom(od);
  }
}

// Not a connection: the offered channel carries struct wm_wallpaper
// messages, which libfsserver must not try to parse.
static err_t wallpaper_open(int flags, int *offered, int *out_client,
                            int *out_server) {
  if (!(flags & O_WRITE)) {
    return ERROR_PERMISSION_DENIED;
  }
  int conn = *offered;
  *offered = -1;
  if (-1 == conn) {
    return ERROR_INVALID_ARGUMENT;
  }
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    if (-1 != wallpaper_conns[i].od) {
      continue;
    }
    if (!fs_server_watch_od(conn, wallpaper_ready)) {
      break;
    }
    wallpaper_conns[i].od = conn;
    wallpaper_conns[i].doomed = false;
    *out_client = -1;
    *out_server = -1;
    return ERROR_SUCCESS;
  }
  close(conn);
  return ERROR_NO_MEMORY;
}

static void draw_desktop(u32 *target) {
  if (!desktop_px || desktop_w != fb_width || desktop_h != fb_height) {
    fill_rect(target, fb_width, fb_height, 0, 0, (int)fb_width,
              (int)fb_height, theme.desktop);
    return;
  }
  int x0 = draw_clip.x0 < 0 ? 0 : draw_clip.x0;
  int y0 = draw_clip.y0 < 0 ? 0 : draw_clip.y0;
  int x1 = draw_clip.x1 > (int)fb_width ? (int)fb_width : draw_clip.x1;
  int y1 = draw_clip.y1 > (int)fb_height ? (int)fb_height : draw_clip.y1;
  if (x1 <= x0) {
    return;
  }
  for (int y = y0; y < y1; y++) {
    memcpy(&target[(size_t)y * fb_width + (size_t)x0],
           &desktop_px[(size_t)y * fb_width + (size_t)x0],
           (size_t)(x1 - x0) * sizeof(u32));
  }
}

static int find_window_by_ctl_conn(int conn) {
  for (int i = 0; i < WMX_MAX_WINDOWS; i++) {
    if (windows[i].in_use && windows[i].ctl_conn == conn) {
      return i;
    }
  }
  return -1;
}

static size_t kb_fill(int slot, u8 *buf, size_t count);
static size_t mouse_fill(int slot, u8 *buf, size_t count);
static size_t ev_fill(int slot, u8 *buf, size_t count);

// A read's answer, the `n` bytes at `from`: r->buf when the client named a
// buffer, else bytes of ours kept until the read is answered.
static void read_set(struct fs_server_request *r, u8 *from, size_t n) {
  r->buf = from;
  r->length = n;
}

// Where a read's answer is put: the client's buffer, or `own`.
static u8 *read_target(struct fs_server_request *r, u8 *own) {
  return r->buf ? r->buf : own;
}

// Ends a parked read with no bytes.
static void park_answer(struct parked_read *p, err_t status) {
  if (!p->active) {
    return;
  }
  p->active = false;
  fs_server_complete(p->r, status);
}

static void deliver_parked(int slot, struct parked_read *p,
                           size_t (*fill)(int, u8 *, size_t)) {
  if (!p->active) {
    return;
  }
  static u8 own[FS_DATA_MAX];
  struct fs_server_request *r = p->r;
  u8 *to = read_target(r, own);
  size_t n = fill(slot, to, r->count < sizeof(own) ? r->count : sizeof(own));
  if (n > 0) {
    p->active = false;
    read_set(r, to, n);
    fs_server_complete(r, ERROR_SUCCESS);
  }
}

// Drop-oldest rings. A no-op for a stream the window never opened.
static void kb_push(int slot, struct key_event ev) {
  struct window *w = &windows[slot];
  if (!w->alive || -1 == w->kb_conn) {
    return;
  }
  if (w->kb_count == WMX_WIN_KEY_EVENT_MAX) {
    w->kb_head = (w->kb_head + 1) % WMX_WIN_KEY_EVENT_MAX;
    w->kb_count--;
  }
  w->kb_queue[(w->kb_head + w->kb_count) % WMX_WIN_KEY_EVENT_MAX] = ev;
  w->kb_count++;
  deliver_parked(slot, &w->park_kb, kb_fill);
}

static bool kb_pop(int slot, struct key_event *out) {
  struct window *w = &windows[slot];
  if (0 == w->kb_count) {
    return false;
  }
  *out = w->kb_queue[w->kb_head];
  w->kb_head = (w->kb_head + 1) % WMX_WIN_KEY_EVENT_MAX;
  w->kb_count--;
  return true;
}

static void mouse_push(int slot, struct mouse_event ev) {
  struct window *w = &windows[slot];
  if (!w->alive || -1 == w->mouse_conn) {
    return;
  }
  if (w->mouse_count == WMX_WIN_MOUSE_EVENT_MAX) {
    w->mouse_head = (w->mouse_head + 1) % WMX_WIN_MOUSE_EVENT_MAX;
    w->mouse_count--;
  }
  w->mouse_queue[(w->mouse_head + w->mouse_count) % WMX_WIN_MOUSE_EVENT_MAX] =
      ev;
  w->mouse_count++;
  deliver_parked(slot, &w->park_mouse, mouse_fill);
}

static bool mouse_pop(int slot, struct mouse_event *out) {
  struct window *w = &windows[slot];
  if (0 == w->mouse_count) {
    return false;
  }
  *out = w->mouse_queue[w->mouse_head];
  w->mouse_head = (w->mouse_head + 1) % WMX_WIN_MOUSE_EVENT_MAX;
  w->mouse_count--;
  return true;
}

static void wm_event_push(int slot, u32 type, u32 a, u32 b) {
  struct window *w = &windows[slot];
  if (!w->alive || -1 == w->ctl_conn) {
    return;
  }
  if (w->ev_count == WMX_WIN_WM_EVENT_MAX) {
    w->ev_head = (w->ev_head + 1) % WMX_WIN_WM_EVENT_MAX;
    w->ev_count--;
  }
  struct wm_event *slot_ev =
      &w->ev_queue[(w->ev_head + w->ev_count) % WMX_WIN_WM_EVENT_MAX];
  slot_ev->type = type;
  slot_ev->a = a;
  slot_ev->b = b;
  w->ev_count++;
  deliver_parked(slot, &w->park_ctl, ev_fill);
}

static bool wm_event_pop(int slot, struct wm_event *out) {
  struct window *w = &windows[slot];
  if (0 == w->ev_count) {
    return false;
  }
  *out = w->ev_queue[w->ev_head];
  w->ev_head = (w->ev_head + 1) % WMX_WIN_WM_EVENT_MAX;
  w->ev_count--;
  return true;
}

// As many queued events as fit in `count` bytes; 0 if there are none.
static size_t kb_fill(int slot, u8 *buf, size_t count) {
  size_t n = 0;
  struct key_event ev;
  while (count - n >= sizeof(ev) && kb_pop(slot, &ev)) {
    memcpy(buf + n, &ev, sizeof(ev));
    n += sizeof(ev);
  }
  return n;
}

static size_t mouse_fill(int slot, u8 *buf, size_t count) {
  size_t n = 0;
  struct mouse_event ev;
  while (count - n >= sizeof(ev) && mouse_pop(slot, &ev)) {
    memcpy(buf + n, &ev, sizeof(ev));
    n += sizeof(ev);
  }
  return n;
}

static size_t ev_fill(int slot, u8 *buf, size_t count) {
  size_t n = 0;
  struct wm_event ev;
  while (count - n >= sizeof(ev) && wm_event_pop(slot, &ev)) {
    memcpy(buf + n, &ev, sizeof(ev));
    n += sizeof(ev);
  }
  return n;
}

// Only a click reorders z_order; hovering never does.
static void z_append(int slot) {
  if (z_count < WMX_MAX_WINDOWS) {
    z_order[z_count++] = slot;
  }
}

static void z_remove(int slot) {
  for (size_t i = 0; i < z_count; i++) {
    if (z_order[i] == slot) {
      for (size_t j = i; j + 1 < z_count; j++) {
        z_order[j] = z_order[j + 1];
      }
      z_count--;
      return;
    }
  }
}

// `old` leaves the stack and `fresh` takes its exact place, so a
// window claimed over another does not jump to the front.
static void z_replace(int old, int fresh) {
  for (size_t i = 0; i < z_count; i++) {
    if (z_order[i] == old) {
      z_order[i] = fresh;
      return;
    }
  }
  z_append(fresh);
}

// Puts a window back where it was, for the window underneath a claim
// once the claim is gone.
static void z_insert_at(size_t index, int slot) {
  if (z_count >= WMX_MAX_WINDOWS) {
    return;
  }
  if (index > z_count) {
    index = z_count;
  }
  for (size_t i = z_count; i > index; i--) {
    z_order[i] = z_order[i - 1];
  }
  z_order[index] = slot;
  z_count++;
}

static size_t z_index_of(int slot) {
  for (size_t i = 0; i < z_count; i++) {
    if (z_order[i] == slot) {
      return i;
    }
  }
  return z_count;
}

static void z_raise(int slot) {
  for (size_t i = 0; i < z_count; i++) {
    if (z_order[i] == slot) {
      for (size_t j = i; j + 1 < z_count; j++) {
        z_order[j] = z_order[j + 1];
      }
      z_order[z_count - 1] = slot;
      return;
    }
  }
}

// The hit test and the draw both use this.
static void close_button_rect(const struct window *w, int *out_x, int *out_y,
                              int *out_size) {
  *out_size = WMX_CLOSE_BUTTON_SIZE;
  *out_x = w->x + WMX_BORDER + (int)w->width - WMX_CLOSE_BUTTON_SIZE -
           WMX_CLOSE_BUTTON_INSET;
  *out_y = titlebar_y(w) + WMX_CLOSE_BUTTON_INSET;
}

static bool in_close_button(const struct window *w, int px, int py) {
  int bx, by, size;
  close_button_rect(w, &bx, &by, &size);
  return px >= bx && px < bx + size && py >= by && py < by + size;
}

static int menu_width(void) {
  int widest = 0;
  for (int i = 0; i < menu_count; i++) {
    int len = (int)strlen(menu_items[i].label);
    if (len > widest) {
      widest = len;
    }
  }
  return widest * WMX_TITLE_CELL_W + 2 * WMX_MENU_PAD_X + 2 * WMX_BORDER;
}

static int menu_height(void) {
  return menu_count * WMX_MENU_ITEM_H + 2 * WMX_BORDER;
}

// The border is no item: a release that never moved lands there, and
// landing on nothing is what makes it a dismissal.
static int menu_hit(int px, int py) {
  if (px < menu_x + WMX_BORDER || px >= menu_x + menu_width() - WMX_BORDER) {
    return -1;
  }
  int row = py - (menu_y + WMX_BORDER);
  if (row < 0 || row / WMX_MENU_ITEM_H >= menu_count) {
    return -1;
  }
  return row / WMX_MENU_ITEM_H;
}

// Topmost first, over each window's whole frame.
static int hit_test(int px, int py) {
  for (size_t i = z_count; i > 0; i--) {
    int slot = z_order[i - 1];
    struct window *w = &windows[slot];
    if (!w->in_use || !w->alive) {
      continue;
    }
    if (px >= w->x && px < w->x + frame_width(w) && py >= w->y &&
        py < w->y + frame_height(w)) {
      return slot;
    }
  }
  return -1;
}

static int window_free_slot(void) {
  for (int i = 0; i < WMX_MAX_WINDOWS; i++) {
    if (!windows[i].in_use) {
      return i;
    }
  }
  return -1;
}

static bool window_alloc(int conn, u32 width, u32 height, const char *title,
                         int proc, int *out_slot) {
  int slot = window_free_slot();
  if (-1 == slot) {
    LOG("no free window slots\n");
    return false;
  }
  if (!remember_handle(conn, slot)) {
    LOG("no free window handles\n");
    return false;
  }

  struct window *w = &windows[slot];
  memset(w, 0, sizeof(*w));
  w->in_use = true;
  w->alive = true;
  w->id = next_window_id++;
  w->shm = -1;
  w->pixels = NULL;
  w->kb_conn = -1;
  w->mouse_conn = -1;
  w->ctl_conn = -1;
  w->proc = proc;
  w->stacked_on = -1;
  w->stack_child = -1;
  w->width = width;
  w->height = height;
  strlcpy(w->title, title, sizeof(w->title));
  *out_slot = slot;
  return true;
}

// Where wmx puts a window it was not given a position for.
static void window_place_cascade(int slot) {
  struct window *w = &windows[slot];
  int n = wmx_next_cascade++;
  int max_x = (int)fb_width - frame_width(w);
  int max_y = (int)fb_height - frame_height(w);
  w->x = clampi(60 + (n % 8) * 40, 0, max_x < 0 ? 0 : max_x);
  w->y = clampi(60 + (n % 8) * 40, 0, max_y < 0 ? 0 : max_y);
}

// The claimant gets its own window over the parent, which keeps its intact
// buffer for when the claim is gone.
static bool window_stack_over(int parent, int conn) {
  struct window *p = &windows[parent];
  int slot;
  if (!window_alloc(conn, p->width, p->height, "window", -1, &slot)) {
    return false;
  }
  struct window *w = &windows[slot];
  w->x = p->x;
  w->y = p->y;
  w->stacked_on = parent;
  p->stack_child = slot;

  z_replace(parent, slot);
  if (focused_slot == parent) {
    focused_slot = slot;
  }
  wm_event_push(parent, WM_EVENT_VISIBLE, 0, 0);
  LOG("window %d (%s) claimed over window %d (%s)\n", slot, w->title, parent,
      p->title);
  return true;
}

static err_t window_mint(int *out_client, int *out_server) {
  int reader, writer;
  if (-1 == channel(&reader, &writer)) {
    return ERROR_NO_MEMORY;
  }
  int made;
  if (!window_alloc(reader, WMX_NEW_CONTENT_W, WMX_NEW_CONTENT_H, "window", -1,
                    &made)) {
    close(reader);
    close(writer);
    return ERROR_NO_MEMORY;
  }
  window_place_cascade(made);
  z_append(made);
  LOG("window %d created on request\n", made);
  *out_client = writer;
  *out_server = reader;
  return ERROR_SUCCESS;
}

// connection identifies the window. Each of its resources opens once.
static err_t wmx_open_path(int connection, const char *path, int flags,
                           int *offered, int *out_client, int *out_server) {
  // Before the window lookup, which would reject it.
  if (is_wm_conn(connection)) {
    if (0 == strcmp(path, "wallpaper")) {
      return wallpaper_open(flags, offered, out_client, out_server);
    }
    if (0 != strcmp(path, "theme")) {
      return ERROR_NO_FILE;
    }
    int reader, writer;
    if (-1 == channel(&reader, &writer)) {
      return ERROR_NO_MEMORY;
    }
    if (!remember_theme_conn(reader)) {
      close(reader);
      close(writer);
      return ERROR_NO_MEMORY;
    }
    *out_client = writer;
    *out_server = reader;
    return ERROR_SUCCESS;
  }

  // The namespace of windows: "<id>/frame" and "<id>/info", parsed flat.
  if (is_root_conn(connection)) {
    // The namespace itself, so opendir() works on it.
    if ('\0' == path[0]) {
      int reader, writer;
      if (-1 == channel(&reader, &writer)) {
        return ERROR_NO_MEMORY;
      }
      bool ok = false;
      for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
        if (-1 == root_conns[i]) {
          root_conns[i] = reader;
          ok = true;
          break;
        }
      }
      if (!ok) {
        close(reader);
        close(writer);
        return ERROR_NO_MEMORY;
      }
      *out_client = writer;
      *out_server = reader;
      return ERROR_SUCCESS;
    }

    // For a launcher with no window of its own. Grants nothing new: every
    // app wmx spawns holds this mount.
    if (0 == strcmp(path, "new")) {
      return window_mint(out_client, out_server);
    }

    char *rest = NULL;
    u32 id = (u32)strtoul(path, &rest, 10);
    if (rest == path || '/' != *rest) {
      return ERROR_NO_FILE;
    }
    rest++;

    // Id 0 is the desktop, under the same two names as a window.
    int target = (0 == id) ? -1 : find_window_by_id(id);
    if (0 != id && -1 == target) {
      return ERROR_NO_FILE;
    }

    if (0 == strcmp(rest, "frame")) {
      if (-1 == target) {
        // Never the framebuffer, which is writable and being scanned out.
        *out_client = back_fb;
        *out_server = -1;
        return ERROR_SUCCESS;
      }
      if (-1 == windows[target].shm) {
        return ERROR_NO_FILE; // its client has never opened "frame"
      }
      *out_client = windows[target].shm;
      *out_server = -1;
      return ERROR_SUCCESS;
    }

    if (0 == strcmp(rest, "info")) {
      int reader, writer;
      if (-1 == channel(&reader, &writer)) {
        return ERROR_NO_MEMORY;
      }
      if (!remember_info_conn(reader, id)) {
        close(reader);
        close(writer);
        return ERROR_NO_MEMORY;
      }
      *out_client = writer;
      *out_server = reader;
      return ERROR_SUCCESS;
    }

    return ERROR_NO_FILE;
  }

  int slot = find_window_by_conn(connection);
  if (-1 == slot) {
    return ERROR_INVALID_ARGUMENT;
  }

  if (0 == strcmp(path, "new")) {
    return window_mint(out_client, out_server);
  }

  // Every client opens this first. An unheld window answers with another
  // handle on itself; a held one mints a window stacked over it.
  if (0 == strcmp(path, "claim")) {
    int reader, writer;
    if (-1 == channel(&reader, &writer)) {
      return ERROR_NO_MEMORY;
    }
    bool ok = (-1 == windows[slot].ctl_conn) ? remember_handle(reader, slot)
                                             : window_stack_over(slot, reader);
    if (!ok) {
      close(reader);
      close(writer);
      return ERROR_NO_MEMORY;
    }

    *out_client = writer;
    *out_server = reader;
    return ERROR_SUCCESS;
  }

  if (0 == strcmp(path, "frame")) {
    // Repeatable: an OPEN reply is the only thing that carries an od, so a
    // resize hands the replacement over this way.
    if (-1 != windows[slot].shm) {
      *out_client = windows[slot].shm;
      *out_server = -1;
      return ERROR_SUCCESS;
    }

    size_t size =
        (size_t)gfx_frame_bytes(windows[slot].width, windows[slot].height);
    int shm;
    TRY(sa_shm_create(size, &shm));

    void *ptr;
    err_t err =
        sa_mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0, &ptr);
    if (ERROR_SUCCESS != err) {
      close(shm);
      return err;
    }
    // The client checks every header field: a mismatch would have the two
    // sides compute different offsets into one region.
    memset(ptr, 0, size);
    struct gfx_frame_header *header = ptr;
    header->magic = GFX_FRAME_MAGIC;
    header->version = GFX_FRAME_VERSION;
    header->width = windows[slot].width;
    header->height = windows[slot].height;
    header->pitch = windows[slot].width * (u32)sizeof(u32);

    windows[slot].shm = shm;
    windows[slot].pixels = ptr;

    // Ours stays open: the composite loop reads it while the window lives.
    *out_client = shm;
    *out_server = -1;
    return ERROR_SUCCESS;
  }

  if (0 == strcmp(path, "keyboard")) {
    if (-1 != windows[slot].kb_conn) {
      return ERROR_FILE_ALREADY_EXISTS;
    }
    int reader, writer;
    if (-1 == channel(&reader, &writer)) {
      return ERROR_INVALID_ARGUMENT;
    }
    windows[slot].kb_conn = reader;
    windows[slot].had_client = true;
    *out_client = writer;
    *out_server = reader; // fs_server_run starts polling this for us
    return ERROR_SUCCESS;
  }

  if (0 == strcmp(path, "mouse")) {
    if (-1 != windows[slot].mouse_conn) {
      return ERROR_FILE_ALREADY_EXISTS;
    }
    int reader, writer;
    if (-1 == channel(&reader, &writer)) {
      return ERROR_INVALID_ARGUMENT;
    }
    windows[slot].mouse_conn = reader;
    windows[slot].had_client = true;
    *out_client = writer;
    *out_server = reader;
    return ERROR_SUCCESS;
  }

  // Reads pop struct wm_event; writes carry struct wm_request.
  if (0 == strcmp(path, "ctl")) {
    if (-1 != windows[slot].ctl_conn) {
      return ERROR_FILE_ALREADY_EXISTS;
    }
    int reader, writer;
    if (-1 == channel(&reader, &writer)) {
      return ERROR_INVALID_ARGUMENT;
    }
    windows[slot].ctl_conn = reader;
    windows[slot].had_client = true;
    *out_client = writer;
    *out_server = reader;
    return ERROR_SUCCESS;
  }

  return ERROR_NO_FILE;
}

static err_t wmx_open(struct fs_server_request *r) {
  int client = -1;
  err_t e = wmx_open_path(r->connection, r->path, r->flags, &r->offered,
                          &client, &r->server);
  if (ERROR_SUCCESS != e) {
    return e;
  }
  if (-1 == client) {
    return ERROR_SUCCESS;
  }
  // A new channel's client end is handed over.
  if (-1 != r->server) {
    r->handoff = client;
    return ERROR_SUCCESS;
  }
  // A shared buffer stays ours; the client gets a dup.
  return sa_dup(client, 0, &r->handoff);
}

// Answers with every queued event that fits, or parks the read until there
// is one: a client waits for input on the reply, without asking again.
static err_t fill_or_park(struct fs_server_request *r, int slot,
                          struct parked_read *p,
                          size_t (*fill)(int, u8 *, size_t), u8 *to) {
  size_t n = fill(slot, to, r->count);
  if (n > 0) {
    read_set(r, to, n);
    return ERROR_SUCCESS;
  }
  // One read in flight per stream: a second releases the first.
  park_answer(p, ERROR_SUCCESS);
  p->active = true;
  p->r = r;
  return ERROR_COMPLETES_LATER;
}

// A plain READ is at most FS_DATA_MAX, so `own` holds any answer.
static err_t wmx_read(struct fs_server_request *r) {
  static u8 own[FS_DATA_MAX];
  int connection = r->connection;
  size_t count = r->count;
  u8 *buf = read_target(r, own);

  if (is_theme_conn(connection)) {
    if (count < sizeof(theme)) {
      read_set(r, buf, 0);
      return ERROR_SUCCESS;
    }
    memcpy(buf, &theme, sizeof(theme));
    read_set(r, buf, sizeof(theme));
    return ERROR_SUCCESS;
  }

  // Repeatable: a window list polls this rather than re-opening.
  if (is_info_conn(connection)) {
    if (count < sizeof(struct wm_window_info)) {
      read_set(r, buf, 0);
      return ERROR_SUCCESS;
    }
    int target = find_window_by_info_conn(connection);
    struct wm_window_info info;
    memset(&info, 0, sizeof(info));
    if (-1 == target && !info_conn_is_desktop(connection)) {
      // Its window is gone, which an all-zero reply says.
      memcpy(buf, &info, sizeof(info));
      read_set(r, buf, sizeof(info));
      return ERROR_SUCCESS;
    }
    if (-1 == target) {
      info.width = fb_width;
      info.height = fb_height;
      info.visible = 1;
      strlcpy(info.title, "screen", sizeof(info.title));
    } else {
      struct window *w = &windows[target];
      info.id = w->id;
      info.x = w->x;
      info.y = w->y;
      info.width = w->width;
      info.height = w->height;
      info.visible = (z_index_of(target) < z_count) ? 1 : 0;
      strlcpy(info.title, w->title, sizeof(info.title));
    }
    memcpy(buf, &info, sizeof(info));
    read_set(r, buf, sizeof(info));
    return ERROR_SUCCESS;
  }

  int slot = find_window_by_kb_conn(connection);
  if (-1 != slot) {
    return fill_or_park(r, slot, &windows[slot].park_kb, kb_fill, buf);
  }
  slot = find_window_by_mouse_conn(connection);
  if (-1 != slot) {
    return fill_or_park(r, slot, &windows[slot].park_mouse, mouse_fill, buf);
  }
  slot = find_window_by_ctl_conn(connection);
  if (-1 != slot) {
    return fill_or_park(r, slot, &windows[slot].park_ctl, ev_fill, buf);
  }

  return ERROR_INVALID_ARGUMENT;
}

static err_t window_apply_size(int slot, u32 width, u32 height);

static bool wmx_spawn_app(const char *path, const char *name, u32 content_width,
                          u32 content_height, const char *const *extra,
                          size_t num_extra, int *out_slot);

static err_t wmx_write(struct fs_server_request *r) {
  if (is_theme_conn(r->connection)) {
    if (r->count < sizeof(theme)) {
      return ERROR_INVALID_ARGUMENT;
    }
    // No validation beyond the size: every 32-bit value is a colour.
    memcpy(&theme, r->buf, sizeof(theme));
    r->length = r->count;
    LOG("theme updated\n");
    return ERROR_SUCCESS;
  }

  int slot = find_window_by_ctl_conn(r->connection);
  if (-1 == slot) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (r->count < sizeof(struct wm_request)) {
    return ERROR_INVALID_ARGUMENT;
  }

  struct wm_request req;
  memcpy(&req, r->buf, sizeof(req));

  switch (req.type) {
  case WM_REQ_SET_TITLE:
    // Client-supplied, and drawn by walking to its NUL.
    req.data[sizeof(req.data) - 1] = '\0';
    strlcpy(windows[slot].title, req.data, sizeof(windows[slot].title));
    r->length = r->count;
    return ERROR_SUCCESS;

  case WM_REQ_RESIZE: {
    // The client owns its size, within the screen. The replacement buffer must
    // be in place before the reply, which is the client's cue to fetch it.
    TRY(window_apply_size(slot, req.a, req.b));
    r->length = r->count;
    return ERROR_SUCCESS;
  }

  case WM_REQ_ADD_MENU_ITEM: {
    struct window *w = &windows[slot];
    if (w->menu_count >= WMX_WIN_MENU_MAX) {
      return ERROR_NO_MEMORY;
    }
    // Client-supplied, and drawn by walking to its NUL.
    req.data[sizeof(req.data) - 1] = '\0';
    w->menu[w->menu_count].id = req.a;
    strlcpy(w->menu[w->menu_count].label, req.data,
            sizeof(w->menu[w->menu_count].label));
    w->menu_count++;
    r->length = r->count;
    return ERROR_SUCCESS;
  }

  default:
    return ERROR_OPERATION_NOT_SUPPORTED;
  }
}

// A client usually closes its window just before it exits, and the reap
// must not block, so it is retried here once per tick.
static int pending_reap[WMX_MAX_WINDOWS];
static size_t pending_reap_count = 0;

static void reap_pending(void) {
  for (size_t i = 0; i < pending_reap_count;) {
    if (ERROR_WAITOD_WOULD_BLOCK ==
        waitod_nohang(pending_reap[i], NULL, NULL)) {
      i++; // still running; look again next tick
      continue;
    }
    close(pending_reap[i]);
    // Swap-remove: order here means nothing.
    pending_reap[i] = pending_reap[--pending_reap_count];
  }
}

// Unwatched at once but closed a tick later: a close inside
// fs_server_dispatch() lets channel() reuse the number while stale events
// for it are still in the batch.
static int pending_close[WMX_MAX_HANDLES];
static size_t pending_close_count = 0;

static void close_pending(void) {
  for (size_t i = 0; i < pending_close_count; i++) {
    close(pending_close[i]);
  }
  pending_close_count = 0;
}

// An inherited name must neither keep a dead window alive nor reach the
// slot's next window.
static void window_revoke_handles(int slot) {
  for (int i = 0; i < WMX_MAX_HANDLES; i++) {
    if (-1 == win_handles[i].od || win_handles[i].slot != slot) {
      continue;
    }
    fs_server_unwatch_od(win_handles[i].od);
    if (pending_close_count < WMX_MAX_HANDLES) {
      pending_close[pending_close_count++] = win_handles[i].od;
    } else {
      // Closing now risks the od reuse above; overrunning is worse.
      close(win_handles[i].od);
    }
    win_handles[i].od = -1;
    win_handles[i].slot = -1;
  }
}

// Only once every channel has reported EOF: until then wmx_close() still
// resolves those ods to this slot.
static void window_release_if_done(int slot) {
  struct window *w = &windows[slot];
  if (!w->in_use || w->alive) {
    return;
  }
  if (-1 != w->kb_conn || -1 != w->mouse_conn || -1 != w->ctl_conn) {
    return;
  }

  // _nohang: a client may close its window and keep running, and blocking
  // inside fs_server_dispatch() would freeze every other window.
  if (-1 != w->proc) {
    err_t err = waitod_nohang(w->proc, NULL, NULL);
    if (ERROR_WAITOD_WOULD_BLOCK != err) {
      close(w->proc);
    } else if (pending_reap_count < WMX_MAX_WINDOWS) {
      pending_reap[pending_reap_count++] = w->proc;
    } else {
      // One entry per slot makes this unreachable; still beats overrunning.
      LOG("window %d: reap queue full, abandoning the client task\n", slot);
      close(w->proc);
    }
    w->proc = -1;
  }

  w->in_use = false;
  LOG("window slot %d released\n", slot);
}

static void window_die(int slot) {
  struct window *w = &windows[slot];
  if (!w->alive) {
    return;
  }
  w->alive = false;
  // Before the removal, so the window underneath returns to this place.
  size_t z_was = z_index_of(slot);
  z_remove(slot);

  if (-1 != w->stacked_on) {
    struct window *under = &windows[w->stacked_on];
    if (under->in_use && under->alive) {
      // Position carries over, size does not: size belongs to each client.
      under->x = w->x;
      under->y = w->y;
      under->stack_child = -1;
      z_insert_at(z_was, w->stacked_on);
      wm_event_push(w->stacked_on, WM_EVENT_VISIBLE, 1, 0);
      if (focused_slot == slot) {
        focused_slot = w->stacked_on;
      }
    }
    w->stacked_on = -1;
  }
  // The window above keeps its own window, with nothing left to return to.
  if (-1 != w->stack_child) {
    if (windows[w->stack_child].in_use) {
      windows[w->stack_child].stacked_on = -1;
    }
    w->stack_child = -1;
  }

  if (w->pixels) {
    UNUSED(sa_munmap(w->pixels, (size_t)gfx_frame_bytes(w->width, w->height)));
    w->pixels = NULL;
  }
  if (-1 != w->shm) {
    close(w->shm);
    w->shm = -1;
  }

  // Neither is re-derived before the next mouse event.
  if (focused_slot == slot) {
    focused_slot = -1;
  }
  if (dragging && drag_slot == slot) {
    dragging = false;
    drag_slot = -1;
  }
  // The slot can be reused before the button comes up, and the commit's
  // liveness guard would then resize the new window.
  if (resizing && resize_slot == slot) {
    resizing = false;
    resize_slot = -1;
  }
  // Or a reused slot receives somebody else's gesture.
  if (mouse_grab_slot == slot) {
    mouse_grab_slot = -1;
  }

  park_answer(&w->park_kb, ERROR_IPC_CHANNEL_CLOSED);
  park_answer(&w->park_mouse, ERROR_IPC_CHANNEL_CLOSED);
  park_answer(&w->park_ctl, ERROR_IPC_CHANNEL_CLOSED);

  LOG("window %d (%s) closed\n", slot, w->title);

  window_revoke_handles(slot);
  window_release_if_done(slot);
}

// A window is its client channels: once the last closes, it is over.
static void window_check_lifetime(int slot) {
  struct window *w = &windows[slot];
  if (!w->in_use || !w->alive) {
    return;
  }
  if (-1 != w->ctl_conn || -1 != w->kb_conn || -1 != w->mouse_conn) {
    return;
  }
  // Nothing opened yet: a "new" window whose client may still be mid-exec.
  if (!w->had_client && -1 != slot_handle(slot)) {
    return;
  }
  window_die(slot);
}

// libfsserver has dropped its row for conn but leaves the close to us. No
// fs_server_unwatch_od() first: close() already tears down the listener.
static void wmx_close(int conn) {
  if (is_wm_conn(conn) || is_theme_conn(conn) || is_root_conn(conn) ||
      is_info_conn(conn)) {
    forget_wm_conn(conn);
    close(conn);
    return;
  }

  int slot = find_window_by_conn(conn);
  if (-1 != slot) {
    // One name gone; the window ends only if nothing was ever opened on it.
    forget_handle(conn);
    close(conn);
    window_check_lifetime(slot);
    window_release_if_done(slot);
    return;
  }

  // The client is gone, so a parked read is answered into nowhere.
  struct parked_read *gone = NULL;
  if (-1 != (slot = find_window_by_kb_conn(conn))) {
    windows[slot].kb_conn = -1;
    gone = &windows[slot].park_kb;
  } else if (-1 != (slot = find_window_by_mouse_conn(conn))) {
    windows[slot].mouse_conn = -1;
    gone = &windows[slot].park_mouse;
  } else if (-1 != (slot = find_window_by_ctl_conn(conn))) {
    windows[slot].ctl_conn = -1;
    gone = &windows[slot].park_ctl;
  }
  if (gone) {
    park_answer(gone, ERROR_IPC_CHANNEL_CLOSED);
  }

  close(conn);

  if (-1 != slot) {
    window_check_lifetime(slot);
    window_release_if_done(slot);
  }
}

// The desktop as "0", then window ids, never slots: slots are reused.
// Cookie 0 is the desktop; cookie n + 1 resumes at windows[n].
static err_t wmx_getdent(struct fs_server_request *r) {
  struct fs_dirents out = {r->buf, r->count, 0};
  u64 cookie = r->offset;
  if (!is_root_conn(r->connection)) {
    return ERROR_NOT_A_DIRECTORY;
  }

  char name[16];
  if (0 == cookie) {
    if (!fs_dirents_put(&out, 1, 0, "0", 1)) {
      r->length = out.used;
      return ERROR_SUCCESS;
    }
    cookie = 1;
  }
  for (u64 i = cookie - 1; i < WMX_MAX_WINDOWS; i++) {
    if (!windows[i].in_use || !windows[i].alive) {
      continue;
    }
    int n = snprintf(name, sizeof(name), "%u", windows[i].id);
    if (!fs_dirents_put(&out, i + 2, windows[i].id, name, (size_t)n)) {
      break;
    }
  }
  r->length = out.used;
  return 0 == out.used ? ERROR_END_OF_DIRECTORY : ERROR_SUCCESS;
}

static const struct fs_server_ops wmx_ops = {
    .open = wmx_open,
    .read = wmx_read,
    .write = wmx_write,
    .getdent = wmx_getdent,
    .close = wmx_close,
};

// The top edge never moves.
static void resize_track(void) {
  int dx = cursor_x - resize_anchor_x;
  int dy = cursor_y - resize_anchor_y;

  int new_w = (int)resize_orig_w;
  int new_h = (int)resize_orig_h + dy;
  int new_x = resize_orig_x;

  if (WMX_RESIZE_LEFT == resize_segment_held) {
    new_w = (int)resize_orig_w - dx;
    new_x = resize_orig_x + dx;
  } else if (WMX_RESIZE_RIGHT == resize_segment_held) {
    new_w = (int)resize_orig_w + dx;
  }

  if (new_w < WMX_MIN_CONTENT_W) {
    // Pin x too, or the left edge keeps travelling past the minimum.
    if (WMX_RESIZE_LEFT == resize_segment_held) {
      new_x = resize_orig_x + ((int)resize_orig_w - WMX_MIN_CONTENT_W);
    }
    new_w = WMX_MIN_CONTENT_W;
  }
  if (new_h < WMX_MIN_CONTENT_H) {
    new_h = WMX_MIN_CONTENT_H;
  }
  // No screen-edge clamp: a negative x is allowed, as for a drag.

  resize_new_x = new_x;
  resize_new_y = resize_orig_y;
  resize_new_w = (u32)new_w;
  resize_new_h = (u32)new_h;
}

// Shrinks both sides by the same factor, so a video keeps its shape.
static void fit_keeping_aspect(u32 *width, u32 *height, u32 max_w, u32 max_h) {
  if (*width <= max_w && *height <= max_h) {
    return;
  }
  if ((u64)*width * max_h > (u64)*height * max_w) {
    *height = (u32)((u64)*height * max_w / *width);
    *width = max_w;
  } else {
    *width = (u32)((u64)*width * max_h / *height);
    *height = max_h;
  }
}

static bool frame_on_screen(const struct window *w) {
  return w->x >= 0 && w->y >= 0 && w->x + frame_width(w) <= (int)fb_width &&
         w->y + frame_height(w) <= (int)fb_height;
}

// The client's declared size, never the drag's, limited so the title bar
// and resize bar stay reachable. The new buffer waits for the client's next
// "frame" open.
static err_t window_apply_size(int slot, u32 width, u32 height) {
  struct window *w = &windows[slot];
  bool was_on_screen = frame_on_screen(w);

  u32 max_w = fb_width - WMX_FRAME_EXTRA_W;
  u32 max_h = fb_height - WMX_FRAME_EXTRA_H;
  if (w->resize_from_user) {
    // A drag that starts on screen stops at its edges.
    if (was_on_screen) {
      int right = w->x + frame_width(w);
      max_w = (u32)((w->resize_anchor_right ? right : (int)fb_width - w->x) -
                    WMX_FRAME_EXTRA_W);
      max_h = (u32)((int)fb_height - w->y - WMX_FRAME_EXTRA_H);
    }
  } else {
    fit_keeping_aspect(&width, &height,
                       fb_width * WMX_CLIENT_SIZE_PERCENT / 100 -
                           WMX_FRAME_EXTRA_W,
                       fb_height * WMX_CLIENT_SIZE_PERCENT / 100 -
                           WMX_FRAME_EXTRA_H);
  }
  w->resize_from_user = false;
  if (width > max_w) {
    width = max_w;
  }
  if (height > max_h) {
    height = max_h;
  }
  if (width < WMX_MIN_CONTENT_W) {
    width = WMX_MIN_CONTENT_W;
  }
  if (height < WMX_MIN_CONTENT_H) {
    height = WMX_MIN_CONTENT_H;
  }

  if (width == w->width && height == w->height) {
    return ERROR_SUCCESS;
  }

  // No buffer to swap yet: the eventual "frame" open mints the right size.
  if (-1 != w->shm) {
    size_t size = (size_t)gfx_frame_bytes(width, height);
    int shm;
    TRY(sa_shm_create(size, &shm));

    void *ptr;
    err_t err =
        sa_mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0, &ptr);
    if (ERROR_SUCCESS != err) {
      close(shm);
      return err;
    }
    memset(ptr, 0, size);
    struct gfx_frame_header *header = ptr;
    header->magic = GFX_FRAME_MAGIC;
    header->version = GFX_FRAME_VERSION;
    header->width = width;
    header->height = height;
    header->pitch = width * (u32)sizeof(u32);

    // Only once the replacement is good. The client's reference keeps the
    // old one alive until it drops its mapping.
    UNUSED(sa_munmap(w->pixels, (size_t)gfx_frame_bytes(w->width, w->height)));
    close(w->shm);

    w->shm = shm;
    w->pixels = ptr;
  }

  if (w->resize_anchor_right) {
    w->x += (int)w->width - (int)width;
    w->resize_anchor_right = false;
  }
  w->width = width;
  w->height = height;
  if (was_on_screen) {
    w->x = clampi(w->x, 0, (int)fb_width - frame_width(w));
    w->y = clampi(w->y, 0, (int)fb_height - frame_height(w));
  }

  LOG("window %d is now %ux%u\n", slot, width, height);
  return ERROR_SUCCESS;
}

// Only asks: the frame changes when the client answers with WM_REQ_RESIZE,
// at whatever size it likes, or not at all.
static void resize_request(int slot) {
  struct window *w = &windows[slot];

  if (resize_new_w == w->width && resize_new_h == w->height) {
    return;
  }
  w->resize_anchor_right = (WMX_RESIZE_LEFT == resize_segment_held);
  w->resize_from_user = true;
  wm_event_push(slot, WM_EVENT_RESIZE, resize_new_w, resize_new_h);
}

static void menu_add(const char *label, int kind, int index, int slot,
                     u32 id) {
  if (menu_count >= WMX_MENU_MAX) {
    return;
  }
  struct menu_item *item = &menu_items[menu_count++];
  strlcpy(item->label, label, sizeof(item->label));
  item->kind = kind;
  item->index = index;
  item->slot = slot;
  // The slot can be reused while the menu is held open.
  item->win_id = (-1 == slot) ? 0 : windows[slot].id;
  item->id = id;
}

// The window this item was built for, or -1 if it has gone away.
static int menu_item_window(const struct menu_item *item) {
  if (-1 == item->slot || !windows[item->slot].in_use ||
      !windows[item->slot].alive || windows[item->slot].id != item->win_id) {
    return -1;
  }
  return item->slot;
}

static void menu_show(int px, int py) {
  // The cursor is clamped to the screen, so an item off the edge is
  // unreachable.
  menu_x = clampi(px, 0, (int)fb_width - menu_width());
  menu_y = clampi(py, 0, (int)fb_height - menu_height());
  menu_hover = menu_hit(px, py);
  menu_open = true;
}

static void menu_show_desktop(int px, int py) {
  menu_count = 0;
  for (int i = 0; i < WMX_PROGRAM_COUNT; i++) {
    menu_add(programs[i].label, MENU_SPAWN, i, -1, 0);
  }
  menu_show(px, py);
}

// Close last: the menu opens under the cursor, and the nearest entry should
// not be the destructive one.
static void menu_show_window(int slot, int px, int py) {
  menu_count = 0;
  for (size_t i = 0; i < windows[slot].menu_count; i++) {
    menu_add(windows[slot].menu[i].label, MENU_CLIENT, -1, slot,
             windows[slot].menu[i].id);
  }
  menu_add("Close", MENU_CLOSE, -1, slot, 0);
  menu_show(px, py);
}

static void menu_spawn(int index) {
  const struct program_entry *entry = &programs[index];
  int slot;
  if (!wmx_spawn_app(entry->path, entry->name, entry->width, entry->height,
                     NULL, 0, &slot)) {
    return;
  }

  // Where the menu was, not the next cascade position.
  struct window *w = &windows[slot];
  int max_x = (int)fb_width - frame_width(w);
  int max_y = (int)fb_height - frame_height(w);
  w->x = clampi(menu_x, 0, max_x < 0 ? 0 : max_x);
  w->y = clampi(menu_y, 0, max_y < 0 ? 0 : max_y);

  // Spawned after fs_server_run() started, so it joins explicitly.
  if (!fs_server_add_client(slot_handle(slot))) {
    LOG("%s: could not be served\n", entry->name);
  }
}

static void menu_pick(int index) {
  const struct menu_item *item = &menu_items[index];
  switch (item->kind) {
  case MENU_SPAWN:
    menu_spawn(item->index);
    return;
  case MENU_CLOSE: {
    // The same cooperative request the [X] makes.
    int slot = menu_item_window(item);
    if (-1 != slot) {
      wm_event_push(slot, WM_EVENT_CLOSE, 0, 0);
    }
    return;
  }
  case MENU_CLIENT: {
    int slot = menu_item_window(item);
    if (-1 != slot) {
      wm_event_push(slot, WM_EVENT_MENU, item->id, 0);
    }
    return;
  }
  default:
    return;
  }
}

// A live drag owns the whole mouse stream, so no client sees coordinates
// relative to a window sliding out from under it.
static void wmx_handle_mouse_event(struct mouse_event ev) {
  cursor_x = clampi(ev.x, 0, (int)fb_width - 1);
  cursor_y = clampi(ev.y, 0, (int)fb_height - 1);

  bool left_down = (ev.buttons & 1) != 0;
  // Any button can start a client's gesture; only the left drives wmx's.
  bool press_edge = (ev.buttons & (u8)~prev_buttons) != 0;
  bool left_edge = left_down && !(prev_buttons & 1);

  int hover = hit_test(cursor_x, cursor_y);

  // The menu owns the pointer while its button is held. Tested for the
  // button being up, not a release edge, so a missed release cannot strand it.
  if (menu_open) {
    menu_hover = menu_hit(cursor_x, cursor_y);
    if (!(ev.buttons & WMX_MENU_BUTTON)) {
      int picked = menu_hover;
      menu_open = false;
      menu_hover = -1;
      if (-1 != picked) {
        menu_pick(picked);
      }
    }
    prev_buttons = ev.buttons;
    return;
  }

  // Over a window's content, a right-press belongs to the client.
  if ((ev.buttons & WMX_MENU_BUTTON) && !(prev_buttons & WMX_MENU_BUTTON) &&
      !dragging && !resizing && -1 == mouse_grab_slot) {
    if (-1 == hover) {
      menu_show_desktop(cursor_x, cursor_y);
      prev_buttons = ev.buttons;
      return;
    }
    if (cursor_y < content_y(&windows[hover])) {
      // The title bar, close button included.
      z_raise(hover);
      menu_show_window(hover, cursor_x, cursor_y);
      prev_buttons = ev.buttons;
      return;
    }
  }

  // Whoever took the press keeps pointer and keyboard until they let go.
  bool pointer_held = (-1 != mouse_grab_slot) || dragging || resizing;

  if (!pointer_held && hover != focused_slot) {
    // Both sides, so a client can tell idle from unfocused.
    if (-1 != focused_slot && windows[focused_slot].in_use) {
      wm_event_push(focused_slot, WM_EVENT_FOCUS, 0, 0);
    }
    if (-1 != hover) {
      wm_event_push(hover, WM_EVENT_FOCUS, 1, 0);
    }
    focused_slot = hover;
  }

  if (press_edge && !pointer_held && -1 != hover) {
    z_raise(hover);

    struct window *hw = &windows[hover];
    int hcx = content_x(hw);
    int hcy = content_y(hw);
    bool on_content = cursor_x >= hcx && cursor_x < hcx + (int)hw->width &&
                      cursor_y >= hcy && cursor_y < hcy + (int)hw->height;

    if (on_content) {
      // The client owns this gesture until every button is up.
      mouse_grab_slot = hover;
    } else if (!left_edge) {
      // A non-left press on wmx's chrome: nothing is bound to it.
    } else if (in_close_button(&windows[hover], cursor_x, cursor_y)) {
      // Only a request: a client that ignores it keeps its window.
      wm_event_push(hover, WM_EVENT_CLOSE, 0, 0);
    } else if (in_resizebar(&windows[hover], cursor_x, cursor_y)) {
      struct window *w = &windows[hover];
      resizing = true;
      resize_slot = hover;
      resize_segment_held = resize_segment(w, cursor_x);
      resize_anchor_x = cursor_x;
      resize_anchor_y = cursor_y;
      resize_orig_x = w->x;
      resize_orig_y = w->y;
      resize_orig_w = w->width;
      resize_orig_h = w->height;
      resize_track();
    } else if (cursor_y < content_y(&windows[hover])) {
      // After the close button, which lives inside the title bar.
      dragging = true;
      drag_slot = hover;
      drag_offset_x = cursor_x - windows[hover].x;
      drag_offset_y = cursor_y - windows[hover].y;
    }
  }

  if (resizing) {
    if (left_down) {
      resize_track();
    } else {
      // A client may exit while being resized.
      if (windows[resize_slot].in_use && windows[resize_slot].alive) {
        resize_request(resize_slot);
      }
      resizing = false;
      resize_slot = -1;
    }
  } else if (dragging) {
    struct window *w = &windows[drag_slot];
    if (left_down) {
      // Unclamped: the clamped cursor is what bounds how far a window goes.
      w->x = cursor_x - drag_offset_x;
      w->y = cursor_y - drag_offset_y;
    } else {
      dragging = false;
      drag_slot = -1;
    }
  } else {
    // A grab gets every event, wherever the cursor is.
    int target = (-1 != mouse_grab_slot) ? mouse_grab_slot : hover;
    if (-1 != target && windows[target].in_use && windows[target].alive) {
      struct window *w = &windows[target];
      int cx = content_x(w);
      int cy = content_y(w);
      bool inside = cursor_y >= cy && cursor_y < cy + (int)w->height &&
                    cursor_x >= cx && cursor_x < cx + (int)w->width;
      // A grab gets out-of-bounds coordinates, to keep tracking a drag.
      // Ungrabbed, the frame is wmx's chrome and is never forwarded.
      if (inside || -1 != mouse_grab_slot) {
        struct mouse_event local;
        local.buttons = ev.buttons;
        local.x = cursor_x - cx;
        local.y = cursor_y - cy;
        mouse_push(target, local);
      }
    }
  }

  // After forwarding, so the release reaches the window that owned it.
  if (0 == ev.buttons) {
    mouse_grab_slot = -1;
  }

  prev_buttons = ev.buttons;
}

// With no focused window, keystrokes are dropped.
static void wmx_drain_keyboard(void) {
  for (int i = 0; i < WMX_DRAIN_MAX; i++) {
    struct key_event ev;
    if (!gfx_next_key(&host, &ev)) {
      break;
    }
    if (-1 != focused_slot) {
      kb_push(focused_slot, ev);
    }
  }
}

static void wmx_drain_mouse(void) {
  for (int i = 0; i < WMX_DRAIN_MAX; i++) {
    struct mouse_event ev;
    if (!gfx_next_mouse(&host, &ev)) {
      break;
    }
    wmx_handle_mouse_event(ev);
  }
}

// NULL before "frame" is opened. Never the back buffer: the client may be
// mid-draw in it.
static u32 *window_front_buffer(struct window *w) {
  if (!w->pixels) {
    return NULL;
  }
  return gfx_front_buffer(w->pixels);
}

static u64 last_composite_state = 0;
#define WMX_COMPOSITE_INTERVAL_MS 16
// Clients publish frames by a store into shared memory, which wakes nobody.
#define WMX_FRAME_POLL_MS 10
static bool composited_once = false;
static u64 last_composite_ms = 0;

// Everything wmx_composite() reads. A hash rather than dirty flags at each
// mutation site: a missed site fails silently, as a stale screen.
static u64 composite_state_hash(void) {
  u64 h = 1469598103934665603ULL; // FNV-1a
#define MIX(v)                                                                 \
  do {                                                                         \
    u64 _v = (u64)(v);                                                         \
    for (int _b = 0; _b < 8; _b++) {                                           \
      h ^= (_v >> (_b * 8)) & 0xFF;                                            \
      h *= 1099511628211ULL;                                                   \
    }                                                                          \
  } while (0)

  MIX(fb_width);
  MIX(fb_height);
  MIX(menu_open);
  MIX(menu_x);
  MIX(menu_y);
  MIX(menu_hover);
  // Labels too: two menus can share a size and a place.
  if (menu_open) {
    for (int i = 0; i < menu_count; i++) {
      for (const char *c = menu_items[i].label; *c; c++) {
        MIX(*c);
      }
    }
  }
  if (!host_draws_cursor()) {
    MIX(cursor_x);
    MIX(cursor_y);
  }
  MIX(focused_slot);
  MIX(z_count);
  MIX(resizing);
  MIX(resize_slot);
  MIX(resize_new_x);
  MIX(resize_new_y);
  MIX(resize_new_w);
  MIX(resize_new_h);

  const u32 *t = (const u32 *)&theme;
  for (size_t i = 0; i < sizeof(theme) / sizeof(u32); i++) {
    MIX(t[i]);
  }
  MIX(wallpaper_generation);

  for (size_t i = 0; i < z_count; i++) {
    int slot = z_order[i];
    MIX(slot);
    if (slot < 0 || slot >= WMX_MAX_WINDOWS) {
      continue;
    }
    struct window *w = &windows[slot];
    MIX(w->in_use);
    MIX(w->alive);
    if (!w->in_use || !w->alive) {
      continue;
    }
    MIX(w->x);
    MIX(w->y);
    MIX(w->width);
    MIX(w->height);
    MIX(in_close_button(w, cursor_x, cursor_y));
    for (const char *c = w->title; *c; c++) {
      MIX(*c);
    }
    // front_index only toggles, so two publishes would leave it unchanged.
    if (w->pixels) {
      struct gfx_frame_header *hdr = (struct gfx_frame_header *)w->pixels;
      MIX(hdr->frame_seq);
      MIX(hdr->front_index);
    }
  }
#undef MIX
  return h;
}

// Nothing below the topmost window covering all of draw_clip is visible.
static size_t first_visible_z(void) {
  for (size_t i = z_count; i-- > 0;) {
    struct window *w = &windows[z_order[i]];
    if (!w->in_use || !w->alive) {
      continue;
    }
    struct drect frame = {w->x, w->y, w->x + frame_width(w),
                          w->y + frame_height(w)};
    struct drect clip = draw_clip;
    clip.x0 = clip.x0 < 0 ? 0 : clip.x0;
    clip.y0 = clip.y0 < 0 ? 0 : clip.y0;
    clip.x1 = clip.x1 > (int)fb_width ? (int)fb_width : clip.x1;
    clip.y1 = clip.y1 > (int)fb_height ? (int)fb_height : clip.y1;
    if (frame.x0 <= clip.x0 && frame.y0 <= clip.y0 && frame.x1 >= clip.x1 &&
        frame.y1 >= clip.y1) {
      return i;
    }
  }
  return z_count;
}

static void draw_scene(u32 *target) {
  size_t first = first_visible_z();
  if (first == z_count) {
    first = 0;
    draw_desktop(target);
  }

  for (size_t i = first; i < z_count; i++) {
    int slot = z_order[i];
    struct window *w = &windows[slot];
    if (!w->in_use || !w->alive) {
      continue;
    }

    bool focused = (slot == focused_slot);
    u32 bar_bg = focused ? theme.title_bg : theme.title_bg_unfocused;
    u32 light = focused ? theme.bevel_light : theme.bevel_light_unfocused;
    u32 dark = focused ? theme.bevel_dark : theme.bevel_dark_unfocused;
    u32 text = focused ? theme.title_text : theme.title_text_unfocused;

    // Filled, not four lines: the pieces below cover the middle, and the
    // border colour fills any gap they leave.
    fill_rect(target, fb_width, fb_height, w->x, w->y, frame_width(w),
             frame_height(w), theme.border);

    draw_bevel(target, fb_width, fb_height, w->x + WMX_BORDER,
               titlebar_y(w), (int)w->width, WMX_TITLEBAR_HEIGHT, bar_bg, light,
               dark);

    int bx, by, bsize;
    close_button_rect(w, &bx, &by, &bsize);
    bool button_hot = in_close_button(w, cursor_x, cursor_y);
    draw_bevel(target, fb_width, fb_height, bx, by, bsize, bsize,
               button_hot ? theme.button_hover_bg : bar_bg, light, dark);
    draw_close_glyph(target, fb_width, fb_height, bx, by, bsize,
                     theme.button_glyph);

    int title_len = (int)strlen(w->title);
    int title_px = title_len * WMX_TITLE_CELL_W;
    int bar_left = w->x + WMX_BORDER;
    int tx = bar_left + ((int)w->width - title_px) / 2;
    if (tx < bar_left + WMX_TITLE_PAD_X) {
      tx = bar_left + WMX_TITLE_PAD_X;
    }
    draw_string(target, fb_width, fb_height, tx,
                titlebar_y(w) + (WMX_TITLEBAR_HEIGHT - WMX_TITLE_CELL_H) / 2,
                w->title, text, bx - WMX_TITLE_PAD_X);

    // The grooves mark where the three drag handles divide.
    int rb_y = resizebar_y(w);
    int rb_left = w->x + WMX_BORDER;
    draw_hgradient(target, fb_width, fb_height, rb_left, rb_y,
                   (int)w->width, WMX_RESIZEBAR_HEIGHT, theme.resize_left,
                   theme.resize_right);
    if ((int)w->width > 2 * WMX_RESIZE_CORNER) {
      int seps[2] = {rb_left + WMX_RESIZE_CORNER,
                     rb_left + (int)w->width - WMX_RESIZE_CORNER};
      for (int sep = 0; sep < 2; sep++) {
        fill_rect(target, fb_width, fb_height, seps[sep], rb_y, 1,
                 WMX_RESIZEBAR_HEIGHT, theme.resize_groove_dark);
        fill_rect(target, fb_width, fb_height, seps[sep] + 1, rb_y, 1,
                 WMX_RESIZEBAR_HEIGHT, theme.resize_groove_light);
      }
    }

    u32 *front = window_front_buffer(w);
    if (front) {
      // Clipped on both sides: a window can hang off either edge.
      int cy = content_y(w);
      int dst_x = content_x(w);
      int src_col = 0;
      int copy_w = (int)w->width;
      int left = draw_clip.x0 > 0 ? draw_clip.x0 : 0;
      int right = draw_clip.x1 < (int)fb_width ? draw_clip.x1 : (int)fb_width;
      if (dst_x < left) {
        src_col = left - dst_x;
        copy_w -= src_col;
        dst_x = left;
      }
      if (dst_x + copy_w > right) {
        copy_w = right - dst_x;
      }
      for (int row = 0; copy_w > 0 && row < (int)w->height; row++) {
        int sy = cy + row;
        if (sy < 0 || sy >= (int)fb_height || sy < draw_clip.y0 ||
            sy >= draw_clip.y1) {
          continue;
        }
        memcpy(&target[(size_t)sy * fb_width + (size_t)dst_x],
              &front[(size_t)row * (int)w->width + src_col],
              (size_t)copy_w * sizeof(u32));
      }
    }
  }

  // Over every window, under the cursor.
  if (resizing && -1 != resize_slot) {
    struct window preview = windows[resize_slot];
    preview.x = resize_new_x;
    preview.y = resize_new_y;
    preview.width = resize_new_w;
    preview.height = resize_new_h;
    draw_outline(target, fb_width, fb_height, preview.x, preview.y,
                 frame_width(&preview), frame_height(&preview),
                 theme.resize_outline);
  }

  // Over every window, under the cursor.
  if (menu_open) {
    int mw = menu_width(), mh = menu_height();
    fill_rect(target, fb_width, fb_height, menu_x, menu_y, mw, mh,
              theme.border);
    for (int i = 0; i < menu_count; i++) {
      int iy = menu_y + WMX_BORDER + i * WMX_MENU_ITEM_H;
      int ix = menu_x + WMX_BORDER;
      int iw = mw - 2 * WMX_BORDER;
      bool hot = (i == menu_hover);
      draw_bevel(target, fb_width, fb_height, ix, iy, iw,
                 WMX_MENU_ITEM_H, hot ? theme.button_hover_bg : theme.title_bg,
                 theme.bevel_light, theme.bevel_dark);
      draw_string(target, fb_width, fb_height, ix + WMX_MENU_PAD_X,
                  iy + (WMX_MENU_ITEM_H - WMX_TITLE_CELL_H) / 2,
                  menu_items[i].label, theme.title_text, ix + iw);
    }
  }

  if (!host_draws_cursor()) {
    fill_rect(target, fb_width, fb_height, cursor_x - WMX_CURSOR_SIZE / 2,
              cursor_y - WMX_CURSOR_SIZE / 2, WMX_CURSOR_SIZE, WMX_CURSOR_SIZE,
              theme.cursor);
  }

}

// --- damage ---
// What wmx_composite() last drew, to diff the current scene against.
struct drawn_window {
  bool present;
  int x, y, w, h; // frame
  int cx, cy, cw, ch; // content
  u64 content; // frame_seq and front_index
  u64 deco;    // title, focus, close-button hover
  int z;       // position in z_order
};

#define WMX_DAMAGE_MAX 32

struct damage {
  struct drect r[WMX_DAMAGE_MAX];
  int count;
  bool full;
};

static struct drawn_window drawn[WMX_MAX_WINDOWS];
static bool drawn_valid = false;
static u64 drawn_global;
static int drawn_cursor_x, drawn_cursor_y;
static u64 drawn_menu;
static int drawn_menu_x, drawn_menu_y, drawn_menu_w, drawn_menu_h;
static bool drawn_menu_open;
static u64 drawn_resize;
static bool drawn_resize_active;
static int drawn_resize_x, drawn_resize_y, drawn_resize_w, drawn_resize_h;

// Each half of screen_region was last drawn two composites ago, so a
// composite redraws its own damage and the one before it.
static struct damage prev_damage;

static u64 mix64(u64 h, u64 v) {
  for (int b = 0; b < 8; b++) {
    h ^= (v >> (b * 8)) & 0xFF;
    h *= 1099511628211ULL;
  }
  return h;
}

static void damage_add(struct damage *d, int x, int y, int w, int h) {
  int x0 = x < 0 ? 0 : x;
  int y0 = y < 0 ? 0 : y;
  int x1 = x + w > (int)fb_width ? (int)fb_width : x + w;
  int y1 = y + h > (int)fb_height ? (int)fb_height : y + h;
  if (x1 <= x0 || y1 <= y0 || d->full) {
    return;
  }
  if (d->count == WMX_DAMAGE_MAX) {
    d->full = true;
    return;
  }
  d->r[d->count++] = (struct drect){x0, y0, x1, y1};
}

static void damage_outline(struct damage *d, int x, int y, int w, int h) {
  damage_add(d, x, y, w, 1);
  damage_add(d, x, y + h - 1, w, 1);
  damage_add(d, x, y, 1, h);
  damage_add(d, x + w - 1, y, 1, h);
}

static void describe_window(int slot, int z, struct drawn_window *out) {
  struct window *w = &windows[slot];
  memset(out, 0, sizeof(*out));
  if (!w->in_use || !w->alive) {
    return;
  }
  out->present = true;
  out->z = z;
  out->x = w->x;
  out->y = w->y;
  out->w = frame_width(w);
  out->h = frame_height(w);
  out->cx = content_x(w);
  out->cy = content_y(w);
  out->cw = (int)w->width;
  out->ch = (int)w->height;
  if (w->pixels) {
    struct gfx_frame_header *hdr = (struct gfx_frame_header *)w->pixels;
    out->content = mix64(mix64(1469598103934665603ULL, hdr->frame_seq),
                         hdr->front_index);
  }
  u64 deco = 1469598103934665603ULL;
  for (const char *c = w->title; *c; c++) {
    deco = mix64(deco, (u64)*c);
  }
  deco = mix64(deco, slot == focused_slot);
  deco = mix64(deco, in_close_button(w, cursor_x, cursor_y));
  out->deco = deco;
}

// Diffs the scene against what was last drawn and records what changed.
static void compute_damage(struct damage *d) {
  d->count = 0;
  d->full = false;

  u64 global = mix64(mix64(1469598103934665603ULL, fb_width), fb_height);
  const u32 *t = (const u32 *)&theme;
  for (size_t i = 0; i < sizeof(theme) / sizeof(u32); i++) {
    global = mix64(global, t[i]);
  }
  global = mix64(global, wallpaper_generation);
  if (!drawn_valid || global != drawn_global) {
    d->full = true;
  }
  drawn_global = global;

  struct drawn_window now[WMX_MAX_WINDOWS];
  memset(now, 0, sizeof(now));
  for (size_t i = 0; i < z_count; i++) {
    int slot = z_order[i];
    if (slot >= 0 && slot < WMX_MAX_WINDOWS) {
      describe_window(slot, (int)i, &now[slot]);
    }
  }
  for (int slot = 0; slot < WMX_MAX_WINDOWS; slot++) {
    struct drawn_window *o = &drawn[slot], *n = &now[slot];
    bool whole = o->present != n->present || o->x != n->x || o->y != n->y ||
                 o->w != n->w || o->h != n->h || o->deco != n->deco ||
                 o->z != n->z;
    if (whole) {
      if (o->present) {
        damage_add(d, o->x, o->y, o->w, o->h);
      }
      if (n->present) {
        damage_add(d, n->x, n->y, n->w, n->h);
      }
    } else if (n->present && o->content != n->content) {
      damage_add(d, n->cx, n->cy, n->cw, n->ch);
    }
    *o = *n;
  }

  int half = WMX_CURSOR_SIZE / 2;
  if (!host_draws_cursor() &&
      (cursor_x != drawn_cursor_x || cursor_y != drawn_cursor_y)) {
    damage_add(d, drawn_cursor_x - half, drawn_cursor_y - half,
               WMX_CURSOR_SIZE, WMX_CURSOR_SIZE);
    damage_add(d, cursor_x - half, cursor_y - half, WMX_CURSOR_SIZE,
               WMX_CURSOR_SIZE);
    drawn_cursor_x = cursor_x;
    drawn_cursor_y = cursor_y;
  }

  u64 menu = mix64(mix64(mix64(mix64(1469598103934665603ULL, menu_open),
                               (u64)menu_x),
                         (u64)menu_y),
                   (u64)menu_hover);
  if (menu_open) {
    for (int i = 0; i < menu_count; i++) {
      for (const char *c = menu_items[i].label; *c; c++) {
        menu = mix64(menu, (u64)*c);
      }
    }
  }
  if (menu != drawn_menu) {
    if (drawn_menu_open) {
      damage_add(d, drawn_menu_x, drawn_menu_y, drawn_menu_w, drawn_menu_h);
    }
    if (menu_open) {
      damage_add(d, menu_x, menu_y, menu_width(), menu_height());
    }
    drawn_menu = menu;
    drawn_menu_open = menu_open;
    drawn_menu_x = menu_x;
    drawn_menu_y = menu_y;
    drawn_menu_w = menu_open ? menu_width() : 0;
    drawn_menu_h = menu_open ? menu_height() : 0;
  }

  bool resize_active = resizing && -1 != resize_slot;
  int rx = 0, ry = 0, rw = 0, rh = 0;
  if (resize_active) {
    struct window preview = windows[resize_slot];
    preview.x = resize_new_x;
    preview.y = resize_new_y;
    preview.width = resize_new_w;
    preview.height = resize_new_h;
    rx = preview.x;
    ry = preview.y;
    rw = frame_width(&preview);
    rh = frame_height(&preview);
  }
  u64 resize = mix64(mix64(mix64(mix64(mix64(1469598103934665603ULL,
                                             resize_active),
                                       (u64)rx),
                                 (u64)ry),
                           (u64)rw),
                     (u64)rh);
  if (resize != drawn_resize) {
    if (drawn_resize_active) {
      damage_outline(d, drawn_resize_x, drawn_resize_y, drawn_resize_w,
                     drawn_resize_h);
    }
    if (resize_active) {
      damage_outline(d, rx, ry, rw, rh);
    }
    drawn_resize = resize;
    drawn_resize_active = resize_active;
    drawn_resize_x = rx;
    drawn_resize_y = ry;
    drawn_resize_w = rw;
    drawn_resize_h = rh;
  }

  drawn_valid = true;
}

// A tile inside the content of the topmost window touching it is one copy
// from that window; any other is the whole scene, clipped to it.
#define WMX_TILE 64
#define WMX_TILES_X_MAX 64
#define WMX_TILES_Y_MAX 64

static bool tile_dirty[WMX_TILES_Y_MAX][WMX_TILES_X_MAX];

static bool rects_overlap(struct drect a, struct drect b) {
  return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1;
}

static bool rect_contains(struct drect outer, struct drect inner) {
  return outer.x0 <= inner.x0 && outer.y0 <= inner.y0 &&
         outer.x1 >= inner.x1 && outer.y1 >= inner.y1;
}

// The window whose content alone decides every pixel of `t`, or NULL.
static struct window *tile_owner(struct drect t) {
  int half = WMX_CURSOR_SIZE / 2;
  struct drect cursor = {cursor_x - half, cursor_y - half,
                         cursor_x - half + WMX_CURSOR_SIZE,
                         cursor_y - half + WMX_CURSOR_SIZE};
  if (!host_draws_cursor() && rects_overlap(t, cursor)) {
    return NULL;
  }
  if (menu_open) {
    struct drect m = {menu_x, menu_y, menu_x + menu_width(),
                      menu_y + menu_height()};
    if (rects_overlap(t, m)) {
      return NULL;
    }
  }
  if (resizing && -1 != resize_slot) {
    return NULL;
  }
  for (size_t i = z_count; i-- > 0;) {
    struct window *w = &windows[z_order[i]];
    if (!w->in_use || !w->alive) {
      continue;
    }
    struct drect frame = {w->x, w->y, w->x + frame_width(w),
                          w->y + frame_height(w)};
    if (!rects_overlap(t, frame)) {
      continue;
    }
    struct drect content = {content_x(w), content_y(w),
                            content_x(w) + (int)w->width,
                            content_y(w) + (int)w->height};
    return (window_front_buffer(w) && rect_contains(content, t)) ? w : NULL;
  }
  return NULL;
}

static void redraw_tile(struct drect t) {
  struct window *w = tile_owner(t);
  if (!w) {
    draw_clip = t;
    draw_scene(back_fb_pixels);
    return;
  }
  u32 *front = window_front_buffer(w);
  int src_x = t.x0 - content_x(w);
  int src_y = t.y0 - content_y(w);
  for (int y = t.y0; y < t.y1; y++) {
    memcpy(&back_fb_pixels[(size_t)y * fb_width + (size_t)t.x0],
           &front[(size_t)(src_y + (y - t.y0)) * w->width + (size_t)src_x],
           (size_t)(t.x1 - t.x0) * sizeof(u32));
  }
}

static void redraw_and_copy(const struct damage *d) {
  int tiles_x = ((int)fb_width + WMX_TILE - 1) / WMX_TILE;
  int tiles_y = ((int)fb_height + WMX_TILE - 1) / WMX_TILE;
  if (tiles_x > WMX_TILES_X_MAX || tiles_y > WMX_TILES_Y_MAX) {
    for (int i = 0; i < d->count; i++) {
      draw_clip = d->r[i];
      draw_scene(back_fb_pixels);
    }
    u32 stride = fb_stride ? fb_stride : fb_width;
    for (u32 y = 0; y < fb_height; y++) {
      memcpy(&fb_pixels[(size_t)y * stride], &back_fb_pixels[(size_t)y * fb_width],
             (size_t)fb_width * sizeof(u32));
    }
    return;
  }
  memset(tile_dirty, 0, sizeof(tile_dirty));
  for (int i = 0; i < d->count; i++) {
    const struct drect *r = &d->r[i];
    for (int ty = r->y0 / WMX_TILE; ty <= (r->y1 - 1) / WMX_TILE; ty++) {
      for (int tx = r->x0 / WMX_TILE; tx <= (r->x1 - 1) / WMX_TILE; tx++) {
        tile_dirty[ty][tx] = true;
      }
    }
  }
  for (int ty = 0; ty < tiles_y; ty++) {
    for (int tx = 0; tx < tiles_x; tx++) {
      if (!tile_dirty[ty][tx]) {
        continue;
      }
      struct drect t = {tx * WMX_TILE, ty * WMX_TILE, (tx + 1) * WMX_TILE,
                        (ty + 1) * WMX_TILE};
      t.x1 = t.x1 > (int)fb_width ? (int)fb_width : t.x1;
      t.y1 = t.y1 > (int)fb_height ? (int)fb_height : t.y1;
      redraw_tile(t);
      u32 stride = fb_stride ? fb_stride : fb_width;
      for (int y = t.y0; y < t.y1; y++) {
        memcpy(&fb_pixels[(size_t)y * stride + (size_t)t.x0],
               &back_fb_pixels[(size_t)y * fb_width + (size_t)t.x0],
               (size_t)(t.x1 - t.x0) * sizeof(u32));
      }
    }
  }
}

static void wmx_composite(void) {
  // Re-taken every time: the flip at the end swaps the halves.
  back_fb_pixels = gfx_back_buffer(screen_region);

  struct damage now;
  compute_damage(&now);
  // composite_state_hash() saw a change the diff does not know about.
  if (!now.full && 0 == now.count) {
    now.full = true;
  }

  struct damage both = now;
  if (prev_damage.full) {
    both.full = true;
  }
  for (int i = 0; !both.full && i < prev_damage.count; i++) {
    if (both.count == WMX_DAMAGE_MAX) {
      both.full = true;
      break;
    }
    both.r[both.count++] = prev_damage.r[i];
  }
  if (both.full) {
    both.count = 1;
    both.r[0] = (struct drect){0, 0, (int)fb_width, (int)fb_height};
  }

  redraw_and_copy(&both);
  draw_clip = (struct drect){-0x7FFFFFFF, -0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF};
  prev_damage = now;

  struct gfx_damage changed = {0, 0, 0, 0};
  for (int i = 0; !now.full && i < now.count; i++) {
    const struct drect *r = &now.r[i];
    if (0 == i) {
      changed = (struct gfx_damage){r->x0, r->y0, r->x1, r->y1};
      continue;
    }
    changed.x0 = r->x0 < changed.x0 ? r->x0 : changed.x0;
    changed.y0 = r->y0 < changed.y0 ? r->y0 : changed.y0;
    changed.x1 = r->x1 > changed.x1 ? r->x1 : changed.x1;
    changed.y1 = r->y1 > changed.y1 ? r->y1 : changed.y1;
  }
  gfx_set_damage(&host, changed.x0, changed.y0, changed.x1, changed.y1);

  // Same two stores, same order, as gfx_end_frame(): readers of
  // "/graphics/0/frame" rely on it.
  screen_region->front_index = 1 - (screen_region->front_index & 1);
  screen_region->frame_seq++;
}

// The composite target, handed out as "/graphics/0/frame".
static err_t screen_alloc_back(void) {
  u64 size = gfx_frame_bytes(fb_width, fb_height);
  int od;
  void *ptr;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_shm_create(size, &od))) {
    return e;
  }
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, size, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, od, 0, &ptr))) {
    close(od);
    return e;
  }
  memset(ptr, 0, size);
  struct gfx_frame_header *header = ptr;
  header->magic = GFX_FRAME_MAGIC;
  header->version = GFX_FRAME_VERSION;
  header->width = fb_width;
  header->height = fb_height;
  header->pitch = fb_width * (u32)sizeof(u32);

  if (screen_region) {
    UNUSED(sa_munmap(screen_region, (size_t)screen_region_bytes));
  }
  if (-1 != back_fb) {
    close(back_fb);
  }
  screen_region = header;
  screen_region_bytes = size;
  back_fb = od;
  // The replacement is blank, so the skip in wmx_poll() must not
  // decide this screen is already drawn.
  composited_once = false;
  drawn_valid = false;
  return ERROR_SUCCESS;
}

// Children hold their own copies of our channels, so they would outlive us
// unless killed.
static void wmx_shutdown(void) {
  for (int i = 0; i < WMX_MAX_WINDOWS; i++) {
    if (windows[i].in_use && windows[i].alive) {
      wm_event_push(i, WM_EVENT_CLOSE, 0, 0);
    }
    if (-1 != windows[i].proc) {
      if (-1 == process_kill(windows[i].proc)) {
        LOG("window %d: could not terminate its client: %s (errno %d)\n", i,
            strerror(errno), errno);
      }
      UNUSED(waitod(windows[i].proc, NULL, NULL));
      close(windows[i].proc);
      windows[i].proc = -1;
    }
  }
  gfx_window_close(&host);
  LOG("host window closed, exiting\n");
  exit(0);
}

static void wmx_poll(void) {
  // First, as libgfx requires: it can replace the frame region.
  if (!gfx_poll(&host)) {
    wmx_shutdown();
  }
  fb_stride = host.pitch / (u32)sizeof(u32);
  if (host.width != fb_width || host.height != fb_height) {
    fb_width = host.width;
    fb_height = host.height;
    cursor_x = clampi(cursor_x, 0, (int)fb_width - 1);
    cursor_y = clampi(cursor_y, 0, (int)fb_height - 1);
    err_t e;
    if (ERROR_SUCCESS != (e = screen_alloc_back())) {
      LOG("could not resize the composite target to %ux%u: %s (%d)\n", fb_width,
          fb_height, error_name(e), e);
    }
  }
  // Valid only until gfx_end_frame() below.
  fb_pixels = gfx_begin_frame(&host);

  close_pending();
  wallpaper_close_doomed();
  reap_pending();
  wmx_drain_keyboard();
  wmx_drain_mouse();

  static int sent_x = -1, sent_y = -1;
  static u32 sent_colour;
  if (host_draws_cursor() && (cursor_x != sent_x || cursor_y != sent_y ||
                              theme.cursor != sent_colour)) {
    struct gfx_cursor c = {theme.cursor, WMX_CURSOR_SIZE};
    gfx_set_cursor(&host, cursor_x, cursor_y, &c);
    sent_x = cursor_x;
    sent_y = cursor_y;
    sent_colour = theme.cursor;
  }

  UNUSED(desktop_fit());

  // This loop also answers client requests, so no composite for an unchanged
  // screen and at most one per interval: clients publish out of step.
  u64 now_ms = uptime_ms();
  u64 state = composite_state_hash();
  if ((!composited_once || state != last_composite_state) &&
      now_ms - last_composite_ms >= WMX_COMPOSITE_INTERVAL_MS &&
      gfx_can_draw(&host)) {
    last_composite_ms = now_ms;
    wmx_composite();
    last_composite_state = state;
    composited_once = true;
    // Only on a composite: publishing without having drawn would show
    // the other buffer, which holds the screen from two composites ago.
    gfx_mark_dirty(&host);
    gfx_end_frame(&host);
  }
}

static i32 wmx_wait_ms(void) {
  if (!gfx_can_draw(&host) ||
      (composited_once && composite_state_hash() == last_composite_state)) {
    return WMX_FRAME_POLL_MS;
  }
  u64 since = uptime_ms() - last_composite_ms;
  return since >= WMX_COMPOSITE_INTERVAL_MS
             ? 0
             : (i32)(WMX_COMPOSITE_INTERVAL_MS - since);
}

#define WMX_WATCH_MAX 3
static int host_watched[WMX_WATCH_MAX];
static int host_watched_count = 0;

static void on_host_ready(int od) {
  for (int i = 0; i < host_watched_count; i++) {
    if (host_watched[i] == od) {
      host_watched[i] = host_watched[--host_watched_count];
      return;
    }
  }
}

static void host_watch(void) {
  int ods[WMX_WATCH_MAX];
  int n = gfx_pending_ods(&host, ods, WMX_WATCH_MAX);
  for (int i = 0; i < n && host_watched_count < WMX_WATCH_MAX; i++) {
    if (fs_server_watch_od(ods[i], on_host_ready)) {
      host_watched[host_watched_count++] = ods[i];
    }
  }
}

// Before gfx_poll() and the drains: consuming a reply closes its channel,
// which must not still be registered.
static void host_unwatch(void) {
  for (int i = 0; i < host_watched_count; i++) {
    fs_server_unwatch_od(host_watched[i]);
  }
  host_watched_count = 0;
}

// Unsandboxed: the child inherits wmx's whole mount table, plus its own
// "/graphics/self/", "/graphics/wm/" and "/graphics/". `extra` is argv[1..].
static void close_desktop_channels(int wm_reader, int wm_writer,
                                   int root_reader, int root_writer) {
  close(wm_reader);
  close(wm_writer);
  close(root_reader);
  close(root_writer);
}

static bool wmx_spawn_app(const char *path, const char *name, u32 content_width,
                          u32 content_height, const char *const *extra,
                          size_t num_extra, int *out_slot) {
  if (num_extra > WMX_MAX_SPAWN_ARGS) {
    LOG("%s: too many arguments\n", name);
    return false;
  }

  int desktop_slot = -1;
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    if (-1 == wm_conns[i] && -1 == root_conns[i]) {
      desktop_slot = i;
      break;
    }
  }
  int wm_reader = -1, wm_writer = -1;
  int root_reader = -1, root_writer = -1;
  if (-1 == desktop_slot) {
    LOG("%s: no room for a wm control channel\n", name);
    return false;
  }
  // Before the fork, so no child execs only to find there is no window.
  if (-1 == window_free_slot() || !handles_available()) {
    LOG("%s: no room for another window\n", name);
    return false;
  }
  if (-1 == channel(&wm_reader, &wm_writer)) {
    LOG("%s: wm control channel() failed: %s (errno %d)\n", name,
        strerror(errno), errno);
    return false;
  }
  if (-1 == channel(&root_reader, &root_writer)) {
    LOG("%s: desktop namespace channel() failed: %s (errno %d)\n", name,
        strerror(errno), errno);
    close(wm_reader);
    close(wm_writer);
    return false;
  }

  int reader, writer;
  if (-1 == channel(&reader, &writer)) {
    LOG("channel() failed: %s (errno %d)\n", strerror(errno), errno);
    close_desktop_channels(wm_reader, wm_writer, root_reader, root_writer);
    return false;
  }

  // The capability is what lets window_release_if_done() waitod() this child.
  int proc = -1;
  pid_t pid = fork_handle(&proc);
  if (-1 == pid) {
    LOG("fork_handle() failed: %s (errno %d)\n", strerror(errno), errno);
    close(reader);
    close(writer);
    close_desktop_channels(wm_reader, wm_writer, root_reader, root_writer);
    return false;
  }

  if (0 != pid) {
    close(writer); // now owned by the child
    close(wm_writer); // likewise
    close(root_writer);
    wm_conns[desktop_slot] = wm_reader;
    root_conns[desktop_slot] = root_reader;
    // Minted outside open(), so they join the dispatch set explicitly.
    if (!fs_server_add_client(wm_reader) ||
        !fs_server_add_client(root_reader)) {
      LOG("%s: could not serve its desktop channels\n", name);
    }
    int slot;
    if (!window_alloc(reader, content_width, content_height, name, proc,
                      &slot)) {
      close(reader);
      close(proc);
      return false;
    }
    window_place_cascade(slot);
    z_append(slot);

    LOG("spawned %s, pid=%d at (%d,%d) %ux%u\n", name, pid, windows[slot].x,
        windows[slot].y, content_width, content_height);
    *out_slot = slot;
    return true;
  }

  close(reader); // server end stays with wmx, not this child
  close(wm_reader);
  close(root_reader);
  // The od table was cloned at fork: drop wmx's end of every channel it
  // serves and its handles on earlier children.
  for (int i = 0; i < WMX_MAX_WINDOWS; i++) {
    int owned[] = {windows[i].proc, windows[i].kb_conn, windows[i].mouse_conn,
                   windows[i].ctl_conn, windows[i].shm};
    for (size_t j = 0; j < sizeof(owned) / sizeof(*owned); j++) {
      if (-1 != owned[j]) {
        close(owned[j]);
      }
    }
  }
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    int owned[] = {wm_conns[i], theme_conns[i], root_conns[i],
                   info_conns[i].od};
    for (size_t j = 0; j < sizeof(owned) / sizeof(*owned); j++) {
      if (-1 != owned[j]) {
        close(owned[j]);
      }
    }
  }
  for (int i = 0; i < WMX_MAX_HANDLES; i++) {
    if (-1 != win_handles[i].od) {
      close(win_handles[i].od);
    }
  }
  // And our own host window: children get the "/graphics/self/" we serve.
  gfx_close_all();

  mount_table_add("/graphics/self/", writer);
  mount_table_add("/graphics/wm/", wm_writer);
  mount_table_add("/graphics/", root_writer);

  char *args[1 + WMX_MAX_SPAWN_ARGS + 1];
  args[0] = (char *)name;
  for (size_t i = 0; i < num_extra; i++) {
    args[1 + i] = (char *)extra[i];
  }
  args[1 + num_extra] = NULL;
  execv(path, args);
  LOG("execv(%s) failed: %s (errno %d)\n", path, strerror(errno), errno);
  exit(1);
}

// Exits rather than parking, which would hold the display's window and
// input forever.
static void wmx_give_up(const char *why, err_t e) {
  LOG("%s: %s (%d)\n", why, error_name(e), e);
  exit(1);
}

int main(int argc, char **argv) {
  LOG("started\n");
  root = argc > 1 && 0 == strcmp(argv[1], "--root");

  // Mouse coordinates are content-relative, which here is the screen origin.
  err_t e;
  if (ERROR_SUCCESS !=
      (e = gfx_window_open(GFX_WANT_KEYBOARD | GFX_WANT_MOUSE, &host))) {
    wmx_give_up("no window to claim", e);
  }
  fb_width = host.width;
  fb_height = host.height;
  fb_stride = host.pitch / (u32)sizeof(u32);
  gfx_set_manual_dirty(&host, true);
  UNUSED(gfx_set_title(&host, "wmx"));
  LOG("in a %ux%u window, pitch %u\n", fb_width, fb_height, host.pitch);

  if (ERROR_SUCCESS != (e = screen_alloc_back())) {
    wmx_give_up("back buffer alloc failed", e);
  }

  memset(windows, 0, sizeof(windows));
  for (int i = 0; i < WMX_MAX_WINDOWS; i++) {
    windows[i].kb_conn = -1;
    windows[i].mouse_conn = -1;
    windows[i].ctl_conn = -1;
    windows[i].shm = -1;
    windows[i].proc = -1;
  }
  for (int i = 0; i < WMX_MAX_WM_CONNS; i++) {
    wm_conns[i] = -1;
    theme_conns[i] = -1;
    root_conns[i] = -1;
    info_conns[i].od = -1;
    info_conns[i].id = 0;
    wallpaper_conns[i].od = -1;
    wallpaper_conns[i].doomed = false;
  }
  for (int i = 0; i < WMX_MAX_HANDLES; i++) {
    win_handles[i].od = -1;
    win_handles[i].slot = -1;
  }

  cursor_x = (int)fb_width / 2;
  cursor_y = (int)fb_height / 2;

  int server_channels[WMX_MAX_WINDOWS];
  size_t num_channels = 0;

  int slot;
  if (wmx_spawn_app("/bin/testgui", "testgui", 400, 300, NULL, 0, &slot)) {
    server_channels[num_channels++] = slot_handle(slot);
  }

  if (wmx_spawn_app("/bin/terminal", "terminal", 640, 384, NULL, 0, &slot)) {
    server_channels[num_channels++] = slot_handle(slot);
  }

  if (wmx_spawn_app("/bin/settings", "settings", 420, 460, NULL, 0, &slot)) {
    server_channels[num_channels++] = slot_handle(slot);
  }

  if (wmx_spawn_app("/bin/sysmon", "sysmon", 480, 560, NULL, 0, &slot)) {
    server_channels[num_channels++] = slot_handle(slot);
  }

#if WMX_SPAWN_GFXTOOL
  const char *gfxtool_args[] = {"selftest"};
  if (wmx_spawn_app("/bin/gfxtool", "gfxtool", 360, 240, gfxtool_args, 1,
                    &slot)) {
    server_channels[num_channels++] = slot_handle(slot);
  }
#endif

#if WMX_SPAWN_NESTED
  // Root only, or the inner one would recurse forever.
  if (root) {
    if (wmx_spawn_app("/bin/wmx", "wmx", 800, 560, NULL, 0, &slot)) {
      server_channels[num_channels++] = slot_handle(slot);
    }
  }
#endif

  // The clip's own size: swscale's unscaled fast path needs it to match.
#if WMX_SPAWN_VIDPLAY
  const char *vidplay_args[] = {WMX_VIDPLAY_CLIP};
  if (wmx_spawn_app("/bin/vidplay", "vidplay", WMX_VIDPLAY_W, WMX_VIDPLAY_H,
                    vidplay_args, 1, &slot)) {
    server_channels[num_channels++] = slot_handle(slot);
  }
#endif

  // Input reads park until there is an event.
  fs_server_set_own_output(FS_OP_READ);
  if (!fs_server_init(server_channels, num_channels, &wmx_ops)) {
    exit(1);
  }
  for (;;) {
    host_watch();
    fs_server_wait(wmx_wait_ms());
    fs_server_dispatch();
    host_unwatch();
    wmx_poll();
  }
}
