// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#ifndef SV_H
#define SV_H
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <typedefs.h>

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
struct sv sv_split_delim(const struct sv input, struct sv *rest, char delim);
bool sv_isempty(struct sv s);
bool sv_eq(struct sv a, struct sv b);
struct object;
bool sv_clone_from(struct object *alloc, struct sv s, struct sv *out);
// Every sv in `a` must be an owned sv_clone_from() result; frees `a` too.
void sv_array_free(struct sv *a, size_t count);
#endif
