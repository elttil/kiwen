// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <fs_buffer.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <unistd.h>

err_t fs_buffer_open(struct fs_buffer *b, int connection, int allocator,
                     size_t length) {
  int shm;
  void *base;
  u64 handle;
  err_t e;
  TRY(sa_shm_create_from(allocator, length, &shm));
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, length, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, shm, 0, &base))) {
    goto err_fs_buffer_open_shm;
  }
  if (ERROR_SUCCESS != (e = fs_attach_once(connection, shm, length, &handle))) {
    goto err_fs_buffer_open_mapped;
  }
  b->connection = connection;
  b->shm = shm;
  b->handle = handle;
  b->base = base;
  b->length = length;
  return ERROR_SUCCESS;
err_fs_buffer_open_mapped:
  UNUSED(sa_munmap(base, length));
err_fs_buffer_open_shm:
  UNUSED(sa_close(shm));
  return e;
}

// What the server still maps goes when the connection does.
static void buffer_release(struct fs_buffer *b) {
  UNUSED(sa_munmap(b->base, b->length));
  UNUSED(sa_close(b->shm));
}

void fs_buffer_close(struct fs_buffer *b) {
  // A server that is gone has nothing left to detach.
  UNUSED(fs_detach_once(b->connection, b->handle));
  buffer_release(b);
}

int fs_buffer_take(struct fs_buffer *b) {
  UNUSED(fs_detach_once(b->connection, b->handle));
  UNUSED(sa_munmap(b->base, b->length));
  return b->shm;
}

// Where the piece after `done` bytes goes: the cursor has already moved by
// them, an explicit offset has not.
static u64 piece_offset(u64 offset, size_t done) {
  if (FS_OFFSET_CURSOR == offset) {
    return offset;
  }
  return offset + done;
}

err_t fs_buffer_read(struct fs_buffer *b, size_t at, size_t count, u64 offset,
                     size_t *out_n) {
  size_t done = 0;
  for (; done < count;) {
    size_t n;
    err_t e = fs_read_buf_once(b->connection, b->handle, at + done,
                               count - done, piece_offset(offset, done), &n);
    if (ERROR_SUCCESS != e) {
      *out_n = done;
      return e;
    }
    if (0 == n) {
      break;
    }
    done += n;
  }
  *out_n = done;
  return ERROR_SUCCESS;
}

err_t fs_buffer_write(struct fs_buffer *b, size_t at, size_t count, u64 offset,
                      size_t *out_n) {
  size_t done = 0;
  for (; done < count;) {
    size_t n;
    err_t e = fs_write_buf_once(b->connection, b->handle, at + done,
                                count - done, piece_offset(offset, done), &n);
    if (ERROR_SUCCESS != e) {
      *out_n = done;
      return e;
    }
    if (0 == n) {
      break;
    }
    done += n;
  }
  *out_n = done;
  return ERROR_SUCCESS;
}
