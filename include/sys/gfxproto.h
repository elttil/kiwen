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

// The protocol between a display host (fbd, i915d, virtio_gpud) and the
// compositor that draws on its screen. The host is mounted at "/ipc/display"
// and serves:
//   claim  a connection that holds the screen until it closes; one at a time
//   frame  on the claim: the shared-memory surface below
//   ctl    on the claim: read struct wm_event, write struct wm_request

// ---------------------------------------------------------------- frame

#define GFX_FRAME_MAGIC 0x3058464Du // "MFX0"
#define GFX_FRAME_VERSION 3

// The host wants WM_REQ_PRESENT after every publish and answers each with
// WM_EVENT_PRESENTED.
#define GFX_FRAME_PRESENT (1u << 0)

// The host draws the pointer over whatever it shows, from WM_REQ_CURSOR, so
// the compositor leaves it out of its frames.
#define GFX_FRAME_CURSOR (1u << 1)

// A whole page, so both pixel buffers start page-aligned.
#define GFX_FRAME_HEADER_SIZE 4096

struct gfx_frame_header {
  u32 magic;
  u32 version;
  // The size of the screen.
  u32 width;
  u32 height;
  // Which buffer holds a complete frame. Only the compositor writes it,
  // after drawing into the other one. No fences: relies on x86-TSO store
  // order.
  volatile u32 front_index;
  // Bumped by the compositor on every publish, after front_index. Compared
  // for inequality only.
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
static inline bool gfx_frame_valid(const struct gfx_frame_header *h, u32 width,
                                   u32 height) {
  return GFX_FRAME_MAGIC == h->magic && GFX_FRAME_VERSION == h->version &&
         width == h->width && height == h->height && 0 != width &&
         0 != height && h->pitch >= width * sizeof(u32) &&
         0 == h->pitch % sizeof(u32);
}

// --------------------------------------------------------- ctl: events

// Read from "ctl": the host talking to the compositor.

// a = the frame_seq of a WM_REQ_PRESENT the host is finished with: the
// buffer that was front before that publish may be drawn into again.
#define WM_EVENT_PRESENTED 6

struct wm_event {
  u32 type;
  u32 a;
  u32 b;
};
_Static_assert(12 == sizeof(struct wm_event), "wm_event is ABI");

// ------------------------------------------------------- ctl: requests

// Written to "ctl": the compositor talking to the host.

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

#define WM_REQUEST_DATA_MAX 64

struct wm_request {
  u32 type;
  u32 a;
  u32 b;
  char data[WM_REQUEST_DATA_MAX];
};
_Static_assert(12 + WM_REQUEST_DATA_MAX == sizeof(struct wm_request),
               "wm_request is ABI");

#ifdef __cplusplus
}
#endif
#endif // SYS_GFXPROTO_H
