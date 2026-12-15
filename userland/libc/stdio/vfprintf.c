// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "stdio/vfprintf.h"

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

struct spec {
  int flags;
  int width;
  int precision; // -1 when none was given
  enum length length;
  char conv;
};

// Lays out [sign/prefix][zeros][body] in a field of sp->width.
static void emit_field(FILE *f, const struct spec *sp, const char *prefix,
                       int zeros, const char *body, int body_length, int *rc) {
  int prefix_length = (int)strlen(prefix);
  int total = prefix_length + zeros + body_length;
  int fill = (sp->width > total) ? sp->width - total : 0;
  if (!(sp->flags & FLAG_LEFT) && !(sp->flags & FLAG_ZERO)) {
    pad(f, ' ', fill, rc);
  }
  emit(f, prefix, (size_t)prefix_length, rc);
  if (!(sp->flags & FLAG_LEFT) && (sp->flags & FLAG_ZERO)) {
    pad(f, '0', fill, rc);
  }
  pad(f, '0', zeros, rc);
  emit(f, body, (size_t)body_length, rc);
  if (sp->flags & FLAG_LEFT) {
    pad(f, ' ', fill, rc);
  }
}

static void format_integer(FILE *f, struct spec *sp, unsigned long long v,
                           bool negative, int *rc) {
  unsigned base = 10;
  const char *digits = "0123456789abcdef";
  switch (sp->conv) {
  case 'o':
    base = 8;
    break;
  case 'x':
  case 'p':
    base = 16;
    break;
  case 'X':
    base = 16;
    digits = "0123456789ABCDEF";
    break;
  }

  char buf[64];
  int i = (int)sizeof(buf);
  if (!(0 == v && 0 == sp->precision)) {
    do {
      buf[--i] = digits[v % base];
      v /= base;
    } while (0 != v);
  }
  int length = (int)sizeof(buf) - i;
  bool value_was_zero = (length == 0 || (length == 1 && '0' == buf[i]));

  int zeros = (sp->precision > length) ? sp->precision - length : 0;
  if ('o' == sp->conv && (sp->flags & FLAG_ALT) && 0 == zeros &&
      (0 == length || '0' != buf[i])) {
    zeros = 1;
  }
  if (sp->precision >= 0) {
    sp->flags &= ~FLAG_ZERO;
  }

  const char *prefix = "";
  if ('d' == sp->conv || 'i' == sp->conv) {
    prefix = negative                   ? "-"
             : (sp->flags & FLAG_PLUS)  ? "+"
             : (sp->flags & FLAG_SPACE) ? " "
                                        : "";
  } else if ('p' == sp->conv) {
    prefix = "0x";
  } else if ((sp->flags & FLAG_ALT) && !value_was_zero) {
    prefix = ('x' == sp->conv) ? "0x" : ('X' == sp->conv) ? "0X" : "";
  }
  emit_field(f, sp, prefix, zeros, buf + i, length, rc);
}

static void format_string(FILE *f, struct spec *sp, const char *s, int *rc) {
  if (!s) {
    s = "(NULL)";
  }
  // The precision bounds every read of `s`: "%.*s" prints a struct sv,
  // which has no NUL.
  int length = 0;
  while ((sp->precision < 0 || length < sp->precision) && s[length]) {
    length++;
  }
  sp->flags &= ~FLAG_ZERO;
  emit_field(f, sp, "", 0, s, length, rc);
}

static unsigned long long signed_arg(va_list *ap, enum length length,
                                     bool *negative) {
  long long v;
  switch (length) {
  case LEN_HH:
    v = (signed char)va_arg(*ap, int);
    break;
  case LEN_H:
    v = (short)va_arg(*ap, int);
    break;
  case LEN_L:
    v = va_arg(*ap, long);
    break;
  case LEN_LL:
  case LEN_BIG_L:
    v = va_arg(*ap, long long);
    break;
  case LEN_J:
    v = va_arg(*ap, intmax_t);
    break;
  case LEN_Z:
  case LEN_T:
    v = va_arg(*ap, ptrdiff_t);
    break;
  default:
    v = va_arg(*ap, int);
    break;
  }
  *negative = (v < 0);
  return *negative ? -(unsigned long long)v : (unsigned long long)v;
}

static unsigned long long unsigned_arg(va_list *ap, enum length length) {
  switch (length) {
  case LEN_HH:
    return (unsigned char)va_arg(*ap, unsigned int);
  case LEN_H:
    return (unsigned short)va_arg(*ap, unsigned int);
  case LEN_L:
    return va_arg(*ap, unsigned long);
  case LEN_LL:
  case LEN_BIG_L:
    return va_arg(*ap, unsigned long long);
  case LEN_J:
    return va_arg(*ap, uintmax_t);
  case LEN_Z:
  case LEN_T:
    return va_arg(*ap, size_t);
  default:
    return va_arg(*ap, unsigned int);
  }
}

static void store_count(va_list *ap, enum length length, int count) {
  switch (length) {
  case LEN_HH:
    *va_arg(*ap, signed char *) = (signed char)count;
    break;
  case LEN_H:
    *va_arg(*ap, short *) = (short)count;
    break;
  case LEN_L:
    *va_arg(*ap, long *) = count;
    break;
  case LEN_LL:
  case LEN_BIG_L:
    *va_arg(*ap, long long *) = count;
    break;
  case LEN_J:
    *va_arg(*ap, intmax_t *) = count;
    break;
  case LEN_Z:
  case LEN_T:
    *va_arg(*ap, ptrdiff_t *) = count;
    break;
  default:
    *va_arg(*ap, int *) = count;
    break;
  }
}

static int vfprintf_unlocked(FILE *f, const char *fmt, va_list ap_in) {
  va_list ap;
  va_copy(ap, ap_in);
  int rc = 0;
  const char *s = fmt;
  while (*s) {
    if ('%' != *s) {
      const char *start = s;
      while (*s && '%' != *s) {
        s++;
      }
      emit(f, start, (size_t)(s - start), &rc);
      continue;
    }
    const char *spec_start = s;
    s++;

    struct spec sp = {
        .flags = 0, .width = 0, .precision = -1, .length = LEN_NONE, .conv = 0};
    for (;; s++) {
      if ('-' == *s) {
        sp.flags |= FLAG_LEFT;
      } else if ('+' == *s) {
        sp.flags |= FLAG_PLUS;
      } else if (' ' == *s) {
        sp.flags |= FLAG_SPACE;
      } else if ('#' == *s) {
        sp.flags |= FLAG_ALT;
      } else if ('0' == *s) {
        sp.flags |= FLAG_ZERO;
      } else {
        break;
      }
    }
    if ('*' == *s) {
      sp.width = va_arg(ap, int);
      if (sp.width < 0) {
        sp.flags |= FLAG_LEFT;
        sp.width = -sp.width;
      }
      s++;
    } else {
      for (; *s >= '0' && *s <= '9'; s++) {
        sp.width = sp.width * 10 + (*s - '0');
      }
    }
    if ('.' == *s) {
      s++;
      sp.precision = 0;
      if ('*' == *s) {
        sp.precision = va_arg(ap, int);
        if (sp.precision < 0) {
          sp.precision = -1;
        }
        s++;
      } else {
        for (; *s >= '0' && *s <= '9'; s++) {
          sp.precision = sp.precision * 10 + (*s - '0');
        }
      }
    }
    switch (*s) {
    case 'h':
      sp.length = ('h' == s[1]) ? (s++, LEN_HH) : LEN_H;
      s++;
      break;
    case 'l':
      sp.length = ('l' == s[1]) ? (s++, LEN_LL) : LEN_L;
      s++;
      break;
    case 'q':
      sp.length = LEN_LL;
      s++;
      break;
    case 'j':
      sp.length = LEN_J;
      s++;
      break;
    case 'z':
      sp.length = LEN_Z;
      s++;
      break;
    case 't':
      sp.length = LEN_T;
      s++;
      break;
    case 'L':
      sp.length = LEN_BIG_L;
      s++;
      break;
    }
    if (sp.flags & FLAG_LEFT) {
      sp.flags &= ~FLAG_ZERO;
    }
    if (sp.flags & FLAG_PLUS) {
      sp.flags &= ~FLAG_SPACE;
    }

    sp.conv = *s;
    if ('\0' == sp.conv) {
      emit(f, spec_start, (size_t)(s - spec_start), &rc);
      break;
    }
    s++;

    switch (sp.conv) {
    case 'd':
    case 'i': {
      bool negative;
      unsigned long long v = signed_arg(&ap, sp.length, &negative);
      format_integer(f, &sp, v, negative, &rc);
      break;
    }
    case 'u':
    case 'o':
    case 'x':
    case 'X':
      format_integer(f, &sp, unsigned_arg(&ap, sp.length), false, &rc);
      break;
    case 'p':
      format_integer(f, &sp, (uintptr_t)va_arg(ap, void *), false, &rc);
      break;
    case 'f':
    case 'F':
    case 'e':
    case 'E':
    case 'g':
    case 'G':
    case 'a':
    case 'A': {
      long double x = (LEN_BIG_L == sp.length) ? va_arg(ap, long double)
                                               : va_arg(ap, double);
      __fmt_fp(f, x, sp.width, sp.precision, sp.flags, sp.conv, &rc);
      break;
    }
    case 's':
      format_string(f, &sp, va_arg(ap, const char *), &rc);
      break;
    case 'c': {
      char c = (char)va_arg(ap, int);
      sp.flags &= ~FLAG_ZERO;
      emit_field(f, &sp, "", 0, &c, 1, &rc);
      break;
    }
    case 'n':
      store_count(&ap, sp.length, rc);
      break;
    case '%':
      emit(f, "%", 1, &rc);
      break;
    default:
      // Unknown: printed as written rather than guessed at.
      emit(f, spec_start, (size_t)(s - spec_start), &rc);
      break;
    }
  }
  va_end(ap);
  // No flush: that is the stream's business, not this function's.
  return rc;
}

int vfprintf(FILE *f, const char *fmt, va_list ap_in) {
  // stderr is NULL in a process spawned without fd 2, and logmsg()/perror()
  // write there unconditionally.
  if (!f) {
    return 0;
  }
  flockfile(f);
  int rc = vfprintf_unlocked(f, fmt, ap_in);
  funlockfile(f);
  return rc;
}
