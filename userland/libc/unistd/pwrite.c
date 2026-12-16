// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <unistd.h>

bool __fs_buffer_write(int fd, const void *buf, size_t count, u64 offset,
                       ssize_t *out_n);

ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset) {
  if (offset < 0) {
    errno = EINVAL;
    return -1;
  }
  ssize_t through_buffer;
  if (__fs_buffer_write(fd, buf, count, (u64)offset, &through_buffer)) {
    return through_buffer;
  }
  const u8 *p = buf;
  size_t total = 0;

  while (total < count) {
    size_t chunk = count - total;
    if (chunk > FS_DATA_MAX) {
      chunk = FS_DATA_MAX;
    }
    size_t written = 0;
    err_t err =
        fs_write_once(fd, p + total, chunk, (size_t)offset + total, &written);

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
