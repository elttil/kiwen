// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <buffer.h>
#include <string.h>

#define min(a, b) (((a) < (b)) ? (a) : (b))

void buffer_init(struct buffer *ctx, void *buffer, size_t size) {
  ctx->buf = buffer;
  ctx->size = size;
}

WARN_UNUSED err_t buffer_write(struct buffer *ctx, const void *buffer,
                               u64 count, u64 offset, size_t *out) {
  if (offset >= ctx->size) {
    ASSIGN_PTR(out, 0);
    return ERROR_WRITE_EXCEEDS_BOUNDS;
  }

  size_t left = ctx->size - offset;
  count = min(left, count);
  memcpy(((u8 *)ctx->buf) + offset, buffer, count);
  ASSIGN_PTR(out, count);
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t buffer_read(struct buffer *ctx, void *buffer, u64 count,
                              u64 offset, size_t *out) {
  if (offset >= ctx->size) {
    ASSIGN_PTR(out, 0);
    return ERROR_READ_EXCEEDS_BOUNDS;
  }

  size_t left = ctx->size - offset;
  count = min(left, count);
  memcpy(buffer, ((u8 *)ctx->buf) + offset, count);
  ASSIGN_PTR(out, count);
  return ERROR_SUCCESS;
}
