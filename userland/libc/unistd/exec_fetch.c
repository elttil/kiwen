// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <fs_buffer.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "exec_image.h"

// Holds the ELF header and, in anything a linker produces, the program
// header table right after it.
#define EXEC_HEAD_LENGTH 4096

int __exec_fetch(const char *path, int *out_shm, size_t *out_length) {
  u8 head[EXEC_HEAD_LENGTH];
  struct fs_buffer b;
  // The table when it is not in `head`: the format lets it lie anywhere in
  // the file.
  u8 *far_table = NULL;
  const u8 *table;
  u64 table_offset;
  u64 table_length;
  size_t extent;
  size_t have;
  size_t got;
  err_t e;
  int fd = open(path, O_RDONLY);
  if (-1 == fd) {
    return -1;
  }
  ssize_t n = pread(fd, head, sizeof(head), 0);
  if (-1 == n) {
    goto err_exec_fetch;
  }
  if (!__exec_table_range(head, (size_t)n, &table_offset, &table_length)) {
    errno = error_to_errno(ERROR_INVALID_ELF_HEADER);
    goto err_exec_fetch;
  }
  if (table_offset + table_length <= (u64)n) {
    table = head + table_offset;
  } else {
    far_table = malloc(table_length);
    if (!far_table) {
      errno = ENOMEM;
      goto err_exec_fetch;
    }
    ssize_t t = pread(fd, far_table, table_length, (off_t)table_offset);
    if (-1 == t) {
      goto err_exec_fetch;
    }
    // The file ends inside its own table.
    if ((u64)t != table_length) {
      errno = error_to_errno(ERROR_INVALID_ELF_HEADER);
      goto err_exec_fetch;
    }
    table = far_table;
  }
  if (!__exec_file_extent(table, table_offset, table_length, &extent)) {
    errno = error_to_errno(ERROR_INVALID_ELF_HEADER);
    goto err_exec_fetch;
  }
  if (ERROR_SUCCESS !=
      (e = fs_buffer_open(&b, fd, sa_default_allocator(), extent))) {
    errno = error_to_errno(e);
    goto err_exec_fetch;
  }
  // The head is already here; only the rest of the extent travels.
  have = ((size_t)n < extent) ? (size_t)n : extent;
  memcpy(b.base, head, have);
  if (ERROR_SUCCESS !=
      (e = fs_buffer_read(&b, have, extent - have, have, &got))) {
    errno = error_to_errno(e);
    goto err_exec_fetch_buffer;
  }
  *out_shm = fs_buffer_take(&b);
  *out_length = have + got;
  free(far_table);
  close(fd);
  return 0;
err_exec_fetch_buffer:
  fs_buffer_close(&b);
err_exec_fetch:
  free(far_table);
  close(fd);
  return -1;
}
