// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#ifndef SV_H
#define SV_H
// #include "sb.h"
#include <math.h>
#include <stddef.h>
#include <string.h>
#include <typedefs.h>

#define SB_TO_SV(_sb)                                                          \
  (struct sv) {                                                                \
    .s = (_sb).string, .length = (_sb).length                                  \
  }

#define C_TO_SV(_c_string)                                                     \
  ((struct sv){.length = strlen(_c_string), .s = (_c_string)})

#define sv_buffer(a) ((a).s)
#define sv_length(a) ((a).length)

#define SV_FMT "%.*s"
#define SV_FMT_ARG(a) (int)sv_length(a), sv_buffer(a)

struct sv {
  const char *s;
  size_t length;
};

struct sv sv_init(const char *s, size_t length);
size_t sv_to_cstring_buffer(struct sv s, char *buffer, size_t length);
struct sv sv_split_delim(const struct sv input, struct sv *rest, char delim);
struct sv sv_end_split_delim(const struct sv input, struct sv *rest,
                             char delim);
// struct sv sv_split_space(const struct sv input, struct sv *rest);
struct sv sv_skip_chars(const struct sv input, const char *chars);
struct sv sv_split_function(const struct sv input, struct sv *rest,
                            int (*function)(int));
int sv_try_eat(struct sv input, struct sv *rest, struct sv b);
struct sv sv_take(struct sv s, struct sv *rest, size_t n);
struct sv sv_take_end(struct sv s, struct sv *rest, size_t n);
int sv_isempty(struct sv s);
char sv_peek(struct sv s);
int sv_eq(struct sv a, struct sv b);
int sv_partial_eq(struct sv a, struct sv b);
struct sv sv_trim_left(struct sv s, size_t n);
struct object;
int sv_clone_from_err(struct object *alloc, struct sv s, struct sv *out);
// Every sv in `a` must be an owned sv_clone_from_err() result; frees `a`
// too.
void sv_array_free(struct sv *a, size_t count);
i64 sv_parse_number(struct sv input, struct sv *rest, int *got_num);
u64 sv_parse_unsigned_number(struct sv input, struct sv *rest, int *got_num);
int sv_read(struct sv s, struct sv *rest, void *buf, size_t n);
struct sv sv_split(const struct sv input, struct sv *rest, struct sv delim);
struct sv sv_next(struct sv s, char *c);
// WARNING: DOES NOT HANDLE SIGNED NUMBERS
long sv_parse_long(struct sv s, struct sv *rest, int *err);
#endif
