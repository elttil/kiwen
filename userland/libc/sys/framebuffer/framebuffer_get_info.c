// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <syscall.h>
#include <syscalls.h>
#include <sys/framebuffer.h>

err_t sa_framebuffer_get_info(int od, u32 *out_width, u32 *out_height,
                              u8 *out_bpp, u32 *out_pitch) {
  return syscall(SYS_FRAMEBUFFER_GET_INFO, od, (u64)out_width, (u64)out_height,
                 (u64)out_bpp, (u64)out_pitch);
}
