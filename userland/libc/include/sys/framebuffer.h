// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_FRAMEBUFFER_H
#define SYS_FRAMEBUFFER_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <typedefs.h>

// For the boot framebuffer at "/hw/framebuffer", which is mmap-able. Not
// privilege-gated - holding `od` is already the whole capability.
// out_pitch is bytes per row, which may exceed width * 4.
err_t sa_framebuffer_get_info(int od, u32 *out_width, u32 *out_height,
                              u8 *out_bpp, u32 *out_pitch);

#ifdef __cplusplus
}
#endif
#endif // SYS_FRAMEBUFFER_H
