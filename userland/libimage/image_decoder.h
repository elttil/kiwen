// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef IMAGE_DECODER_H
#define IMAGE_DECODER_H
#include <error.h>
#include <stdbool.h>
#include <typedefs.h>

// The client side of imagedec.

struct image_decoder {
  int requests;
  int process;
};

// One request in flight. `reply` becomes readable when it is answered.
struct image_job {
  int reply;
  u64 out_length;
  u32 max_width;
  u32 max_height;
};

struct image_info {
  u32 width;
  u32 height;
  u32 stride; // bytes
  u32 source_width;
  u32 source_height;
};

// Decode in the decoder process itself instead of a fresh child per
// request, one request at a time.
#define IMAGE_DECODER_NO_FORK (1u << 0)

// The decoder runs on `allocator` for its whole life; the caller keeps its
// own od. `flags` is IMAGE_DECODER_* or 0.
err_t image_decoder_spawn(struct image_decoder *decoder, int allocator,
                          u32 flags);
// Waits for the decoder to exit.
void image_decoder_close(struct image_decoder *decoder);

// Pixels go into the first `out_length` bytes of `out_shm`, scaled down to
// fit max_width x max_height (0 is unbounded). Returns at once.
err_t image_decoder_submit(struct image_decoder *decoder, int file_shm,
                           u64 file_length, u32 max_width, u32 max_height,
                           int out_shm, u64 out_length, struct image_job *job);
// ERROR_READ_WOULD_BLOCK, unless `block`, while the reply has not arrived;
// anything else finishes the job. ERROR_IPC_CHANNEL_CLOSED means the
// decoder died.
err_t image_decoder_result(struct image_job *job, bool block,
                           struct image_info *out);
// Its result is never read; the decoder may still do the work.
void image_decoder_cancel(struct image_job *job);

// submit, then a blocking result.
err_t image_decoder_decode(struct image_decoder *decoder, int file_shm,
                           u64 file_length, u32 max_width, u32 max_height,
                           int out_shm, u64 out_length, struct image_info *out);

// A whole file as a shm, which is what a request carries.
err_t image_file_read(const char *path, int *out_shm, u64 *out_length);

#endif // IMAGE_DECODER_H
