// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#ifndef SB_H
#define SB_H
#include <error.h>
#include <stddef.h>
#include <sv.h>
#include <typedefs.h>

struct sb {
  char *string;
  size_t length;
  size_t capacity;
  size_t to_ignore;
  u8 prebuffer;
};

struct sv;

void sb_init(struct sb *ctx);
void sb_set_ignore(struct sb *ctx, size_t n);
int sb_init_capacity(struct sb *ctx, size_t starting_capacity);
int sb_clone(struct sb *ctx, const struct sb *orig);
void sb_init_buffer(struct sb *ctx, char *buffer, size_t size);
void sb_free(struct sb *ctx);
void sb_reset(struct sb *ctx);
int sb_isempty(const struct sb *ctx);
int sb_append_char(struct sb *ctx, char c);
int sb_delete_right(struct sb *ctx, size_t n);
int sb_append(struct sb *ctx, const char *s);
int sb_append_buffer(struct sb *ctx, const char *buffer, size_t length);
int sb_append_sv(struct sb *ctx, struct sv sv);
int sb_prepend_sv(struct sb *ctx, struct sv sv);
int sb_prepend_buffer(struct sb *ctx, const char *buffer, size_t length);
WARN_UNUSED err_t sb_read(struct sb *ctx, void *buffer, size_t length,
                          size_t offset, size_t *rc);
WARN_UNUSED err_t sb_write(struct sb *ctx, const void *buffer, size_t length,
                           size_t offset, size_t *rc);
#endif
