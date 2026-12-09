// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_FONTPROTO_H
#define SYS_FONTPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <stdbool.h>
#include <typedefs.h>

// Rasterised glyphs, shared between every program that draws text, in
// the same spirit as audioproto.h and gfxproto.h: a userland-only
// agreement the kernel knows nothing about.
//
// Why this exists at all. A font file stores *outlines* - Bezier
// contours in abstract design units, with no size - so it has to be
// kept around and re-read for every glyph rasterised at every size.
// Iosevka-Regular is 48794 glyphs and 11.1MB of them, of which a
// program drawing English touches 95. Systems with a page cache make
// that cost nothing: they mmap the file, share the physical pages
// between every process, and fault in only what is read. Salsola has
// no shared file mapping, so each program fetching the file for itself
// means a private 11.1MB copy each.
//
// So what gets shared here is the *output* rather than the input: the
// same 95 glyphs rasterised at 16px are 5.5KB, and one copy of that
// serves everyone. fontd (userland/fontd) holds the only TrueType
// parser in the system and hands out these regions.
//
// Isolating the parser is worth as much as the memory. A font is data
// a program did not choose to trust - increasingly so once a font
// picker lets someone install their own - and 199KB of format parser
// has no business being linked into every GUI program.

#define FONT_ATLAS_MAGIC 0x30544E46u // "FNT0"
#define FONT_ATLAS_VERSION 1

// Table capacity, fixed when the region is created. Latin plus room to
// grow into; a face wanting CJK wants a different allocation strategy
// rather than a bigger constant.
#define FONT_GLYPH_MAX 512

#define FONT_NAME_MAX 64

struct font_glyph {
  u32 codepoint;
  // Coverage for this glyph is sheet_offset..+w*h, stored row-major
  // and packed end to end - the sheet is a list of small bitmaps, not
  // a 2D texture, because nothing here uploads it to a GPU and
  // packing rectangles would only add waste and arithmetic.
  u32 sheet_offset;
  u16 w, h;
  // Where to put it relative to the pen. yoff is measured from the
  // baseline and is negative above it, matching what the rasteriser
  // reports.
  i16 xoff, yoff;
  u16 advance; // per glyph, so a proportional face works later
  u16 reserved;
};

// The region, laid out as: this header, then the glyph table, then
// `sheet_bytes` of 8-bit coverage - one byte per pixel, 0 background,
// 255 ink, between is the antialiased edge.
//
// Append-only, one writer (fontd) and any number of readers. A new
// glyph's pixels and table entry are written *first*, then
// glyph_count, then generation - so a reader that has seen a given
// generation can trust every entry below glyph_count. No locking, and
// no barriers because there are none available in userland here; safe
// on x86_64 for the same three reasons audio_region's clock pair is
// (aligned stores are atomic, volatile stops the compiler reordering,
// x86-TSO stops the CPU reordering two stores).
struct font_atlas {
  u32 magic;
  u32 version;

  u32 pixel_height;
  i32 ascent;  // baseline from the top of the line box, px
  i32 descent; // negative, px
  u32 line_height;
  // Non-zero for a monospace face, and then every glyph's advance
  // equals it - which makes measuring a string a multiply. 0 means
  // consult each glyph.
  u32 fixed_advance;

  volatile u32 generation;
  volatile u32 glyph_count;

  u32 sheet_offset; // from the start of the region
  u32 sheet_bytes;  // capacity
  u32 sheet_used;

  u32 reserved[3];

  struct font_glyph glyphs[FONT_GLYPH_MAX];
};

static inline const u8 *font_sheet(const struct font_atlas *a) {
  return (const u8 *)a + a->sheet_offset;
}

static inline bool font_atlas_valid(const struct font_atlas *a) {
  return FONT_ATLAS_MAGIC == a->magic && FONT_ATLAS_VERSION == a->version &&
         0 != a->pixel_height && a->glyph_count <= FONT_GLYPH_MAX;
}

// Linear scan: the table is small, in insertion order, and looked up
// once per character drawn. A map would cost more than it saves at
// this size, and the caller caches nothing because the region is
// already the cache.
static inline const struct font_glyph *font_find(const struct font_atlas *a,
                                                 u32 codepoint) {
  u32 n = a->glyph_count;
  if (n > FONT_GLYPH_MAX) {
    n = FONT_GLYPH_MAX;
  }
  for (u32 i = 0; i < n; i++) {
    if (a->glyphs[i].codepoint == codepoint) {
      return &a->glyphs[i];
    }
  }
  return NULL;
}

// --- the control channel ---
//
// Opening "<face>/<pixels>" on fontd's connection mints one of these;
// opening "atlas" on *that* returns the region above. Two steps for
// the same reason an audio stream takes two (see audio_client.h): an
// OPEN reply carries exactly one fd, and the channel is what lets a
// client ask for more afterwards.

#define FONT_REQ_GLYPH 1 // rasterise `codepoint` and append it

struct font_request {
  u32 type;
  u32 codepoint;
};

#ifdef __cplusplus
}
#endif
#endif // SYS_FONTPROTO_H
