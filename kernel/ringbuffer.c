// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <kmalloc.h>
#include <math.h>
#include <object.h>
#include <ringbuffer.h>
#include <string.h>

bool ringbuffer_init(struct ringbuffer *rb, u32 buffer_size) {
  rb->buffer_size = 0;
  rb->read_ptr = 0;
  rb->write_ptr = 0;
  rb->buffer = kmalloc_from(&kernel_allocator, buffer_size);
  if (!rb->buffer) {
    return false;
  }
  rb->buffer_size = buffer_size;
  return true;
}

u32 ringbuffer_used(const struct ringbuffer *rb) {
  if (rb->write_ptr < rb->read_ptr) {
    u32 c = rb->buffer_size - rb->read_ptr;
    c += rb->write_ptr;
    return c;
  }
  return rb->write_ptr - rb->read_ptr;
}

u32 ringbuffer_capacity(const struct ringbuffer *rb) {
  return rb->buffer_size - 1;
}

u32 ringbuffer_unused(const struct ringbuffer *rb) {
  return ringbuffer_capacity(rb) - ringbuffer_used(rb);
}

u32 ringbuffer_write(struct ringbuffer *rb, const u8 *buffer, u32 len) {
  const u32 orig_len = len;
  for (; len > 0;) {
    u32 buffer_left;
    if (rb->write_ptr >= rb->read_ptr) {
      buffer_left = rb->buffer_size - rb->write_ptr;
      if (0 == rb->read_ptr && buffer_left > 0) {
        buffer_left--;
      }
    } else {
      buffer_left = (rb->read_ptr - rb->write_ptr - 1);
    }

    if (0 == buffer_left) {
      break;
    }

    u32 write_len = min(len, buffer_left);
    write_len = min(write_len, rb->buffer_size - rb->write_ptr);
    memcpy(rb->buffer + rb->write_ptr, buffer, write_len);
    buffer += write_len;
    len -= write_len;
    rb->write_ptr = (rb->write_ptr + write_len) % rb->buffer_size;
  }
  return orig_len - len;
}

WARN_UNUSED err_t ringbuffer_wrapped_write(struct ringbuffer *rb,
                                           const u8 *buffer, u32 len,
                                           size_t *rc) {
  size_t r = ringbuffer_write(rb, buffer, len);
  ASSIGN_PTR(rc, r);
  if (0 == r && len != 0) {
    return ERROR_WRITE_WOULD_BLOCK;
  }
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t ringbuffer_wrapped_read(struct ringbuffer *rb, u8 *buffer,
                                          u32 len, size_t *rc) {
  size_t r = ringbuffer_read(rb, buffer, len);
  ASSIGN_PTR(rc, r);
  if (0 == r && len != 0) {
    return ERROR_READ_WOULD_BLOCK;
  }
  return ERROR_SUCCESS;
}

u32 ringbuffer_read(struct ringbuffer *rb, u8 *buffer, u32 len) {
  const u32 orig_len = len;
  for (; len > 0;) {
    if (rb->read_ptr == rb->write_ptr) {
      break;
    }
    u32 read_len;
    if (rb->read_ptr >= rb->write_ptr) {
      read_len = rb->buffer_size - rb->read_ptr;
    } else {
      read_len = rb->write_ptr - rb->read_ptr;
    }
    read_len = min(len, read_len);

    if (buffer) {
      memcpy(buffer, rb->buffer + rb->read_ptr, read_len);
      buffer += read_len;
    }
    len -= read_len;
    rb->read_ptr = (rb->read_ptr + read_len) % rb->buffer_size;
  }
  return orig_len - len;
}

int ringbuffer_isempty(const struct ringbuffer *rb) {
  return (rb->write_ptr == rb->read_ptr);
}

void ringbuffer_free(struct ringbuffer *rb) {
  kfree(rb->buffer);
  rb->buffer = NULL;
  rb->buffer_size = 0;
  rb->write_ptr = 0;
  rb->read_ptr = 0;
}

#ifdef KERNEL_TEST
void ringbuffer_test(void) {
  char buffer[4096];
  struct ringbuffer rb;
  sa_assert_check(ringbuffer_init(&rb, 6));
  sa_assert_check(2 == ringbuffer_write(&rb, "ab", 2));
  sa_assert_check(2 == ringbuffer_write(&rb, "cd", 2));
  sa_assert_check(1 == ringbuffer_write(&rb, "ef", 2));
  sa_assert_check(0 == ringbuffer_write(&rb, "gh", 2));
  sa_assert_check(2 == ringbuffer_read(&rb, buffer, 2));
  sa_assert_check(0 == memcmp(buffer, "ab", 2));
  sa_assert_check(2 == ringbuffer_read(&rb, buffer, 2));
  sa_assert_check(0 == memcmp(buffer, "cd", 2));
  sa_assert_check(1 == ringbuffer_read(&rb, buffer, 2));
  sa_assert_check(0 == memcmp(buffer, "e", 1));
  sa_assert_check(0 == ringbuffer_read(&rb, buffer, 2));
  ringbuffer_free(&rb);
}
#endif // KERNEL_TEST
