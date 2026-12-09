// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <drivers/framebuffer.h>
#include <fonts.h>
#include <kprintf.h>
#include <mmu.h>
#include <object.h>

struct display_info {
  u8 *framebuffer;
  paddr_t framebuffer_physical;
  u32 framebuffer_width;
  u32 framebuffer_height;
  u32 framebuffer_pitch; // bytes per row, which may exceed width * 4
  u64 framebuffer_size;
  u8 bpp;
};

static struct display_info boot_display;

#define place_pixel_pos(_p, _pos)                                              \
  {                                                                            \
    *(u32 *)((u32 *)boot_display.framebuffer + _pos) = _p;                     \
  }

void framebuffer_clear_screen(u32 color) {
  for (u32 y = 0; y < boot_display.framebuffer_height; y++) {
    u32 *row = (u32 *)(boot_display.framebuffer +
                       (u64)y * boot_display.framebuffer_pitch);
    u64 count = boot_display.framebuffer_width;
    __asm__ volatile("rep stosl"
                     : "+D"(row), "+c"(count)
                     : "a"(color)
                     : "memory");
  }
}

static int get_bitmap_value(const unsigned char bitmap[], int i) {
  int array_index = i / 8;
  int byte_index = i % 8;
  int rc = (bitmap[array_index] >> byte_index) & 0x1;
  return rc;
}

void framebuffer_drawfont(u32 px, u32 py, const u8 c) {
  u32 x, y;
  x = px;
  y = py;
  if (px + 8 > boot_display.framebuffer_width) {
    return;
  }
  if (py + 8 > boot_display.framebuffer_height) {
    return;
  }
  const unsigned char *bitmap = font8x8_basic[c < 128 ? c : '?'];
  for (int i = 0; i < 8 * 8; i++) {
    u32 pos = x + y * (boot_display.framebuffer_pitch / 4);
    if (get_bitmap_value(bitmap, i)) {
      place_pixel_pos(0xFFFFFF, pos);
    }
    x++;
    if (x >= 8 + px) {
      y++;
      x = px;
    }
    if (y > py + 8) {
      break;
    }
  }
}

WARN_UNUSED err_t framebuffer_mmap(struct object *obj, void *addr,
                                   size_t length, int prot, int flags,
                                   size_t offset, size_t *out_mapped,
                                   void **out) {
  (void)flags;
  struct display_info *info = obj->as.framebuffer;
  if (0 != offset || length > info->framebuffer_size) {
    return ERROR_INVALID_ARGUMENT;
  }

  paddr_t to_allocate = info->framebuffer_physical;
  size_t allocation_size = length;

  void *r;
  TRY(mmu_setup_user_random_region(addr, length, false, 0, NULL, &r));
  r = mmu_map_frames_to_region(to_allocate, allocation_size, r,
                               mmu_prot_flags(prot) | MMU_FLAG_USER |
                                   MMU_FLAG_SHARED);
  if (!r) {
    return ERROR_NO_MEMORY;
  }
  ASSIGN_PTR(out_mapped, allocation_size);
  ASSIGN_PTR(out, r);
  return ERROR_SUCCESS;
}

// Unlike dma_alloc's object, this one is never freed on close - it's
// the one real hardware framebuffer, not something to return to a
// frame allocator - so OBJECT_TYPE_FRAMEBUFFER has nothing to do in
// object_release()'s switch at all.
struct object *framebuffer_object_create(struct object *alloc) {
  if (!boot_display.framebuffer) {
    return NULL;
  }
  struct object *obj = object_allocate(alloc, OBJECT_TYPE_FRAMEBUFFER);
  if (!obj) {
    return NULL;
  }
  obj->as.framebuffer = &boot_display;
  return obj;
}

WARN_UNUSED err_t framebuffer_capability_get_info(struct object *obj,
                                                  u32 *out_width,
                                                  u32 *out_height, u8 *out_bpp,
                                                  u32 *out_pitch) {
  if (OBJECT_TYPE_FRAMEBUFFER != obj->type) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct display_info *info = obj->as.framebuffer;
  ASSIGN_PTR(out_width, info->framebuffer_width);
  ASSIGN_PTR(out_height, info->framebuffer_height);
  ASSIGN_PTR(out_bpp, info->bpp);
  ASSIGN_PTR(out_pitch, info->framebuffer_pitch);
  return ERROR_SUCCESS;
}

bool display_driver_init(struct multiboot_tag_framebuffer_common *mbi) {
  // Everything here draws 32-bit pixels; a text mode or a palette stays
  // unused rather than being written to as one.
  if (MULTIBOOT_FRAMEBUFFER_TYPE_RGB != mbi->framebuffer_type ||
      32 != mbi->framebuffer_bpp) {
    return false;
  }
  boot_display.framebuffer_width = mbi->framebuffer_width;
  boot_display.framebuffer_height = mbi->framebuffer_height;
  //  boot_display.framebuffer_width = 1280;
  //  boot_display.framebuffer_width = 1920;
  //  boot_display.framebuffer_height = 853;

  boot_display.framebuffer_pitch = mbi->framebuffer_pitch;
  // mmu_map_frames() only maps whole pages
  boot_display.framebuffer_size =
      ((u64)boot_display.framebuffer_pitch * boot_display.framebuffer_height +
       0xFFF) &
      ~(u64)0xFFF;

  boot_display.framebuffer_physical = mbi->framebuffer_addr;
  boot_display.framebuffer =
      mmu_map_frames(mbi->framebuffer_addr, boot_display.framebuffer_size,
                     MMU_FLAG_RW | MMU_FLAG_PRESENT);
  if (!boot_display.framebuffer) {
    return false;
  }
  boot_display.bpp = mbi->framebuffer_bpp;
  return true;
}
