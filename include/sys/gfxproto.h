// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_GFXPROTO_H
#define SYS_GFXPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <stdbool.h>
#include <typedefs.h>

// The window-system protocol, in the same spirit as audioproto.h and
// fsproto.h: a userland-only agreement the kernel knows nothing about.
//
// Every GUI client reaches its window through one literal path,
// whatever its nesting depth: "/graphics/self/". What that resolves to
// is decided entirely by whoever built the client's mount table, which
// is what makes the compositor recursive by construction. Four resources
// live under it, each its own dedicated channel minted on open:
//
//   frame     the shared-memory surface below - mmap it, draw, flip.
//             Zero IPC per frame, which is the entire point. Opening
//             it means "give me the current surface", so it is
//             repeatable: that is how a resized client collects its
//             replacement buffer.
//   keyboard  this window's focus-filtered key events.
//   mouse     the same for mouse events, in window-local coordinates.
//   ctl       this window's control channel: read() pops struct
//             wm_event (the WM talking to the app), write() sends
//             struct wm_request (the app talking to the WM).
//
// Opening any of them is one-shot per window, except "frame".
//
// Those resources are also what a window *is*: it exists for as long
// as some process holds "ctl", "keyboard" or "mouse" on it, and ends
// when the last of them closes. "/graphics/self/" is a capability to
// use a window, not a reference to one - every descendant of a client
// inherits that name whether or not it ever draws, so a window that
// lived as long as the name did would outlive its client by however
// long its grandchildren happened to run. Once the window is over the
// name resolves to nothing: the window manager closes its own end of
// it.
//
// Two more opens return a window *connection* rather than a resource,
// because an OPEN reply is the only thing in this protocol that can
// carry an fd:
//
//   claim     "I am this window's client now." Every client opens
//             this first and uses the connection it gets back,
//             because no process can know whether it was spawned by
//             the window manager or launched inside a window somebody
//             else already holds - so it must not try to find out. If
//             nobody holds this window yet the reply is just another
//             connection to the same window and everything behaves as
//             it always did; if somebody does, the reply is a new
//             window stacked over theirs, and they are hidden until
//             it goes away (WM_EVENT_VISIBLE).
//   new       An additional window, unrelated to this one. For a
//             program that wants a second window, or a launcher that
//             will fork and mount the connection it gets back as its
//             child's "/graphics/self/".
//
// "/graphics/" itself, one prefix up, is the desktop's namespace:
//
//   screen        the composited screen, for a full screenshot.
//   <id>/frame    another window's live frame region.
//   <id>/info     struct wm_window_info for it (below).
//   new           the same mint as "self/new", for a launcher holding
//                 no window of its own - "self/new" has to be opened
//                 through a live window, which a program with no UI
//                 would otherwise have to keep one around for.
//
// It lists with getdent, and holding it means being able to read and
// write any window's pixels - the same trust level as "/graphics/wm/"
// and droppable the same way, with mount_table_remove().

// ---------------------------------------------------------------- frame

#define GFX_FRAME_MAGIC 0x3058464Du // "MFX0"
// 2 added frame_seq. Same struct size, so a client built against 1
// links and runs and simply never repaints; the version check is what
// makes that an error at open() instead. Binaries live on the ext2
// disk and are installed separately, so stale ones do happen.
// 3 added pitch and flags.
#define GFX_FRAME_VERSION 3

// The host wants WM_REQ_PRESENT after every publish and answers each with
// WM_EVENT_PRESENTED. Set by display hosts, never by wmx.
#define GFX_FRAME_PRESENT (1u << 0)

// The host draws the pointer over whatever it shows, from WM_REQ_CURSOR, so
// the client leaves it out of its frames.
#define GFX_FRAME_CURSOR (1u << 1)

// A whole page, not sizeof(struct gfx_frame_header), so both pixel buffers
// start page-aligned: a buffer at base+4 hands swscale a 4-byte aligned
// destination and pays unaligned stores on every frame.
#define GFX_FRAME_HEADER_SIZE 4096

struct gfx_frame_header {
  u32 magic;
  u32 version;
  // The size the server actually allocated for. Clients are told their size
  // in argv too, and both sides must check the two agree. A WM_EVENT_RESIZE
  // also has nothing to mean without these.
  u32 width;
  u32 height;
  // Which of the two buffers currently holds a complete frame. The
  // only field either side ever writes, and the client is the only one
  // that writes it: it draws into the buffer this does NOT name, then
  // stores the new index. The server only ever reads the named one, so
  // it can never catch a half-drawn frame.
  //
  // No barriers, because there is no userland atomics or fence
  // facility in this tree. Safe on x86_64 for the same three reasons
  // audio_region's clock pair is: naturally-aligned 32-bit stores are
  // atomic, volatile stops the compiler reordering, and x86-TSO stops
  // the CPU reordering two stores. A weakly-ordered port needs real
  // release/acquire here.
  volatile u32 front_index;
  // Bumped by the client on every publish, so the compositor can tell
  // "changed" from "unchanged". front_index cannot answer that: it
  // only toggles, so two publishes between two composites leave it
  // reading as it did before. Compared for inequality only, so
  // wrapping is fine. Stored after front_index; same no-barrier
  // reasoning as above.
  volatile u32 frame_seq;
  // Bytes per row of both buffers. width * 4 from every host except a
  // display host, whose scanout may need padded rows.
  u32 pitch;
  u32 flags; // GFX_FRAME_*
};

// Each buffer is padded to a page so buffer 1 starts aligned too, not
// just buffer 0.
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

// Whichever buffer holds a complete frame right now. Masked
// defensively - only 0 and 1 are ever written, but this is shared
// memory a peer could scribble anything into.
static inline u32 *gfx_front_buffer(struct gfx_frame_header *h) {
  return gfx_buffer(h, h->front_index & 1);
}

static inline u32 *gfx_back_buffer(struct gfx_frame_header *h) {
  return gfx_buffer(h, 1 - (h->front_index & 1));
}

// Both sides check this on map. The dimensions are what actually
// matter: disagreeing about them means both sides compute different
// buffer offsets into the same region.
static inline bool gfx_frame_valid(const struct gfx_frame_header *h,
                                   u32 width, u32 height) {
  return GFX_FRAME_MAGIC == h->magic && GFX_FRAME_VERSION == h->version &&
         width == h->width && height == h->height && 0 != width &&
         0 != height && h->pitch >= width * sizeof(u32) &&
         0 == h->pitch % sizeof(u32);
}

// ------------------------------------------------------- input events

// Produced by ps2d, routed per-window by the window manager. Defined here
// rather than redeclared at each boundary.
//
// Keys with no character of their own have `c` == 0. Named rather than raw
// scancodes: what a client wants to know is which key the user pressed, not
// what the 8042 sent, and a set-1 make code with its 0xE0 prefix is ps2d's
// business.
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
// F1..F12 are KEY_F1 + n. Contiguous on purpose.
#define KEY_F1 11
#define KEY_F12 (KEY_F1 + 11)

struct key_event {
  char c;
  // shift (bit 0), alt (bit 1), ctrl (bit 2), key_set (bit 3)
  u8 mode;
  u8 release; // 0 pressed, 1 released
  // KEY_* above, or KEY_NONE when `c` carries the answer instead.
  // Never both: a key either produces a character or is named here.
  u8 key;
};

struct mouse_event {
  u8 buttons;
  // Window-local when it arrives over a window's own "mouse" channel:
  // the origin is the top-left of the *content* area, not of the
  // window's on-screen footprint, and events over the title bar are
  // never forwarded at all - that is the WM's own chrome.
  int x;
  int y;
};

// --------------------------------------------------------- ctl: events

// Read from "ctl". The window manager talking to the application.

// Asking this window to go away. Cooperative, and necessarily so:
// there is no way for a window manager to force a client to stop
// drawing, and terminating the process is a separate authority it may
// not even hold (see SYS_SIGNAL_SEND, include/syscalls.h). An app
// that ignores this keeps its window.
#define WM_EVENT_CLOSE 1
// a = 1 gained focus, 0 lost it. Exists because a client otherwise
// cannot tell: it just silently stops receiving input.
#define WM_EVENT_FOCUS 2
// A suggestion, not an instruction: the window manager would like this
// window to be a x b. Nothing has changed yet and nothing will unless
// the client answers with WM_REQ_RESIZE - see that constant for why
// the client, not the window manager, owns a window's size. The client
// may answer with a different size, or ignore this entirely and keep
// the one it has.
#define WM_EVENT_RESIZE 3
// a = 1 this window's surface is on screen, 0 something claimed it and
// is drawing over it. Purely informational: a hidden window still owns
// its own buffer and may keep drawing into it, the compositor just
// doesn't read it. It exists for the same reason WM_EVENT_FOCUS does -
// otherwise being hidden is indistinguishable from nothing happening.
#define WM_EVENT_VISIBLE 4
// The user picked one of this window's own title-bar menu entries.
// a = the id the client gave when it registered the entry (see
// WM_REQ_ADD_MENU_ITEM). The window manager has no idea what it means
// and does nothing else about it.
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

// ------------------------------------------------------- ctl: requests

// Written to "ctl". The application talking to the window manager.

// data[] holds the title, NUL-terminated. The WM draws it; it is not
// otherwise interpreted.
#define WM_REQ_SET_TITLE 1
// "I am now a x b." Authoritative, and the only thing that actually
// changes a window's size.
//
// A window's size belongs to the client for the same reason its pixels
// do: the client is the one drawing into the buffer, and no window
// manager here can make it draw at a size it hasn't agreed to. Putting
// the decision anywhere else would be a fiction - the same fiction as
// a close button that could force an application to exit.
//
// So the direction of travel is: the window manager suggests
// (WM_EVENT_RESIZE, typically because the user dragged a frame), the
// client decides, and the client declares. A client is free to declare
// a size nobody asked for, at any time, with no suggestion involved -
// which is how a program that wants to grow itself does so.
//
// The server bounds what it will honour (a minimum, and a sanity limit
// well above the screen, since this allocates on the client's say-so)
// and otherwise obeys. By the time the write returns, the replacement
// buffer exists; re-open "frame" to collect it.
#define WM_REQ_RESIZE 2

// Adds an entry to this window's title-bar menu. a = an id of the
// client's choosing, data[] = the label, NUL-terminated. Picking it
// sends WM_EVENT_MENU back with that id.
//
// The point is that the window manager does not have to know what any
// of a program's actions are. Its own entries on that menu are the
// ones that are about the window rather than about the program -
// closing it - and everything else belongs to whoever is drawing in
// it. Entries are per-window and die with it; there is no removing
// one, because nothing has yet wanted to.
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

// What changed since the previous publish, in pixels, x1/y1 exclusive.
// x0 >= x1 means the whole frame.
struct gfx_damage {
  i32 x0, y0, x1, y1;
};

// The window manager's palette. Lives here rather than inside wmx
// because it is now something another program can read and write (see
// WM_THEME_* below) - a settings panel has to agree with wmx about
// what a theme *is*, which makes it protocol.
//
// Every field is 0xAARRGGBB. Alpha is carried but not blended: these
// land in a surface that is composited by memcpy.
//
// Read and written over a *separate* capability from any window's own
// "ctl" - the window manager mounts it at "/graphics/wm/" for the one
// program that should have it, and opening "theme" on that connection
// gives a channel whose reads return the palette in force and whose
// writes replace it. An ordinary application holds no such mount and
// so cannot repaint somebody else's desktop, which is the same rule
// every other resource here follows.
//
// There is no "apply" step and no invalidation: the compositor
// recomposites every tick from whatever this says, so a write is
// visible on the next frame.
#define WM_THEME_VERSION 1

struct wm_theme {
  u32 desktop;
  u32 cursor;

  u32 border; // 1px outline around the whole frame

  u32 title_bg;
  u32 title_bg_unfocused;
  u32 title_text;
  u32 title_text_unfocused;

  // Light goes on the top/left edge, dark on the bottom/right, which
  // is what makes a flat fill read as raised.
  u32 bevel_light;
  u32 bevel_dark;
  u32 bevel_light_unfocused;
  u32 bevel_dark_unfocused;

  u32 button_glyph;
  u32 button_hover_bg;

  // The one gradient: left-to-right across the resize bar, dark to
  // light. Small, but it is what stops the bottom edge looking like a
  // mistake.
  u32 resize_left;
  u32 resize_right;
  // The groove that separates the bar's three drag handles: one dark
  // pixel then one light, the same bevel trick turned on its side.
  u32 resize_groove_dark;
  u32 resize_groove_light;
  // The outline dragged during a resize.
  u32 resize_outline;
};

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

#define WM_TITLE_MAX 64

// What a read on "/graphics/<id>/info" returns. The frame region is
// self-describing about its own dimensions, so this exists for what it
// is not: which window this is, where it sits, and what it calls
// itself - what a window list or a task switcher needs.
//
// `id` is monotonic, not a slot index. Slots are reused, and a name
// that quietly re-points at a different window is a bug waiting to
// happen.
struct wm_window_info {
  u32 id;
  i32 x, y;
  u32 width, height;
  u32 visible;
  char title[WM_TITLE_MAX];
};

struct wm_request {
  u32 type;
  u32 a;
  u32 b;
  char data[WM_TITLE_MAX];
};

#ifdef __cplusplus
}
#endif
#endif // SYS_GFXPROTO_H
