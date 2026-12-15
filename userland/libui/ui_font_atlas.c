// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "ui.h"

#include <stdlib.h>
#include <string.h>
#include <sys/fontproto.h>
#include <sys/mman.h>
#include <unistd.h>

// Glyphs from fontd's shared atlas. A program links this or ui_font_ttf.c,
// never both: they define the same entry points.

err_t ui_font_from_atlas(struct ui_font *f, void *atlas_region, int ctl_od) {
  struct font_atlas *a = atlas_region;
  if (!a || !font_atlas_valid(a)) {
    return ERROR_INVALID_FORMAT;
  }
  f->atlas = a;
  f->atlas_bytes = 0;
  f->ctl_od = ctl_od;
  return ERROR_SUCCESS;
}

void ui_font_close(struct ui_font *f) {
  if (f->atlas_bytes) {
    UNUSED(sa_munmap(f->atlas, f->atlas_bytes));
  }
  close(f->ctl_od);
  f->atlas = NULL;
  f->atlas_bytes = 0;
  f->ctl_od = -1;
}

int ui_font_advance(const struct ui_font *f) {
  return (int)f->atlas->fixed_advance;
}

int ui_font_height(const struct ui_font *f) {
  return (int)f->atlas->line_height;
}

// The write returns only once fontd has added the glyph to the region.
static err_t glyph_for(struct ui_font *f, u32 cp,
                       const struct font_glyph **out) {
  err_t e;
  if (ERROR_NO_FILE != (e = font_find(f->atlas, cp, out))) {
    return e;
  }
  if (-1 == f->ctl_od) {
    return e;
  }
  struct font_request req = {.type = FONT_REQ_GLYPH, .codepoint = cp};
  if (write(f->ctl_od, &req, sizeof(req)) != (ssize_t)sizeof(req)) {
    return e;
  }
  return font_find(f->atlas, cp, out);
}

int ui_text_width(struct ui_ctx *ui, const char *s) {
  struct ui_font *f = ui->font;
  if (f->atlas->fixed_advance) {
    return (int)strlen(s) * (int)f->atlas->fixed_advance;
  }
  int w = 0;
  for (int i = 0; s[i]; i++) {
    const struct font_glyph *g;
    err_t e = glyph_for(f, (u8)s[i], &g);
    if (ERROR_INVALID_FORMAT == e) {
      return w;
    }
    if (ERROR_SUCCESS == e) {
      w += g->advance;
    }
  }
  return w;
}

void ui_text_ink(struct ui_ctx *ui, const char *s, int *top, int *bottom) {
  struct ui_font *f = ui->font;
  const struct font_atlas *a = f->atlas;
  *top = 0;
  *bottom = 0;
  bool any = false;
  for (int i = 0; s[i]; i++) {
    const struct font_glyph *g;
    if (ERROR_SUCCESS != glyph_for(f, (u8)s[i], &g)) {
      continue;
    }
    if (0 == g->h) {
      continue;
    }
    int t = a->ascent + g->yoff;
    if (!any || t < *top) {
      *top = t;
    }
    if (!any || t + g->h > *bottom) {
      *bottom = t + g->h;
    }
    any = true;
  }
}

void ui_text(struct ui_ctx *ui, int x, int y, const char *s, ui_color c) {
  struct ui_font *f = ui->font;
  const struct font_atlas *a = f->atlas;
  const u8 *sheet = font_sheet(a);
  int pen = x;

  for (int i = 0; s[i]; i++) {
    const struct font_glyph *g;
    err_t e = glyph_for(f, (u8)s[i], &g);
    if (ERROR_INVALID_FORMAT == e) {
      return;
    }
    if (ERROR_SUCCESS != e) {
      pen += (int)a->fixed_advance;
      continue;
    }
    // yoff is from the baseline; the baseline is `ascent` below `y`.
    int gx = pen + g->xoff;
    int gy = y + a->ascent + g->yoff;
    const u8 *cov = sheet + g->sheet_offset;
    for (int row = 0; row < g->h; row++) {
      const u8 *src = cov + (size_t)row * g->w;
      for (int col = 0; col < g->w; col++) {
        ui_blend_pixel(ui, gx + col, gy + row, c, src[col]);
      }
    }
    pen += g->advance;
  }
}
