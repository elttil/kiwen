// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <unistd.h>

ssize_t pread(int fd, void *buf, size_t count, off_t offset) {
  if (offset < 0) {
    errno = EINVAL;
    return -1;
  }
  u8 *p = buf;
  size_t total = 0;

  while (total < count) {
    size_t chunk = count - total;
    if (chunk > FS_DATA_MAX) {
      chunk = FS_DATA_MAX;
    }
    size_t got = 0;
    err_t err =
        fs_read_once(fd, p + total, chunk, (size_t)offset + total, &got);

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
  }

  return (ssize_t)total;
}
