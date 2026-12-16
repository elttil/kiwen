// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

static bool is_regular_file(int fd) {
  struct stat st;
  return ERROR_SUCCESS == fs_stat_once(fd, &st) && S_ISREG(st.st_mode);
}

bool __fs_buffer_read(int fd, void *buf, size_t count, u64 offset,
                      ssize_t *out_n);

ssize_t read(int fd, void *buf, size_t count) {
  ssize_t through_buffer;
  if (__fs_buffer_read(fd, buf, count, FS_OFFSET_CURSOR, &through_buffer)) {
    return through_buffer;
  }
  u8 *p = buf;
  size_t total = 0;

  while (total < count) {
    size_t chunk = count - total;
    if (chunk > FS_DATA_MAX) {
      chunk = FS_DATA_MAX;
    }
    size_t got = 0;
    err_t err = fs_read_once(fd, p + total, chunk, FS_OFFSET_CURSOR, &got);

    if (ERROR_IPC_CHANNEL_CLOSED == err) {
      break;
    }

    if (ERROR_SUCCESS != err) {
      if (0 == total) {
        errno = error_to_errno(err);
        return -1;
      }
      break;
    }

    total += got;
    if (0 == got || got < chunk) {
      break;
    }
    // Asking a pipe or socket for more than it holds would block.
    if (total == got && total < count && !is_regular_file(fd)) {
      break;
    }
  }

  return (ssize_t)total;
}
