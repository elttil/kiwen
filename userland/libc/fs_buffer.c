// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <fs_buffer.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <unistd.h>

#include <lock.h>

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

err_t fs_buffer_read_async(struct fs_buffer *b, size_t at, size_t count,
                           u64 offset, struct fs_buffer_request *out) {
  TRY(fs_read_buf_async(b->connection, b->handle, at, count, offset,
                        &out->reply_od));
  out->count = count;
  return ERROR_SUCCESS;
}

err_t fs_buffer_write_async(struct fs_buffer *b, size_t at, size_t count,
                            u64 offset, struct fs_buffer_request *out) {
  TRY(fs_write_buf_async(b->connection, b->handle, at, count, offset,
                         &out->reply_od));
  out->count = count;
  return ERROR_SUCCESS;
}

err_t fs_buffer_readv_async(struct fs_buffer *b,
                            const struct fs_buf_range *ranges, size_t n,
                            u64 offset, struct fs_buffer_request *out) {
  size_t count = 0;
  for (size_t i = 0; i < n; i++) {
    count += ranges[i].length;
  }
  if (1 == n) {
    return fs_buffer_read_async(b, ranges[0].buffer_offset, ranges[0].length,
                                offset, out);
  }
  TRY(fs_read_bufv_async(b->connection, b->handle, ranges, n, offset,
                         &out->reply_od));
  out->count = count;
  return ERROR_SUCCESS;
}

err_t fs_buffer_writev_async(struct fs_buffer *b,
                             const struct fs_buf_range *ranges, size_t n,
                             u64 offset, struct fs_buffer_request *out) {
  size_t count = 0;
  for (size_t i = 0; i < n; i++) {
    count += ranges[i].length;
  }
  if (1 == n) {
    return fs_buffer_write_async(b, ranges[0].buffer_offset, ranges[0].length,
                                 offset, out);
  }
  TRY(fs_write_bufv_async(b->connection, b->handle, ranges, n, offset,
                          &out->reply_od));
  out->count = count;
  return ERROR_SUCCESS;
}

err_t fs_buffer_result(struct fs_buffer_request *q, size_t *out_n) {
  size_t n;
  TRY(fs_buf_result(q->reply_od, &n));
  // More than was asked for: nothing this server says can be relied on.
  if (n > q->count) {
    return ERROR_GENERIC_TODO;
  }
  *out_n = n;
  return ERROR_SUCCESS;
}

// --- An fd whose read() and write() go through a buffer of libc's own. ---

// One buffer per fd: reads land in its first `read_length` bytes, writes
// leave from the `write_length` bytes after them. A lock per half, so a
// thread parked in read() does not keep another out of write().
struct fs_buffer_fd {
  int fd;
  struct fs_buffer buffer;
  size_t read_length;
  size_t write_length;
  // A read of one is asked again for what a reply falls short of. Anything
  // else would park for bytes that may never come.
  bool regular;
  volatile int read_lock;
  volatile int write_lock;
  struct fs_buffer_fd *next;
};

static struct fs_buffer_fd *fds;
static volatile int fds_lock;

static struct fs_buffer_fd *find_fd(int fd) {
  for (struct fs_buffer_fd *f = fds; f; f = f->next) {
    if (fd == f->fd) {
      return f;
    }
  }
  return NULL;
}

static struct fs_buffer_fd *unlink_fd(int fd) {
  for (struct fs_buffer_fd **p = &fds; *p; p = &(*p)->next) {
    if (fd == (*p)->fd) {
      struct fs_buffer_fd *found = *p;
      *p = found->next;
      return found;
    }
  }
  return NULL;
}

static struct fs_buffer_fd *lookup(int fd) {
  // Nearly every process has none, and every read() and close() asks.
  if (!__atomic_load_n(&fds, __ATOMIC_ACQUIRE)) {
    return NULL;
  }
  __lock(&fds_lock);
  struct fs_buffer_fd *f = find_fd(fd);
  __unlock(&fds_lock);
  return f;
}

err_t fs_buffer_use(int fd, int allocator, size_t read_length,
                    size_t write_length) {
  size_t length;
  struct stat st;
  err_t e;
  if (__builtin_add_overflow(read_length, write_length, &length)) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (0 == length) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct fs_buffer_fd *f = malloc(sizeof(*f));
  if (!f) {
    return ERROR_NO_MEMORY;
  }
  if (ERROR_SUCCESS !=
      (e = fs_buffer_open(&f->buffer, fd, allocator, length))) {
    free(f);
    return e;
  }
  f->fd = fd;
  f->read_length = read_length;
  f->write_length = write_length;
  f->regular = false;
  if (ERROR_SUCCESS == fs_stat_once(fd, &st)) {
    f->regular = S_ISREG(st.st_mode);
  }
  f->read_lock = 0;
  f->write_lock = 0;

  __lock(&fds_lock);
  if (find_fd(fd)) {
    __unlock(&fds_lock);
    fs_buffer_close(&f->buffer);
    free(f);
    return ERROR_INVALID_ARGUMENT;
  }
  f->next = fds;
  __atomic_store_n(&fds, f, __ATOMIC_RELEASE);
  __unlock(&fds_lock);
  return ERROR_SUCCESS;
}

// read() and pread() through fd's buffer, with their return value in
// *out_n and errno set as theirs is. False if `fd` reads through none.
bool __fs_buffer_read(int fd, void *buf, size_t count, u64 offset,
                      ssize_t *out_n) {
  struct fs_buffer_fd *f = lookup(fd);
  if (!f) {
    return false;
  }
  if (0 == f->read_length) {
    return false;
  }
  u8 *to = buf;
  size_t total = 0;
  for (; total < count;) {
    size_t chunk = count - total;
    if (chunk > f->read_length) {
      chunk = f->read_length;
    }
    size_t n = 0;
    __lock(&f->read_lock);
    err_t e = fs_read_buf_once(fd, f->buffer.handle, 0, chunk,
                               piece_offset(offset, total), &n);
    if (ERROR_SUCCESS == e) {
      memcpy(to + total, f->buffer.base, n);
    }
    __unlock(&f->read_lock);

    // POSIX read() reports a closed pipe or socket as end of file.
    if (ERROR_IPC_CHANNEL_CLOSED == e && FS_OFFSET_CURSOR == offset) {
      break;
    }
    if (ERROR_SUCCESS != e) {
      if (0 == total) {
        errno = error_to_errno(e);
        *out_n = -1;
        return true;
      }
      break;
    }
    total += n;
    if (0 == n) {
      break;
    }
    if (!f->regular) {
      break;
    }
  }
  *out_n = (ssize_t)total;
  return true;
}

// write() and pwrite(), as __fs_buffer_read() is read() and pread().
bool __fs_buffer_write(int fd, const void *buf, size_t count, u64 offset,
                       ssize_t *out_n) {
  struct fs_buffer_fd *f = lookup(fd);
  if (!f) {
    return false;
  }
  if (0 == f->write_length) {
    return false;
  }
  const u8 *from = buf;
  size_t total = 0;
  for (; total < count;) {
    size_t chunk = count - total;
    if (chunk > f->write_length) {
      chunk = f->write_length;
    }
    size_t n = 0;
    __lock(&f->write_lock);
    memcpy(f->buffer.base + f->read_length, from + total, chunk);
    err_t e = fs_write_buf_once(fd, f->buffer.handle, f->read_length, chunk,
                                piece_offset(offset, total), &n);
    __unlock(&f->write_lock);

    if (ERROR_SUCCESS != e) {
      if (0 == total) {
        errno = error_to_errno(e);
        *out_n = -1;
        return true;
      }
      break;
    }
    total += n;
    if (0 == n) {
      break;
    }
  }
  *out_n = (ssize_t)total;
  return true;
}

// Before `od` closes: the detach needs the connection, and the number can be
// handed out again the moment it is closed.
void __fs_buffer_forget(int od) {
  if (!__atomic_load_n(&fds, __ATOMIC_ACQUIRE)) {
    return;
  }
  __lock(&fds_lock);
  struct fs_buffer_fd *f = unlink_fd(od);
  __unlock(&fds_lock);
  if (!f) {
    return;
  }
  fs_buffer_close(&f->buffer);
  free(f);
}

void __fs_buffer_forget_all(void) {
  __lock(&fds_lock);
  struct fs_buffer_fd *f = fds;
  __atomic_store_n(&fds, NULL, __ATOMIC_RELEASE);
  __unlock(&fds_lock);
  for (; f;) {
    struct fs_buffer_fd *next = f->next;
    fs_buffer_close(&f->buffer);
    free(f);
    f = next;
  }
}

// The memory of a buffer is an od libc holds for itself.
bool __fs_buffer_holds_od(int od) {
  if (!__atomic_load_n(&fds, __ATOMIC_ACQUIRE)) {
    return false;
  }
  bool held = false;
  __lock(&fds_lock);
  for (struct fs_buffer_fd *f = fds; f; f = f->next) {
    if (od == f->buffer.shm) {
      held = true;
      break;
    }
  }
  __unlock(&fds_lock);
  return held;
}

void __fs_buffer_replace_od(int old_od, int new_od) {
  __lock(&fds_lock);
  for (struct fs_buffer_fd *f = fds; f; f = f->next) {
    if (old_od == f->buffer.shm) {
      f->buffer.shm = new_od;
    }
  }
  __unlock(&fds_lock);
}

void __fs_buffer_fork_lock(void) {
  __lock(&fds_lock);
}

void __fs_buffer_fork_unlock(void) {
  __unlock(&fds_lock);
}

// The buffers stay the parent's, so they are not detached: the child gives
// up its copy of each mapping and od, and its fds go back to messages.
void __fs_buffer_fork_child(void) {
  struct fs_buffer_fd *f = fds;
  fds = NULL;
  for (; f;) {
    struct fs_buffer_fd *next = f->next;
    buffer_release(&f->buffer);
    free(f);
    f = next;
  }
}
