// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <syscall.h>
#include <syscalls.h>
#include <sys/mman.h>
#include <unistd.h>

err_t sa_channel(int *out_reader, int *out_writer) {
  return sa_channel_from(sa_default_allocator(), out_reader, out_writer);
}

err_t sa_channel_from(int allocator, int *out_reader, int *out_writer) {
  // allocator rather than a 0 pad: od 0 is a real od.
  return syscall(SYS_CHANNEL, (u64)out_reader, (u64)out_writer, allocator, 0,
                 0);
}
