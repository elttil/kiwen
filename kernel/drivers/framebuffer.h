// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <multiboot2.h>
#include <object.h>
#include <stdbool.h>
#include <sv.h>
#include <typedefs.h>

bool display_driver_init(struct multiboot_tag_framebuffer_common *mbi);
void framebuffer_clear_screen(u32 color);
void framebuffer_drawfont(u32 px, u32 py, const u8 c);

// An mmap-able capability on the boot framebuffer, or NULL if there is
// none. Minted once, at boot, for "/hw/framebuffer".
WARN_UNUSED struct object *framebuffer_object_create(struct object *alloc,
                                                     u32 *out_width,
                                                     u32 *out_height,
                                                     u8 *out_bpp);

// Not gated: holding the object already is the whole capability, and this
// just lets whoever ends up holding it learn the mode it backs.
WARN_UNUSED err_t framebuffer_capability_get_info(struct object *obj,
                                                  u32 *out_width,
                                                  u32 *out_height, u8 *out_bpp,
                                                  u32 *out_pitch);

// Called from object.c's type-based dispatcher (object_mmap) - not
// meant to be called directly otherwise.
WARN_UNUSED err_t framebuffer_mmap(struct object *obj, void *addr,
                                   size_t length, int prot, int flags,
                                   size_t offset, size_t *out_mapped,
                                   void **out);
