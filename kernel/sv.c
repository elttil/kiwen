// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#include "sv.h"
#include <kmalloc.h>
#include <string.h>

struct sv sv_init(const char *s, size_t length) {
  return (struct sv){.s = s, .length = length};
}

struct sv sv_split_delim(const struct sv input, struct sv *rest, char delim) {
  struct sv r = {
      .s = input.s,
  };
  for (size_t i = 0; i < input.length; i++) {
    if (delim == input.s[i]) {
      r.length = i;
      if (rest) {
        rest->s = input.s + i + 1;
        rest->length = input.length - (i + 1);
      }
      return r;
    }
  }

  if (rest) {
    rest->s = NULL;
    rest->length = 0;
  }
  return input;
}

int sv_isempty(struct sv s) {
  return (0 == s.length);
}

int sv_eq(struct sv a, struct sv b) {
  if (a.length != b.length) {
    return 0;
  }
  for (size_t i = 0; i < a.length; i++) {
    if (a.s[i] != b.s[i]) {
      return 0;
    }
  }
  return 1;
}

int sv_clone_from_err(struct object *alloc, struct sv s, struct sv *out) {
  struct sv new_sv;
  new_sv.length = s.length;
  char *new_string = kmalloc_from(alloc, s.length);
  if (!new_string) {
    return 0;
  }
  memcpy(new_string, s.s, s.length);
  new_sv.s = new_string;
  ASSIGN_PTR(out, new_sv);
  return 1;
}

void sv_array_free(struct sv *a, size_t count) {
  for (size_t i = 0; i < count; i++) {
    kfree(sv_buffer(a[i]));
  }
  kfree(a);
}
