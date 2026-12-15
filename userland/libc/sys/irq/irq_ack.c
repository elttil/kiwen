// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/irq.h>
#include <syscall.h>
#include <syscalls.h>

err_t sa_irq_ack(int od) {
  return syscall(SYS_IRQ_ACK, od, 0, 0, 0, 0);
}
