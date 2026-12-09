// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <syscall.h>
#include <syscalls.h>
#include <sys/io_port.h>

err_t sa_io_port_read(int od, u64 *out_value) {
  return syscall(SYS_IO_PORT_READ, od, (u64)out_value, 0, 0, 0);
}
