// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <unistd.h>

off_t lseek(int fd, off_t offset, int whence) {
  u64 position;
  err_t e;
  if (ERROR_SUCCESS != (e = fs_seek_once(fd, offset, whence, &position))) {
    // A server that has never heard of seeking has nothing to seek in.
    errno = (ERROR_OPERATION_NOT_SUPPORTED == e) ? ESPIPE : error_to_errno(e);
    return -1;
  }
  return (off_t)position;
}
