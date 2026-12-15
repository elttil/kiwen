// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// One character of lookahead is all a FILE can give back, so the scanner
// never needs more than that.
struct scan_source {
  FILE *stream;    // NULL for a string
  const char *s;   // the string, when stream is NULL
  size_t consumed; // characters taken so far, for %n
};

static int src_get(struct scan_source *src) {
  int c;
  if (src->stream) {
    c = fgetc(src->stream);
  } else {
    c = ('\0' == src->s[src->consumed]) ? EOF
                                        : (unsigned char)src->s[src->consumed];
  }
  if (EOF != c) {
    src->consumed++;
  }
  return c;
}

static void src_unget(struct scan_source *src, int c) {
  if (EOF == c) {
    return;
  }
  if (src->stream && EOF == ungetc(c, src->stream)) {
    return;
  }
  src->consumed--;
}

static void skip_space(struct scan_source *src) {
  int c;
  while (EOF != (c = src_get(src)) && isspace(c))
    ;
  src_unget(src, c);
}

static int digit_value(int c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'z') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'Z') {
    return c - 'A' + 10;
  }
  return 99;
}

enum length {
  LEN_HH,
  LEN_H,
  LEN_NONE,
  LEN_L,
  LEN_LL,
  LEN_J,
  LEN_Z,
  LEN_T,
  LEN_BIG_L
};

static void store_integer(void *p, enum length length, unsigned long long v) {
  switch (length) {
  case LEN_HH:
    *(char *)p = (char)v;
    break;
  case LEN_H:
    *(short *)p = (short)v;
    break;
  case LEN_NONE:
    *(int *)p = (int)v;
    break;
  case LEN_L:
    *(long *)p = (long)v;
    break;
  case LEN_LL:
  case LEN_BIG_L:
    *(long long *)p = (long long)v;
    break;
  case LEN_J:
    *(intmax_t *)p = (intmax_t)v;
    break;
  case LEN_Z:
    *(size_t *)p = (size_t)v;
    break;
  case LEN_T:
    *(ptrdiff_t *)p = (ptrdiff_t)v;
    break;
  }
}

// Returns false when not even one digit matched.
static bool scan_integer(struct scan_source *src, int base, size_t width,
                         unsigned long long *out) {
  bool negative = false;
  bool any = false;
  unsigned long long v = 0;
  int c = src_get(src);

  if (width > 0 && ('+' == c || '-' == c)) {
    negative = ('-' == c);
    width--;
    c = src_get(src);
  }
  if (width > 0 && '0' == c && (0 == base || 16 == base)) {
    width--;
    any = true;
    int next = (width > 0) ? src_get(src) : EOF;
    if ('x' == next || 'X' == next) {
      width--;
      base = 16;
      c = (width > 0) ? src_get(src) : EOF;
    } else {
      if (0 == base) {
        base = 8;
      }
      c = next;
    }
  }
  if (0 == base) {
    base = 10;
  }
  while (width > 0 && EOF != c && digit_value(c) < base) {
    v = v * (unsigned)base + (unsigned)digit_value(c);
    any = true;
    width--;
    c = (width > 0) ? src_get(src) : EOF;
  }
  src_unget(src, c);
  *out = negative ? -v : v;
  return any;
}

enum float_state {
  F_START,
  F_SIGN,
  F_ZERO,
  F_INT,
  F_POINT,
  F_FRAC,
  F_EXP,
  F_EXP_SIGN,
  F_EXP_DIGITS,
  F_HEX,
  F_HEX_INT,
  F_HEX_POINT,
  F_HEX_FRAC,
  F_INF,
  F_NAN,
  F_NAN_CHARS,
  F_DONE,
};

// Whether c extends a prefix of a strtold() subject sequence.
static bool float_accepts(enum float_state *state, size_t *word, int c) {
  int lower = tolower(c);
  enum float_state s = *state;
  switch (s) {
  case F_START:
  case F_SIGN:
    if (F_START == s && ('+' == c || '-' == c)) {
      *state = F_SIGN;
    } else if ('0' == c) {
      *state = F_ZERO;
    } else if (isdigit(c)) {
      *state = F_INT;
    } else if ('.' == c) {
      *state = F_POINT;
    } else if ('i' == lower) {
      *state = F_INF;
      *word = 1;
    } else if ('n' == lower) {
      *state = F_NAN;
      *word = 1;
    } else {
      return false;
    }
    return true;
  case F_ZERO:
  case F_INT:
  case F_POINT:
  case F_FRAC:
    if (isdigit(c)) {
      *state = (F_ZERO == s) ? F_INT : (F_POINT == s) ? F_FRAC : s;
    } else if (F_ZERO == s && 'x' == lower) {
      *state = F_HEX;
    } else if ((F_ZERO == s || F_INT == s) && '.' == c) {
      *state = F_FRAC;
    } else if (F_POINT != s && 'e' == lower) {
      *state = F_EXP;
    } else {
      return false;
    }
    return true;
  case F_HEX:
  case F_HEX_INT:
  case F_HEX_POINT:
  case F_HEX_FRAC:
    if (isxdigit(c)) {
      *state = (F_HEX == s || F_HEX_INT == s) ? F_HEX_INT : F_HEX_FRAC;
    } else if ((F_HEX == s || F_HEX_INT == s) && '.' == c) {
      *state = (F_HEX == s) ? F_HEX_POINT : F_HEX_FRAC;
    } else if ((F_HEX_INT == s || F_HEX_FRAC == s) && 'p' == lower) {
      *state = F_EXP;
    } else {
      return false;
    }
    return true;
  case F_EXP:
  case F_EXP_SIGN:
  case F_EXP_DIGITS:
    if (isdigit(c)) {
      *state = F_EXP_DIGITS;
    } else if (F_EXP == s && ('+' == c || '-' == c)) {
      *state = F_EXP_SIGN;
    } else {
      return false;
    }
    return true;
  case F_INF:
    if (*word < 8 && "infinity"[*word] == lower) {
      (*word)++;
      return true;
    }
    return false;
  case F_NAN:
    if (*word < 3 && "nan"[*word] == lower) {
      (*word)++;
      return true;
    }
    if (3 == *word && '(' == c) {
      *state = F_NAN_CHARS;
      return true;
    }
    return false;
  case F_NAN_CHARS:
    if (isalnum(c) || '_' == c) {
      return true;
    }
    if (')' == c) {
      *state = F_DONE;
      return true;
    }
    return false;
  case F_DONE:
    return false;
  }
  return false;
}

// Takes the longest prefix of a floating constant, converts it with the
// strto* of the destination type, and gives back what that did not use.
static bool scan_float(struct scan_source *src, size_t width,
                       enum length length, void *out) {
  char buf[128];
  size_t n = 0;
  enum float_state state = F_START;
  size_t word = 0;
  if (width > sizeof(buf) - 1) {
    width = sizeof(buf) - 1;
  }
  int c;
  while (n < width && EOF != (c = src_get(src))) {
    if (!float_accepts(&state, &word, c)) {
      src_unget(src, c);
      break;
    }
    buf[n++] = (char)c;
  }
  buf[n] = '\0';

  char *end;
  long double ld = 0;
  double d = 0;
  float f = 0;
  if (LEN_BIG_L == length) {
    ld = strtold(buf, &end);
  } else if (LEN_L == length) {
    d = strtod(buf, &end);
  } else {
    f = strtof(buf, &end);
  }
  if (end == buf) {
    return false;
  }
  while (n > (size_t)(end - buf)) {
    src_unget(src, (unsigned char)buf[--n]);
  }
  if (out) {
    if (LEN_BIG_L == length) {
      *(long double *)out = ld;
    } else if (LEN_L == length) {
      *(double *)out = d;
    } else {
      *(float *)out = f;
    }
  }
  return true;
}

static const char *parse_scanset(const char *f, bool set[256]) {
  bool invert = false;
  memset(set, 0, 256);
  if ('^' == *f) {
    invert = true;
    f++;
  }
  if (']' == *f) {
    set[(unsigned char)']'] = true;
    f++;
  }
  for (; *f && ']' != *f; f++) {
    if ('-' == f[1] && f[2] && ']' != f[2]) {
      for (int c = (unsigned char)f[0]; c <= (unsigned char)f[2]; c++) {
        set[c] = true;
      }
      f += 2;
    } else {
      set[(unsigned char)*f] = true;
    }
  }
  if (invert) {
    for (int i = 0; i < 256; i++) {
      set[i] = !set[i];
    }
  }
  return f;
}

static int scan(struct scan_source *src, const char *f, va_list ap) {
  int assigned = 0;
  bool converted_any = false;

  for (; *f; f++) {
    if (isspace((unsigned char)*f)) {
      skip_space(src);
      continue;
    }
    if ('%' != *f || '%' == f[1]) {
      if ('%' == *f) {
        f++;
        skip_space(src);
      }
      int c = src_get(src);
      if (c != (unsigned char)*f) {
        src_unget(src, c);
        return (EOF == c && !converted_any) ? EOF : assigned;
      }
      continue;
    }

    f++;
    bool suppress = false;
    if ('*' == *f) {
      suppress = true;
      f++;
    }
    size_t width = 0;
    for (; isdigit((unsigned char)*f); f++) {
      width = width * 10 + (size_t)(*f - '0');
    }
    enum length length = LEN_NONE;
    switch (*f) {
    case 'h':
      length = ('h' == f[1]) ? (f++, LEN_HH) : LEN_H;
      f++;
      break;
    case 'l':
      length = ('l' == f[1]) ? (f++, LEN_LL) : LEN_L;
      f++;
      break;
    case 'j':
      length = LEN_J;
      f++;
      break;
    case 'z':
      length = LEN_Z;
      f++;
      break;
    case 't':
      length = LEN_T;
      f++;
      break;
    case 'L':
      length = LEN_BIG_L;
      f++;
      break;
    }

    char conv = *f;
    if ('\0' == conv) {
      break;
    }
    if ('n' == conv) {
      if (!suppress) {
        store_integer(va_arg(ap, void *), length, src->consumed);
      }
      continue;
    }
    if ('c' != conv && '[' != conv) {
      skip_space(src);
    }

    int peek = src_get(src);
    if (EOF == peek) {
      return converted_any ? assigned : EOF;
    }
    src_unget(src, peek);

    switch (conv) {
    case 'd':
    case 'i':
    case 'u':
    case 'o':
    case 'x':
    case 'X':
    case 'p': {
      int base = ('d' == conv || 'u' == conv) ? 10
                 : ('i' == conv)              ? 0
                 : ('o' == conv)              ? 8
                                              : 16;
      unsigned long long v;
      if (!scan_integer(src, base, width ? width : SIZE_MAX, &v)) {
        return assigned;
      }
      if (!suppress) {
        if ('p' == conv) {
          *va_arg(ap, void **) = (void *)(uintptr_t)v;
        } else {
          store_integer(va_arg(ap, void *), length, v);
        }
        assigned++;
      }
      break;
    }
    case 'a':
    case 'A':
    case 'e':
    case 'E':
    case 'f':
    case 'F':
    case 'g':
    case 'G': {
      void *out = suppress ? NULL : va_arg(ap, void *);
      if (!scan_float(src, width ? width : SIZE_MAX, length, out)) {
        return assigned;
      }
      if (out) {
        assigned++;
      }
      break;
    }
    case 'c': {
      char *out = suppress ? NULL : va_arg(ap, char *);
      size_t n = width ? width : 1;
      for (size_t i = 0; i < n; i++) {
        int c = src_get(src);
        if (EOF == c) {
          return assigned;
        }
        if (out) {
          out[i] = (char)c;
        }
      }
      if (out) {
        assigned++;
      }
      break;
    }
    case 's':
    case '[': {
      bool set[256];
      if ('[' == conv) {
        f = parse_scanset(f + 1, set);
        if ('\0' == *f) {
          return assigned;
        }
      }
      char *out = suppress ? NULL : va_arg(ap, char *);
      size_t n = width ? width : SIZE_MAX;
      size_t i = 0;
      int c;
      while (i < n && EOF != (c = src_get(src))) {
        bool match = ('s' == conv) ? !isspace(c) : set[c];
        if (!match) {
          src_unget(src, c);
          break;
        }
        if (out) {
          out[i] = (char)c;
        }
        i++;
      }
      if (0 == i) {
        return assigned;
      }
      if (out) {
        out[i] = '\0';
        assigned++;
      }
      break;
    }
    default:
      return assigned;
    }
    converted_any = true;
  }
  return assigned;
}

int vfscanf(FILE *stream, const char *format, va_list ap) {
  struct scan_source src = {.stream = stream, .s = NULL, .consumed = 0};
  flockfile(stream);
  int rc = scan(&src, format, ap);
  funlockfile(stream);
  return rc;
}

int vsscanf(const char *s, const char *restrict format, va_list ap) {
  struct scan_source src = {.stream = NULL, .s = s, .consumed = 0};
  return scan(&src, format, ap);
}

int sscanf(const char *s, const char *restrict format, ...) {
  va_list ap;
  va_start(ap, format);
  int rc = vsscanf(s, format, ap);
  va_end(ap);
  return rc;
}
