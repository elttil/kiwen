// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#ifndef SB_H
#define SB_H
#include <stdbool.h>
#include <stddef.h>
#include <typedefs.h>

struct sb {
  char *string;
  size_t length;
  size_t capacity;
};

void sb_init_buffer(struct sb *ctx, char *buffer, size_t size);
bool sb_append_char(struct sb *ctx, char c);
bool sb_append_buffer(struct sb *ctx, const char *buffer, size_t length);
#endif
