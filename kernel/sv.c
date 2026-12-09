// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#include "sv.h"
#include <ctype.h>
// #include <stdlib.h>
#include <kmalloc.h>
#include <string.h>

struct sv sv_init(const char *s, size_t length) {
  return (struct sv){.s = s, .length = length};
}

size_t sv_to_cstring_buffer(struct sv s, char *buffer, size_t length) {
  if (0 == length || length - 1 < s.length) {
    return s.length;
  }
  memcpy(buffer, s.s, s.length);
  buffer[s.length] = '\0';
  return s.length;
}

struct sv sv_skip_chars(const struct sv input, const char *chars) {
  struct sv r = input;
  for (; r.length > 0;) {
    int found = 0;
    const char *p = chars;
    for (; *p; p++) {
      if (*p == r.s[0]) {
        r.s++;
        r.length--;
        found = 1;
        break;
      }
    }
    if (!found) {
      break;
    }
  }
  return r;
}

// TODO: Handle sign.
i64 sv_parse_number(struct sv input, struct sv *rest, int *got_num) {
  return (i64)sv_parse_unsigned_number(input, rest, got_num);
}

u64 sv_parse_unsigned_number(struct sv input, struct sv *rest, int *got_num) {
  if (got_num) {
    *got_num = 0;
  }
  u64 r = 0;
  size_t i = 0;
  for (; i < input.length; i++) {
    if (!isdigit(input.s[i])) {
      break;
    }
    r *= 10;
    r += (u64)(input.s[i] - '0');
  }
  if (i > 0) {
    if (got_num) {
      *got_num = 1;
    }
  }
  input.length -= i;
  input.s += i;
  if (rest) {
    *rest = input;
  }
  return r;
}

// FIXME: DOES NOT HANDLE SIGNED NUMBERS
long sv_parse_long(struct sv s, struct sv *rest, int *err) {
  *err = 1;
  long ret = 0;
  for (; !sv_isempty(s);) {
    char c = sv_peek(s);
    if (!isdigit(c)) {
      break;
    }

    ret *= 10;
    ret += c - '0';

    *err = 0;
    s = sv_next(s, NULL);
  }
  if (rest) {
    *rest = s;
  }
  return ret;
}

struct sv sv_split_function(const struct sv input, struct sv *rest,
                            int (*function)(int)) {
  struct sv r = {
      .s = input.s,
  };
  for (size_t i = 0; i < input.length; i++) {
    if (function(input.s[i])) {
      r.length = i;
      if (rest) {
        rest->s += i;
        rest->length -= i;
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

// struct sv sv_split_space(const struct sv input, struct sv *rest) {
//   return sv_split_function(input, rest, isspace);
// }

struct sv sv_end_split_delim(const struct sv input, struct sv *rest,
                             char delim) {
  if (0 == input.length) {
    if (rest) {
      rest->s = NULL;
      rest->length = 0;
    }
    return input;
  }
  for (size_t i = input.length - 1; i > 0; i--) {
    if (delim == input.s[i]) {
      struct sv r = {
          .s = (input.s + i),
          .length = input.length - i,
      };
      if (rest) {
        rest->s = input.s;
        rest->length = i;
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

struct sv sv_split_delim(const struct sv input, struct sv *rest, char delim) {
  struct sv r = {
      .s = input.s,
  };
  for (size_t i = 0; i < input.length; i++) {
    if (delim == input.s[i]) {
      r.length = i;
      if (rest) {
        rest->s += i + 1;
        rest->length -= (i + 1);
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

char sv_peek(struct sv s) {
  if (0 == s.length) {
    return '\0';
  }
  return s.s[0];
}

int sv_partial_eq(struct sv a, struct sv b) {
  if (a.length < b.length) {
    return 0;
  }
  for (size_t i = 0; i < b.length; i++) {
    if (a.s[i] != b.s[i]) {
      return 0;
    }
  }
  return 1;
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

struct sv sv_take(struct sv s, struct sv *rest, size_t n) {
  if (s.length < n) {
    if (rest) {
      rest->length = 0;
    }
    return s;
  }
  s.length = n;
  if (rest) {
    rest->length -= n;
    rest->s += n;
  }
  return s;
}

int sv_read(struct sv s, struct sv *rest, void *buf, size_t n) {
  if (s.length < n) {
    if (rest) {
      rest->length = 0;
    }
    return 0;
  }
  memcpy(buf, s.s, n);
  if (rest) {
    rest->length -= n;
    rest->s += n;
  }
  return 1;
}

struct sv sv_take_end(struct sv s, struct sv *rest, size_t n) {
  if (s.length < n) {
    if (rest) {
      rest->length = 0;
    }
    return s;
  }
  if (rest) {
    rest->length = s.length - n;
  }
  s.s += (s.length - n);
  s.length = n;
  return s;
}

struct sv sv_trim_left(struct sv s, size_t n) {
  if (s.length < n) {
    s.s += s.length;
    s.length = 0;
    return s;
  }
  s.s += n;
  s.length -= n;
  return s;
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

struct sv sv_split(const struct sv input, struct sv *rest, struct sv delim) {
  struct sv p = input;
  for (; !sv_isempty(p);) {
    if (sv_partial_eq(p, delim)) {
      p.s += delim.length;
      p.length -= delim.length;
      break;
    }
    p = sv_next(p, NULL);
  }
  if (rest) {
    *rest = p;
  }

  size_t n = input.length - p.length;
  return sv_take(input, NULL, n);
}

int sv_try_eat(struct sv input, struct sv *rest, struct sv b) {
  if (input.length < b.length) {
    return 0;
  }
  for (size_t i = 0; i < b.length; i++) {
    if (input.s[i] != b.s[i]) {
      return 0;
    }
  }
  input.s += b.length;
  input.length -= b.length;
  if (rest) {
    *rest = input;
  }
  return 1;
}

struct sv sv_next(struct sv s, char *c) {
  if (0 == s.length) {
    return s;
  }
  if (c) {
    *c = *s.s;
  }
  s.length--;
  s.s++;
  return s;
}
