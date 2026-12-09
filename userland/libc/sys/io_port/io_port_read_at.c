// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <syscall.h>
#include <syscalls.h>
#include <sys/io_port.h>

err_t sa_io_port_read_at(int od, u16 off, u8 width, u64 *out_value) {
  return syscall(SYS_IO_PORT_READ_AT, od, off, width, (u64)out_value, 0);
}
