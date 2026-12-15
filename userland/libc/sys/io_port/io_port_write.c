// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/io_port.h>
#include <syscall.h>
#include <syscalls.h>

err_t sa_io_port_write(int od, u64 value) {
  return syscall(SYS_IO_PORT_WRITE, od, value, 0, 0, 0);
}
