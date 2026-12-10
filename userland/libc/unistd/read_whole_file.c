// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <stdlib.h>
#include <sys/fsproto.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/uptime.h>
#include <syscalls.h>
#include <unistd.h>

// Per-call open()/read() timings, and one line per fetch. Off: every spawn
// fetches through here.
#define FETCH_VERBOSE_LOGGING 0
#define FETCH_SUMMARY_LOGGING 0

#if FETCH_VERBOSE_LOGGING || FETCH_SUMMARY_LOGGING
#define FETCH_TIMING 1
#else
#define FETCH_TIMING 0
#endif

// The file read through a buffer attached to `fd`, which stays attached
// until `fd` closes. The object is sized to the largest single mapping,
// since creating it backs nothing. -1 means fall back to read(), never an
// error in itself.
static int try_read_whole_file_shm(int fd, size_t *out_size, int *out_shm) {
  struct stat st;
  int shm;
  u64 buffer;
  size_t length = 0;
  if (0 != fstat(fd, &st)) {
    return -1;
  }
  if (st.st_size <= 0) {
    return -1;
  }
  size_t size = (size_t)st.st_size;
  if (ERROR_SUCCESS != sa_shm_create(ALLOC_MAX_RESERVATION, &shm)) {
    return -1;
  }
  if (ERROR_SUCCESS != fs_attach_once(fd, shm, size, &buffer)) {
    goto err_read_whole_file_shm;
  }
  while (length < size) {
    u64 request_id;
    size_t n;
    if (ERROR_SUCCESS != pread_buf_async(fd, buffer, length, size - length,
                                         length, &request_id)) {
      goto err_read_whole_file_shm;
    }
    if (ERROR_SUCCESS != pread_buf_result(request_id, &n)) {
      goto err_read_whole_file_shm;
    }
    if (0 == n) {
      break;
    }
    length += n;
  }
  if (0 == length) {
    goto err_read_whole_file_shm;
  }
  *out_size = length;
  *out_shm = shm;
  return 0;
err_read_whole_file_shm:
  close(shm);
  return -1;
}

int read_whole_file(const char *path, void **out_addr, size_t *out_size,
                    int *out_shm) {
  *out_shm = -1;

#if FETCH_TIMING
  u64 t_open_start = uptime_ms();
#endif
  int fd = open(path, O_RDONLY);
#if FETCH_TIMING
  u64 t_open_end = uptime_ms();
#endif
  if (-1 == fd) {
#if FETCH_VERBOSE_LOGGING
    logmsg("fetch", "%s: open() failed after %lums\n", path,
         (unsigned long)(t_open_end - t_open_start));
#endif
    return -1;
  }
#if FETCH_VERBOSE_LOGGING
  logmsg("fetch", "%s: open() took %lums\n", path,
       (unsigned long)(t_open_end - t_open_start));
#endif

  if (0 == try_read_whole_file_shm(fd, out_size, out_shm)) {
    close(fd);
#if FETCH_SUMMARY_LOGGING
    u64 t_end = uptime_ms();
#endif
#if FETCH_SUMMARY_LOGGING
    logmsg("fetch",
         "%s: done (shm) - %lu bytes, open=%lums, 1 read() call, "
         "total=%lums\n",
         path, (unsigned long)*out_size,
         (unsigned long)(t_open_end - t_open_start),
         (unsigned long)(t_end - t_open_start));
#endif
    return 0;
  }

  // +1 so the read that sees EOF fits without growing the buffer.
  size_t cap = 65536;
  struct stat st;
  if (0 == fstat(fd, &st) && st.st_size > 0) {
    cap = (size_t)st.st_size + 1;
  }
  size_t len = 0;
  u8 *buf = malloc(cap);
  if (!buf) {
    close(fd);
    errno = ENOMEM;
    return -1;
  }

  int num_reads = 0;
  for (;;) {
    if (len == cap) {
      cap *= 2;
      u8 *grown = realloc(buf, cap);
      if (!grown) {
        free(buf);
        close(fd);
        errno = ENOMEM;
        return -1;
      }
      buf = grown;
    }
    size_t requested = cap - len;
#if FETCH_VERBOSE_LOGGING
    u64 t_read_start = uptime_ms();
#endif
    ssize_t n = read(fd, buf + len, requested);
    num_reads++;
#if FETCH_VERBOSE_LOGGING
    u64 t_read_end = uptime_ms();
    logmsg("fetch",
         "%s: read #%d requested=%lu got=%ld (~%lu round trips) took=%lums\n",
         path, num_reads, (unsigned long)requested, (long)n,
         (unsigned long)((requested + FS_DATA_MAX - 1) / FS_DATA_MAX),
         (unsigned long)(t_read_end - t_read_start));
#endif
    if (n < 0) {
      free(buf);
      close(fd);
      return -1;
    }
    if (0 == n) {
      break;
    }
    len += (size_t)n;
  }
  close(fd);
#if FETCH_SUMMARY_LOGGING
  u64 t_end = uptime_ms();
  logmsg("fetch",
       "%s: done - %lu bytes, open=%lums, %d read() call(s), total=%lums\n",
       path, (unsigned long)len, (unsigned long)(t_open_end - t_open_start),
       num_reads, (unsigned long)(t_end - t_open_start));
#endif

  *out_addr = buf;
  *out_size = len;
  return 0;
}

void read_whole_file_free(void *addr, int shm) {
  if (-1 == shm) {
    free(addr);
    return;
  }
  // The exec consumed shm; closing it would hit a reused od number.
}
