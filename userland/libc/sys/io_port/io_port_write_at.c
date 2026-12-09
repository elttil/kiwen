// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <syscall.h>
#include <syscalls.h>
#include <sys/io_port.h>

err_t sa_io_port_write_at(int od, u16 off, u8 width, u64 value) {
  return syscall(SYS_IO_PORT_WRITE_AT, od, off, width, value, 0);
}
