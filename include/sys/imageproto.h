// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_IMAGEPROTO_H
#define SYS_IMAGEPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <typedefs.h>

// Between a client and the imagedec it spawned.
//
// One request per message on the decoder's request channel, with
// IMAGE_REQUEST_ODS attached in this order. The decoder answers with one
// struct image_reply on the reply channel and closes all three.

#define IMAGE_REQUEST_REPLY 0 // writer end of this request's reply channel
#define IMAGE_REQUEST_FILE 1  // shm holding the encoded file
#define IMAGE_REQUEST_OUT 2   // shm the pixels are written into
#define IMAGE_REQUEST_ODS 3

struct image_request {
  u64 file_length;
  // The decoder maps at most this much of the out shm.
  u64 out_length;
  // Scaled down to fit, aspect kept; 0 leaves that axis unbounded.
  // Never scaled up.
  u32 max_width;
  u32 max_height;
};
_Static_assert(24 == sizeof(struct image_request), "image_request is ABI");

// The pixels are 0xAARRGGBB, `height` rows of `stride` bytes from offset
// 0 of the out shm.
struct image_reply {
  u32 status; // err_t
  u32 width;
  u32 height;
  u32 stride;
  u32 source_width;
  u32 source_height;
};
_Static_assert(24 == sizeof(struct image_reply), "image_reply is ABI");

#ifdef __cplusplus
}
#endif
#endif // SYS_IMAGEPROTO_H
