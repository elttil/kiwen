// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_FONTPROTO_H
#define SYS_FONTPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <stdbool.h>
#include <stddef.h>
#include <typedefs.h>

// Glyphs fontd rasterises once and shares with every program that draws text.

#define FONT_ATLAS_MAGIC 0x30544E46u // "FNT0"
#define FONT_ATLAS_VERSION 1

// Table capacity, fixed when the region is created.
#define FONT_GLYPH_MAX 512

#define FONT_NAME_MAX 64

struct font_glyph {
  u32 codepoint;
  // Coverage is w*h bytes from sheet_offset, row-major.
  u32 sheet_offset;
  u16 w, h;
  // From the pen; yoff is from the baseline, negative above it.
  i16 xoff, yoff;
  u16 advance;
  u16 reserved;
};
_Static_assert(16 == offsetof(struct font_glyph, advance), "font_glyph is ABI");
_Static_assert(20 == sizeof(struct font_glyph), "font_glyph is ABI");

// The region: this header, the glyph table, then `sheet_bytes` of 8-bit
// coverage. fontd writes a glyph's pixels and entry, then glyph_count, then
// generation, so readers trust every entry below glyph_count. No fences:
// relies on x86-TSO store order.
struct font_atlas {
  u32 magic;
  u32 version;

  u32 pixel_height;
  i32 ascent;  // baseline from the top of the line box, px
  i32 descent; // negative, px
  u32 line_height;
  // Every glyph's advance for a monospace face, else 0.
  u32 fixed_advance;

  volatile u32 generation;
  volatile u32 glyph_count;

  u32 sheet_offset; // from the start of the region
  u32 sheet_bytes;  // capacity
  u32 sheet_used;

  u32 reserved[3];

  struct font_glyph glyphs[FONT_GLYPH_MAX];
};
_Static_assert(32 == offsetof(struct font_atlas, glyph_count),
               "font_atlas is ABI");
_Static_assert(60 == offsetof(struct font_atlas, glyphs), "font_atlas is ABI");
_Static_assert(60 + FONT_GLYPH_MAX * 20 == sizeof(struct font_atlas),
               "font_atlas is ABI");

static inline const u8 *font_sheet(const struct font_atlas *a) {
  return (const u8 *)a + a->sheet_offset;
}

static inline bool font_atlas_valid(const struct font_atlas *a) {
  return FONT_ATLAS_MAGIC == a->magic && FONT_ATLAS_VERSION == a->version &&
         0 != a->pixel_height && a->glyph_count <= FONT_GLYPH_MAX;
}

// ERROR_NO_FILE if the atlas has no `codepoint`, ERROR_INVALID_FORMAT if
// glyph_count is past the table.
static inline err_t font_find(const struct font_atlas *a, u32 codepoint,
                              const struct font_glyph **out) {
  u32 n = a->glyph_count;
  if (n > FONT_GLYPH_MAX) {
    return ERROR_INVALID_FORMAT;
  }
  for (u32 i = 0; i < n; i++) {
    if (a->glyphs[i].codepoint == codepoint) {
      *out = &a->glyphs[i];
      return ERROR_SUCCESS;
    }
  }
  return ERROR_NO_FILE;
}

// Opening "<face>/<pixels>" on fontd mints a control channel; opening "atlas"
// on that returns the region above.

#define FONT_REQ_GLYPH 1 // rasterise `codepoint` and append it

struct font_request {
  u32 type;
  u32 codepoint;
};
_Static_assert(8 == sizeof(struct font_request), "font_request is ABI");

#ifdef __cplusplus
}
#endif
#endif // SYS_FONTPROTO_H
