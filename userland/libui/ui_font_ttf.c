// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "ui.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

err_t ui_font_load(struct ui_font *f, const void *ttf, size_t ttf_len,
                   int pixel_height) {
  (void)ttf_len;
  memset(f, 0, sizeof(*f));
  f->ttf = ttf;
  if (!stbtt_InitFont(&f->info, f->ttf,
                      stbtt_GetFontOffsetForIndex(f->ttf, 0))) {
    return ERROR_INVALID_FORMAT;
  }

  f->scale = stbtt_ScaleForPixelHeight(&f->info, (float)pixel_height);

  int ascent, descent, line_gap;
  stbtt_GetFontVMetrics(&f->info, &ascent, &descent, &line_gap);
  f->ascent = (int)(ascent * f->scale);
  f->line_height = (int)((ascent - descent + line_gap) * f->scale);

  // Assumes a monospace face: one advance, taken from 'M', for every glyph.
  int adv, lsb;
  stbtt_GetCodepointHMetrics(&f->info, 'M', &adv, &lsb);
  f->advance = (int)(adv * f->scale + 0.5f);
  if (f->advance < 1) {
    f->advance = 1;
  }
  return ERROR_SUCCESS;
}

#ifndef UI_FONT_DIR
#define UI_FONT_DIR "thirdparty/fonts"
#endif

err_t ui_font_open(struct ui_font *f, const char *face, int px) {
  char path[512];
  snprintf(path, sizeof(path), "%s/%s", UI_FONT_DIR, face);
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    fprintf(stderr, "could not open %s: %s (errno %d)\n", path, strerror(errno),
            errno);
    return ERROR_NO_FILE;
  }
  err_t e = ERROR_SUCCESS;
  unsigned char *ttf = NULL;
  long len = -1;
  if (0 == fseek(fp, 0, SEEK_END)) {
    len = ftell(fp);
  }
  if (len <= 0 || 0 != fseek(fp, 0, SEEK_SET)) {
    e = ERROR_INVALID_FORMAT;
  } else if (!(ttf = malloc((size_t)len))) {
    e = ERROR_NO_MEMORY;
  } else if ((size_t)len != fread(ttf, 1, (size_t)len, fp)) {
    fprintf(stderr, "could not read %s: %s (errno %d)\n", path, strerror(errno),
            errno);
    e = ERROR_INVALID_FORMAT;
  }
  fclose(fp);
  if (ERROR_SUCCESS != e ||
      ERROR_SUCCESS != (e = ui_font_load(f, ttf, (size_t)len, px))) {
    free(ttf);
    return e;
  }
  f->owns_ttf = true;
  return ERROR_SUCCESS;
}

void ui_font_close(struct ui_font *f) {
  for (int i = 0; i < UI_GLYPH_COUNT; i++) {
    if (f->glyphs[i].coverage) {
      stbtt_FreeBitmap(f->glyphs[i].coverage, NULL);
      f->glyphs[i].coverage = NULL;
    }
  }
  if (f->owns_ttf) {
    free((void *)f->ttf);
  }
  f->ttf = NULL;
  f->owns_ttf = false;
}

int ui_font_advance(const struct ui_font *f) {
  return f->advance;
}
int ui_font_height(const struct ui_font *f) {
  return f->line_height;
}

static struct ui_glyph *glyph_for(struct ui_font *f, char c) {
  if (c < UI_GLYPH_FIRST || c > UI_GLYPH_LAST) {
    return NULL;
  }
  struct ui_glyph *g = &f->glyphs[c - UI_GLYPH_FIRST];
  if (g->coverage) {
    return g;
  }
  g->coverage = stbtt_GetCodepointBitmap(&f->info, 0, f->scale, c, &g->w, &g->h,
                                         &g->xoff, &g->yoff);
  return g->coverage ? g : NULL;
}

int ui_text_width(struct ui_ctx *ui, const char *s) {
  return (int)strlen(s) * ui->font->advance;
}

void ui_text_ink(struct ui_ctx *ui, const char *s, int *top, int *bottom) {
  struct ui_font *f = ui->font;
  *top = 0;
  *bottom = 0;
  bool any = false;
  for (int i = 0; s[i]; i++) {
    struct ui_glyph *g = glyph_for(f, s[i]);
    if (!g || 0 == g->h) {
      continue;
    }
    int t = f->ascent + g->yoff;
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
  int pen = x;
  for (int i = 0; s[i]; i++) {
    struct ui_glyph *g = glyph_for(f, s[i]);
    if (g) {
      // yoff is from the baseline; the baseline is `ascent` below `y`.
      int gx = pen + g->xoff;
      int gy = y + f->ascent + g->yoff;
      for (int row = 0; row < g->h; row++) {
        const unsigned char *src = g->coverage + (size_t)row * g->w;
        for (int col = 0; col < g->w; col++) {
          ui_blend_pixel(ui, gx + col, gy + row, c, src[col]);
        }
      }
    }
    pen += f->advance;
  }
}
