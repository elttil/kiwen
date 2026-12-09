// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#include <sb.h>
#include <string.h>

void sb_init_buffer(struct sb *ctx, char *buffer, size_t size) {
  ctx->string = buffer;
  ctx->capacity = size;
  ctx->length = 0;
}

bool sb_append_char(struct sb *ctx, char c) {
  return sb_append_buffer(ctx, &c, 1);
}

bool sb_append_buffer(struct sb *ctx, const char *buffer, size_t length) {
  if (length > ctx->capacity - ctx->length) {
    return false;
  }
  memcpy(ctx->string + ctx->length, buffer, length);
  ctx->length += length;
  return true;
}
