// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <mount_table.h>
#include <unistd.h>

// ERROR_OPERATION_NOT_SUPPORTED: the server keeps no cache, so nothing is
// pending.
static int sync_one(int fd) {
  err_t err = fs_sync_once(fd);
  if (ERROR_SUCCESS == err || ERROR_OPERATION_NOT_SUPPORTED == err) {
    return 0;
  }
  errno = error_to_errno(err);
  return -1;
}

int fsync(int fd) {
  return sync_one(fd);
}

// No single kernel cache exists, so every connection in the mount table.
void sync(void) {
  size_t count = mount_table_count();
  for (size_t i = 0; i < count; i++) {
    const struct mount_entry *e = mount_table_entry_at(i);
    if (!e) {
      break;
    }
    (void)sync_one(e->fd);
  }
}
