// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_DISPLAYPROTO_H
#define SYS_DISPLAYPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <typedefs.h>

// The protocol between a display driver (fbd, i915d, virtio_gpud) and the
// compositor that draws on its screen. The driver reads requests from
// "/ipc/display". Only one compositor talks to it.
//
// Every request is one struct display_request sent with ipc_call(): the reply
// channel's writer is the only od attached. Each request is answered with
// one struct display_reply on it, except DISPLAY_REQ_LISTEN.

// Answered with display_reply.info.
#define DISPLAY_REQ_INFO 0

// Not answered. The driver keeps the reply channel and sends a struct
// display_event on it whenever the screen changes.
#define DISPLAY_REQ_LISTEN 1

// Creates a buffer the size of the screen. Answered with
// display_reply.buffer and the buffer's od attached, or ERROR_NO_MEMORY when
// the driver has no room for another.
#define DISPLAY_REQ_GET_BUFFER 2

// Shows a buffer, display_request.present. Answered once the buffer shown
// before it may be drawn into again. Refused while an earlier present is
// still unanswered.
#define DISPLAY_REQ_PRESENT 3

// Shows the pointer, display_request.cursor. Refused with
// ERROR_OPERATION_NOT_SUPPORTED by a driver without DISPLAY_INFO_CURSOR.
#define DISPLAY_REQ_CURSOR 4

// Frees the buffer display_request.destroy names; the compositor has
// unmapped it. Refused for the buffer shown, and while a present is
// unanswered, for the buffer shown before it.
#define DISPLAY_REQ_DESTROY_BUFFER 5

// Pixels from (x0, y0) up to but not including (x1, y1). Empty when
// x0 >= x1 or y0 >= y1; otherwise wholly inside the screen.
struct display_damage {
  i32 x0, y0, x1, y1;
};
_Static_assert(16 == sizeof(struct display_damage), "display_damage is ABI");

struct display_present {
  // display_reply.buffer.index of the buffer to show.
  u32 index;
  // Where it differs from the buffer shown by the previous present. The
  // driver ignores it on the first present and takes the whole screen.
  struct display_damage damage;
};
_Static_assert(20 == sizeof(struct display_present), "display_present is ABI");

struct display_cursor {
  // The pointer's centre.
  i32 x, y;
  u32 colour; // 0xAARRGGBB
  u32 size;   // a size x size square
};
_Static_assert(16 == sizeof(struct display_cursor), "display_cursor is ABI");

struct display_destroy {
  // display_reply.buffer.index of the buffer to free.
  u32 index;
};
_Static_assert(4 == sizeof(struct display_destroy), "display_destroy is ABI");

struct display_request {
  u32 type; // DISPLAY_REQ_*
  union {
    struct display_present present;
    struct display_cursor cursor;
    struct display_destroy destroy;
  };
};
_Static_assert(24 == sizeof(struct display_request), "display_request is ABI");

// The driver draws the pointer over whatever it shows, from DISPLAY_REQ_CURSOR,
// so the compositor can leave it out of its frames.
#define DISPLAY_INFO_CURSOR (1u << 0)

struct display_info {
  // The size of the screen.
  u32 width;
  u32 height;
  u32 flags; // DISPLAY_INFO_*
};

// The od is mapped shared, `size` bytes from offset 0. The pixels are
// 0xXXRRGGBB, `height` rows of `pitch` bytes from the start.
struct display_buffer {
  u32 index;
  u32 pitch;
  u64 size;
};

struct display_reply {
  u32 status; // err_t
  union {
    struct display_info info;
    struct display_buffer buffer;
  };
};
_Static_assert(24 == sizeof(struct display_reply), "display_reply is ABI");

// The screen is now `width` x `height`. Every buffer handed out so far is
// no longer shown or presentable.
#define DISPLAY_EVENT_MODE 0

struct display_event {
  u32 type; // DISPLAY_EVENT_*
  u32 width;
  u32 height;
};
_Static_assert(12 == sizeof(struct display_event), "display_event is ABI");

#ifdef __cplusplus
}
#endif
#endif // SYS_DISPLAYPROTO_H
