// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/idt.h>
#include <arch/amd64/smp.h>
#include <drivers/serial.h>
#include <error.h>
#include <kprintf.h>
#include <lock.h>
#include <log.h>
#include <panic.h>
#include <sb.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <typedefs.h>

struct print_context {
  void *data;
  void (*write)(struct print_context *, const char *, int);
};

#define WRITE(s, l, r)                                                         \
  {                                                                            \
    ctx->write(ctx, s, l);                                                     \
    *(int *)(r) += l;                                                          \
  }

static int print_unum(struct print_context *ctx, unsigned long long n,
                      unsigned int base, const char *char_set, int prefix,
                      int zero_padding, int right_padding) {
  int c = 0;
  char str[32];
  int i = 0;

  if (0 == n) {
    str[i] = char_set[0];
    i++;
  } else {
    for (; n != 0 && i < 32; i++, n /= base) {
      str[i] = char_set[(n % base)];
    }
  }

  char t = (zero_padding) ? '0' : ' ';
  int orig_i = i;

  if (!right_padding) {
    for (; prefix - orig_i > 0; prefix--) {
      WRITE(&t, 1, &c);
    }
  }

  for (i--; i >= 0; i--) {
    WRITE(&(str[i]), 1, &c);
  }

  if (right_padding) {
    for (; prefix - orig_i > 0; prefix--) {
      WRITE(&t, 1, &c);
    }
  }
  return c;
}

static int print_num(struct print_context *ctx, long long n, int base,
                     const char *char_set, int prefix, int zero_padding,
                     int right_padding) {
  int c = 0;
  char str[32];
  int i = 0;

  int is_signed = 0;
  unsigned long long magnitude = (unsigned long long)n;
  if (n < 0) {
    is_signed = 1;
    magnitude = -magnitude;
  }

  if (0 == magnitude) {
    str[i] = char_set[0];
    i++;
  } else {
    for (; magnitude != 0 && i < 32; i++, magnitude /= (unsigned)base) {
      str[i] = char_set[(magnitude % (unsigned)base)];
    }
  }

  if (is_signed) {
    str[i] = '-';
    i++;
  }

  char t = (zero_padding) ? '0' : ' ';
  int orig_i = i;

  if (!right_padding) {
    for (; prefix - orig_i > 0; prefix--) {
      WRITE(&t, 1, &c);
    }
  }

  for (i--; i >= 0; i--) {
    WRITE(&(str[i]), 1, &c);
  }

  if (right_padding) {
    for (; prefix - orig_i > 0; prefix--) {
      WRITE(&t, 1, &c);
    }
  }
  return c;
}

static int print_int(struct print_context *ctx, long long n, int prefix,
                     int zero_padding, int right_padding) {
  return print_num(ctx, n, 10, "0123456789", prefix, zero_padding,
                   right_padding);
}

static int print_uint(struct print_context *ctx, unsigned long long n,
                      int prefix, int zero_padding, int right_padding) {
  return print_unum(ctx, n, 10, "0123456789", prefix, zero_padding,
                    right_padding);
}

static int print_uhex(struct print_context *ctx, unsigned long long n,
                      int prefix, int zero_padding, int right_padding) {
  return print_unum(ctx, n, 16, "0123456789abcdef", prefix, zero_padding,
                    right_padding);
}

static int print_octal(struct print_context *ctx, unsigned long long n,
                       int prefix, int zero_padding, int right_padding) {
  return print_unum(ctx, n, 8, "012345678", prefix, zero_padding,
                    right_padding);
}

static int print_string(struct print_context *ctx, const char *s, int *rc,
                        int prefix, int right_padding, int precision) {
  // A precision bounds every read of `s`, not just the write: "%.*s" is
  // SV_FMT, and a struct sv's buffer is a length and a pointer with no NUL
  // anywhere - strlen() on one walks off the end of the allocation.
  int l = 0;
  for (; (-1 == precision || l < precision) && s[l]; l++) {
  }
  char t = ' ';
  int c = 0;
  if (!right_padding) {
    if (prefix) {
      sa_assert_check(-1 == precision); // FIXME: Is this correct?
    }
    for (; prefix - l > 0; prefix--) {
      WRITE(&t, 1, &c);
    }
  }
  for (int i = 0; i < l; i++, (*rc)++) {
    int r = 0;
    WRITE(&s[i], 1, &r);
  }
  if (right_padding) {
    sa_assert_check(-1 == precision); // FIXME: Is this correct?
    for (; prefix - l > 0; prefix--) {
      WRITE(&t, 1, &c);
    }
  }
  (*rc) += c;
  return 0;
}

static int parse_precision(const char **fmt) {
  const char *s = *fmt;
  int rc = 0;
  for (int i = 0;; i++, s++) {
    if ('\0' == *s) {
      break;
    }
    const char c = *s;
    if ('*' == c) {
      sa_assert_check(i == 0);
      return -1;
    } else if (!(c >= '0' && c <= '9')) {
      s--;
      break;
    }
    rc *= 10;
    rc += c - '0';
  }
  *fmt = s;
  return rc;
}

static int vkcprintf(struct print_context *ctx, const char *fmt, va_list ap) {
  int rc = 0;
  const char *s = fmt;
  int prefix = 0;

  int long_level = 0;

  int zero_padding = 0;
  int right_padding = 0;

  int cont = 0;
  int precision = -1;
  for (; *s; s++) {
    if (!cont && '%' != *s) {
      WRITE(s, 1, &rc);
      continue;
    }
    if (!cont) {
      cont = 1;
      continue;
    }

    if ('\0' == *s) {
      break;
    }

    switch (*s) {
    case '.':
      s++;
      sa_assert_check('\0' != *s);
      precision = parse_precision(&s);
      sa_assert_check('\0' != *s);
      if (-1 == precision) {
        precision = va_arg(ap, int);
      }
      cont = 1;
      break;
    case '0':
      prefix *= 10;
      if (0 == prefix) {
        zero_padding = 1;
      }
      cont = 1;
      break;
    case '-':
      sa_assert_check(0 == prefix);
      right_padding = 1;
      cont = 1;
      break;
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9':
      prefix *= 10;
      prefix += (*s) - '0';
      cont = 1;
      break;
    case 'l':
      long_level++;
      sa_assert_check(long_level <= 2);
      break;
    case 'i':
    case 'd':
      if (-1 != precision) {
        zero_padding = 1;
        prefix = precision;
        right_padding = 0;
      }
      if (2 == long_level) {
        rc += print_int(ctx, va_arg(ap, long long), prefix, zero_padding,
                        right_padding);
      } else if (1 == long_level) {
        rc += print_int(ctx, va_arg(ap, long long), prefix, zero_padding,
                        right_padding);
      } else {
        rc += print_int(ctx, va_arg(ap, int), prefix, zero_padding,
                        right_padding);
      }
      long_level = 0;
      cont = 0;
      break;
    case 'u':
      sa_assert_todo(-1 == precision);
      if (2 == long_level) {
        rc += print_uint(ctx, va_arg(ap, unsigned long long), prefix,
                         zero_padding, right_padding);
      } else if (1 == long_level) {
        rc += print_uint(ctx, va_arg(ap, unsigned long long), prefix,
                         zero_padding, right_padding);
      } else {
        rc += print_uint(ctx, va_arg(ap, unsigned int), prefix, zero_padding,
                         right_padding);
      }
      long_level = 0;
      cont = 0;
      break;
    case 's': {
      sa_assert_todo(!zero_padding);
      char *a = va_arg(ap, char *);
      if (!a) {
        if (-1 == print_string(ctx, "(NULL)", &rc, prefix, right_padding,
                               precision)) {
          return -1;
        }
        cont = 0;
        break;
      }
      if (-1 == print_string(ctx, a, &rc, prefix, right_padding, precision)) {
        return -1;
      }
      cont = 0;
      break;
    }
    case 'p': // TODO: Print this out in a nicer way
      sa_assert_todo(-1 == precision);
      rc += print_uhex(ctx, (vaddr_t)va_arg(ap, void *), prefix, zero_padding,
                       right_padding);
      cont = 0;
      break;
    case 'x':
      sa_assert_todo(-1 == precision);
      if (0 != long_level) {
        rc += print_uhex(ctx, va_arg(ap, unsigned long long), prefix,
                         zero_padding, right_padding);
      } else {
        rc += print_uhex(ctx, va_arg(ap, unsigned int), prefix, zero_padding,
                         right_padding);
      }
      cont = 0;
      break;
    case 'o':
      sa_assert_todo(-1 == precision);
      if (0 != long_level) {
        rc += print_octal(ctx, va_arg(ap, unsigned long long), prefix,
                          zero_padding, right_padding);
      } else {
        rc += print_octal(ctx, va_arg(ap, const u32), prefix, zero_padding,
                          right_padding);
      }
      cont = 0;
      break;
    case '%': {
      WRITE("%", 1, &rc);
      cont = 0;
      break;
    }
    case 'c': {
      char c = (char)va_arg(ap, const int);
      WRITE(&c, 1, &rc);
      cont = 0;
      break;
    }
    default:
      kprintf("got %c but that is not supported by printf\n", *s);
      sa_assert_todo(0);
      break;
    }
    if (!cont) {
      prefix = 0;
      zero_padding = right_padding = 0;
      precision = -1;
      long_level = 0;
    }
  }
  return rc;
}

#define KPRINTF_CHUNK 256

struct kprintf_chunk {
  char data[KPRINTF_CHUNK];
  int length;
};

static void chunk_write(struct print_context *ctx, const char *s, int l) {
  struct kprintf_chunk *chunk = ctx->data;
  while (l > 0) {
    if (KPRINTF_CHUNK == chunk->length) {
      log_print(chunk->data, (size_t)chunk->length);
      chunk->length = 0;
    }
    int n = KPRINTF_CHUNK - chunk->length;
    if (n > l) {
      n = l;
    }
    memcpy(chunk->data + chunk->length, s, (size_t)n);
    chunk->length += n;
    s += n;
    l -= n;
  }
}

// For panic_begin() only, once the core-stop has settled and this is the
// only core still running, so nobody is left to take the lock back.
void kprintf_panic_force_unlock(void) {
  serial_panic_force_unlock();
}

int vkprintf_line(const char *prefix, const char *format, va_list ap) {
  struct kprintf_chunk chunk = {.length = 0};
  struct print_context ctx = {.data = &chunk, .write = chunk_write};
  if (prefix) {
    chunk_write(&ctx, prefix, (int)strlen(prefix));
  }
  int rc = vkcprintf(&ctx, format, ap);
  if (prefix) {
    chunk_write(&ctx, "\n", 1);
  }
  log_print(chunk.data, (size_t)chunk.length);
  // No other core is left to send it.
  if (panic_in_progress()) {
    serial_flush();
  } else {
    serial_kick();
  }
  return rc;
}

int vkprintf(const char *format, va_list ap) {
  return vkprintf_line(NULL, format, ap);
}

int kprintf(const char *format, ...) {
  va_list list;
  va_start(list, format);
  int rc = vkprintf(format, list);
  va_end(list);
  return rc;
}

static void sb_kprintf_write(struct print_context *_ctx, const char *s, int l) {
  struct sb *ctx = (struct sb *)_ctx->data;
  sa_assert_check(ctx);
  sb_append_buffer(ctx, s, (size_t)l);
}

int vksbprintf(struct sb *ctx, const char *format, va_list ap) {
  struct print_context context;

  context.data = ctx;
  context.write = sb_kprintf_write;

  return vkcprintf(&context, format, ap);
}

int ksbprintf(struct sb *ctx, const char *format, ...) {
  va_list list;
  va_start(list, format);
  int rc = vksbprintf(ctx, format, list);
  va_end(list);
  return rc;
}
