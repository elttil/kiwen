// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/mman.h>
#include <sys/usage.h>
#include <syscall.h>
#include <syscalls.h>

err_t sa_process_self(int *out_od) {
  return syscall(SYS_PROCESS_SELF, sa_default_allocator(), (u64)out_od, 0, 0,
                 0);
}

err_t sa_process_mint(int od, u32 rights, int *out_od) {
  return syscall(SYS_PROCESS_MINT, od, rights, (u64)out_od,
                 sa_default_allocator(), 0);
}

err_t sa_process_from_pid(int od, i64 pid, int *out_od) {
  return syscall(SYS_PROCESS_FROM_PID, od, (u64)pid, (u64)out_od,
                 sa_default_allocator(), 0);
}

err_t sa_group_create(int *out_od) {
  return syscall(SYS_GROUP_CREATE, (u64)out_od, sa_default_allocator(), 0, 0,
                 0);
}

err_t sa_group_attach(int group, int process) {
  return syscall(SYS_GROUP_ATTACH, group, process, 0, 0, 0);
}

err_t sa_group_detach(int process) {
  return syscall(SYS_GROUP_DETACH, process, 0, 0, 0, 0);
}

err_t sa_group_self(int *out_od) {
  return syscall(SYS_GROUP_SELF, (u64)out_od, sa_default_allocator(), 0, 0, 0);
}

err_t sa_process_snapshot(int od, struct usage_process *buf, u64 capacity,
                          u64 *out_total) {
  return syscall(SYS_PROCESS_SNAPSHOT, od, (u64)buf, capacity, (u64)out_total,
                 sa_default_allocator());
}

err_t sa_system_usage(int od, struct usage_system *out) {
  return syscall(SYS_SYSTEM_USAGE, od, (u64)out, 0, 0, 0);
}

err_t sa_system_log(int od, u64 position, char *buf, u64 capacity,
                    struct usage_log_span *out) {
  return syscall(SYS_SYSTEM_LOG, od, position, (u64)buf, capacity, (u64)out);
}
