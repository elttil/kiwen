// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <unistd.h>

ssize_t write(int fd, const void *buf, size_t count) {
  const u8 *p = buf;
  size_t total = 0;

  while (total < count) {
    size_t chunk = count - total;
    if (chunk > FS_DATA_MAX) {
      chunk = FS_DATA_MAX;
    }
    size_t written = 0;
    err_t err =
        fs_write_once(fd, p + total, chunk, FS_OFFSET_CURSOR, &written);

    if (ERROR_SUCCESS != err) {
      if (0 == total) {
        errno = error_to_errno(err);
        return -1;
      }
      break;
    }

    total += written;
    if (written < chunk) {
      break;
    }
  }

  return (ssize_t)total;
}
