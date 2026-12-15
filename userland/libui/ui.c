// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "ui.h"

#include "../libtheme/theme.h"
#include "linear.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct ui_style ui_style = {
    .window_bg = 0xFF2B2B2B,
    .text = 0xFFE8E8E8,
    .text_dim = 0xFF9A9A9A,
    .control_bg = 0xFF3C3C3C,
    .control_hot = 0xFF4A4A4A,
    .control_active = 0xFF2A2A2A,
    .bevel_light = 0xFF5A5A5A,
    .bevel_dark = 0xFF1C1C1C,
    .focus = 0xFFA39D80,
};

#define UI_PAD_X 8
#define UI_PAD_Y 6
#define UI_ROW_GAP 4

// --- clipping ---

static struct ui_rect clip_now(struct ui_ctx *ui) {
  if (ui->clip_depth > 0) {
    return ui->clip[ui->clip_depth - 1];
  }
  struct ui_rect all = {0, 0, ui->fb_w, ui->fb_h};
  return all;
}

static void clip_push(struct ui_ctx *ui, struct ui_rect r) {
  struct ui_rect cur = clip_now(ui);
  // Intersect: a nested region never shows more than its parent.
  int x0 = r.x > cur.x ? r.x : cur.x;
  int y0 = r.y > cur.y ? r.y : cur.y;
  int x1 = (r.x + r.w) < (cur.x + cur.w) ? (r.x + r.w) : (cur.x + cur.w);
  int y1 = (r.y + r.h) < (cur.y + cur.h) ? (r.y + r.h) : (cur.y + cur.h);
  struct ui_rect out = {x0, y0, x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0};
  if (ui->clip_depth < UI_CLIP_STACK_MAX) {
    ui->clip[ui->clip_depth++] = out;
  }
}

static void clip_pop(struct ui_ctx *ui) {
  if (ui->clip_depth > 0) {
    ui->clip_depth--;
  }
}

static bool in_clip(struct ui_ctx *ui, int x, int y) {
  struct ui_rect c = clip_now(ui);
  return x >= c.x && x < c.x + c.w && y >= c.y && y < c.y + c.h;
}

// --- drawing ---

// The sum of the three channels, enough to tell which of two colours is
// lighter.
static unsigned brightness(ui_color c) {
  return ((c >> 16) & 0xFF) + ((c >> 8) & 0xFF) + (c & 0xFF);
}

// `a` is 0..255 coverage from the glyph rasteriser. Light over dark mixes in
// linear light, which keeps light text on a dark background from looking
// thin. Dark over light mixes the sRGB values: in linear light the edges of
// dark text wash out and it looks thin instead.
static ui_color blend(ui_color dst, ui_color src, unsigned a) {
  if (0 == a) {
    return dst;
  }
  if (255 == a) {
    return src;
  }
  unsigned ia = 255 - a;
  unsigned dst_a = dst >> 24;
  if (0xFF != dst_a) {
    // A surface with see-through parts holds premultiplied pixels: the
    // colour shrinks with the alpha, so both mix the same way.
    ui_color out = (ui_color)(a + (dst_a * ia + 127) / 255) << 24;
    for (int shift = 0; shift < 24; shift += 8) {
      unsigned v = ((src >> shift) & 0xFF) * a + ((dst >> shift) & 0xFF) * ia;
      out |= (ui_color)((v + 127) / 255) << shift;
    }
    return out;
  }
  ui_color out = 0xFF000000u;
  if (brightness(src) < brightness(dst)) {
    for (int shift = 0; shift < 24; shift += 8) {
      unsigned v = ((src >> shift) & 0xFF) * a + ((dst >> shift) & 0xFF) * ia;
      out |= (ui_color)((v + 127) / 255) << shift;
    }
    return out;
  }
  // Programs draw text with a ui_ctx they never passed to ui_init().
  if (!linear_ready) {
    linear_init();
  }
  for (int shift = 0; shift < 24; shift += 8) {
    unsigned s = linear_from_srgb[(src >> shift) & 0xFF];
    unsigned d = linear_from_srgb[(dst >> shift) & 0xFF];
    out |= (ui_color)linear_to_srgb[(s * a + d * ia + 127) / 255] << shift;
  }
  return out;
}

void ui_fill(struct ui_ctx *ui, int x, int y, int w, int h, ui_color c) {
  struct ui_rect r = clip_now(ui);
  int x0 = x > r.x ? x : r.x;
  int y0 = y > r.y ? y : r.y;
  int x1 = (x + w) < (r.x + r.w) ? (x + w) : (r.x + r.w);
  int y1 = (y + h) < (r.y + r.h) ? (y + h) : (r.y + r.h);
  unsigned a = c >> 24;
  for (int py = y0; py < y1; py++) {
    ui_color *row = ui->fb + (size_t)py * ui->fb_w;
    for (int px = x0; px < x1; px++) {
      row[px] = (255 == a) ? c : blend(row[px], c, a);
    }
  }
}

void ui_frame(struct ui_ctx *ui, int x, int y, int w, int h, ui_color c) {
  if (w <= 0 || h <= 0) {
    return;
  }
  ui_fill(ui, x, y, w, 1, c);
  ui_fill(ui, x, y + h - 1, w, 1, c);
  ui_fill(ui, x, y, 1, h, c);
  ui_fill(ui, x + w - 1, y, 1, h, c);
}

void ui_fill_round(struct ui_ctx *ui, int x, int y, int w, int h, int radius,
                   ui_color c) {
  if (w <= 0 || h <= 0) {
    return;
  }
  if (radius > w / 2) {
    radius = w / 2;
  }
  if (radius > h / 2) {
    radius = h / 2;
  }
  if (radius <= 0) {
    ui_fill(ui, x, y, w, h, c);
    return;
  }
  ui_fill(ui, x + radius, y, w - 2 * radius, radius, c);
  ui_fill(ui, x, y + radius, w, h - 2 * radius, c);
  ui_fill(ui, x + radius, y + h - radius, w - 2 * radius, radius, c);
  unsigned alpha = c >> 24;
  for (int j = 0; j < radius; j++) {
    for (int i = 0; i < radius; i++) {
      float dx = (float)radius - ((float)i + 0.5f);
      float dy = (float)radius - ((float)j + 0.5f);
      float cover = (float)radius - sqrtf(dx * dx + dy * dy) + 0.5f;
      cover = fminf(fmaxf(cover, 0.0f), 1.0f);
      unsigned a = (unsigned)(cover * (float)alpha + 0.5f);
      if (0 == a) {
        continue;
      }
      ui_blend_pixel(ui, x + i, y + j, c, a);
      ui_blend_pixel(ui, x + w - 1 - i, y + j, c, a);
      ui_blend_pixel(ui, x + i, y + h - 1 - j, c, a);
      ui_blend_pixel(ui, x + w - 1 - i, y + h - 1 - j, c, a);
    }
  }
}

void ui_fill_circle(struct ui_ctx *ui, float cx, float cy, float radius,
                    ui_color c) {
  int x0 = (int)floorf(cx - radius);
  int y0 = (int)floorf(cy - radius);
  int x1 = (int)ceilf(cx + radius);
  int y1 = (int)ceilf(cy + radius);
  unsigned alpha = c >> 24;
  for (int y = y0; y < y1; y++) {
    for (int x = x0; x < x1; x++) {
      int inside = 0;
      for (int sy = 0; sy < 4; sy++) {
        for (int sx = 0; sx < 4; sx++) {
          float dx = (float)x + ((float)sx + 0.5f) / 4.0f - cx;
          float dy = (float)y + ((float)sy + 0.5f) / 4.0f - cy;
          if (dx * dx + dy * dy < radius * radius) {
            inside++;
          }
        }
      }
      unsigned a = (unsigned)inside * alpha / 16;
      if (0 == a) {
        continue;
      }
      ui_blend_pixel(ui, x, y, c, a);
    }
  }
}

void ui_style_from_theme(const struct theme *t) {
  ui_style.window_bg = t->ui_window;
  ui_style.text = t->ui_text;
  ui_style.text_dim = t->ui_text_dim;
  ui_style.control_bg = t->ui_control;
  ui_style.control_hot = t->ui_control_hot;
  ui_style.control_active = t->ui_control_active;
  ui_style.bevel_light = t->ui_bevel_light;
  ui_style.bevel_dark = t->ui_bevel_dark;
  ui_style.focus = t->ui_focus;
}

void ui_bevel(struct ui_ctx *ui, int x, int y, int w, int h, ui_color fill,
              ui_color light, ui_color dark) {
  if (w <= 0 || h <= 0) {
    return;
  }
  ui_fill(ui, x, y, w, h, fill);
  ui_fill(ui, x, y, w, 1, light);
  ui_fill(ui, x, y, 1, h, light);
  ui_fill(ui, x, y + h - 1, w, 1, dark);
  ui_fill(ui, x + w - 1, y, 1, h, dark);
}

void ui_blend_pixel(struct ui_ctx *ui, int x, int y, ui_color c, unsigned a) {
  if (!in_clip(ui, x, y)) {
    return;
  }
  ui_color *p = &ui->fb[(size_t)y * ui->fb_w + x];
  *p = blend(*p, c, a);
}

// --- layout ---

static int layout_width(struct ui_ctx *ui) {
  return ui->content_w - 2 * UI_PAD_X;
}

// Claims a rectangle for the next widget and advances the cursor.
static struct ui_rect layout_next(struct ui_ctx *ui, int w, int h) {
  struct ui_rect r;
  if (ui->same_line) {
    r.x = ui->cursor_x;
    r.y = ui->cursor_y;
    ui->same_line = false;
  } else {
    ui->cursor_x = ui->origin_x + UI_PAD_X;
    r.x = ui->cursor_x;
    r.y = ui->cursor_y;
  }
  r.w = (w > 0) ? w : layout_width(ui);
  r.h = h;
  ui->cursor_x = r.x + r.w + UI_PAD_X;
  ui->row_height = h > ui->row_height ? h : ui->row_height;
  return r;
}

static void layout_newline(struct ui_ctx *ui) {
  ui->cursor_y += ui->row_height + UI_ROW_GAP;
  ui->row_height = 0;
  ui->cursor_x = ui->origin_x + UI_PAD_X;
}

void ui_same_line(struct ui_ctx *ui) {
  ui->same_line = true;
}

void ui_spacer(struct ui_ctx *ui, int h) {
  ui->cursor_y += h;
}

// --- frame ---

void ui_init(struct ui_ctx *ui, struct ui_backend backend,
             struct ui_font *font) {
  memset(ui, 0, sizeof(*ui));
  ui->backend = backend;
  ui->font = font;
}

bool ui_begin(struct ui_ctx *ui) {
  ui->fb = ui->backend.begin_frame(ui->backend.ctx, &ui->fb_w, &ui->fb_h);
  if (!ui->fb) {
    return false;
  }

  ui->mouse_pressed = false;
  ui->mouse_released = false;
  ui->right_pressed = false;
  ui->text_len = 0;
  ui->key = 0;
  ui->keys_len = 0;
  ui->keys_pos = 0;
  ui->had_input = false;

  // Decided once, from the focus the last frame left: a field clicked
  // this frame only starts taking keys from the next one.
  bool focused = 0 != ui->keyboard_focus;

  struct ui_event ev;
  while (ui->backend.next_event(ui->backend.ctx, &ev)) {
    ui->had_input = true;
    if (!focused && (UI_EVENT_TEXT == ev.type || UI_EVENT_KEY == ev.type)) {
      if (ui->keys_len < UI_KEYS_MAX) {
        ui->keys[ui->keys_len++] = ev;
      }
      continue;
    }
    switch (ev.type) {
    case UI_EVENT_MOUSE_MOVE:
      ui->mouse_x = ev.x;
      ui->mouse_y = ev.y;
      break;
    case UI_EVENT_MOUSE_DOWN:
      ui->mouse_x = ev.x;
      ui->mouse_y = ev.y;
      if (UI_BUTTON_RIGHT == ev.button) {
        ui->right_pressed = true;
        break;
      }
      ui->mouse_down = true;
      ui->mouse_pressed = true;
      break;
    case UI_EVENT_MOUSE_UP:
      ui->mouse_x = ev.x;
      ui->mouse_y = ev.y;
      if (UI_BUTTON_RIGHT == ev.button) {
        break;
      }
      ui->mouse_down = false;
      ui->mouse_released = true;
      break;
    case UI_EVENT_TEXT:
      if (ui->text_len < UI_TEXT_MAX - 1) {
        ui->text[ui->text_len++] = ev.ch;
      }
      break;
    case UI_EVENT_KEY:
      ui->key = ev.key;
      break;
    }
  }

  ui->hot = 0;
  ui->clip_depth = 0;
  ui->origin_x = 0;
  ui->origin_y = 0;
  ui->cursor_x = UI_PAD_X;
  ui->cursor_y = UI_PAD_Y;
  ui->content_w = ui->fb_w;
  ui->row_height = 0;
  ui->same_line = false;

  ui_fill(ui, 0, 0, ui->fb_w, ui->fb_h, ui_style.window_bg);
  return true;
}

void ui_end(struct ui_ctx *ui) {
  // A press that landed on nothing clears the keyboard focus, so
  // clicking the background commits whatever field was being edited.
  if (ui->mouse_pressed && 0 == ui->hot) {
    ui->keyboard_focus = 0;
  }
  if (!ui->mouse_down) {
    ui->active = 0;
  }
  ui->backend.end_frame(ui->backend.ctx);
}

bool ui_take_key(struct ui_ctx *ui, struct ui_event *out) {
  if (ui->keys_pos >= ui->keys_len) {
    return false;
  }
  *out = ui->keys[ui->keys_pos++];
  return true;
}

// --- interaction helper ---

static bool region(struct ui_ctx *ui, uint64_t id, struct ui_rect r,
                   bool *out_hot, bool *out_held) {
  bool over = ui->mouse_x >= r.x && ui->mouse_x < r.x + r.w &&
              ui->mouse_y >= r.y && ui->mouse_y < r.y + r.h &&
              in_clip(ui, ui->mouse_x, ui->mouse_y);
  if (over) {
    ui->hot = id;
  }
  if (over && ui->mouse_pressed) {
    ui->active = id;
  }
  bool clicked = false;
  if (ui->active == id && ui->mouse_released && over) {
    clicked = true;
  }
  *out_hot = over;
  *out_held = (ui->active == id);
  return clicked;
}

// --- widgets ---

void ui_label(struct ui_ctx *ui, const char *text) {
  struct ui_rect r = layout_next(ui, 0, ui_font_height(ui->font));
  ui_text(ui, r.x, r.y, text, ui_style.text);
  layout_newline(ui);
}

void ui_label_inline(struct ui_ctx *ui, const char *text) {
  // The +4 matches ui_button()'s text offset, so the baselines line up.
  struct ui_rect r =
      layout_next(ui, ui_text_width(ui, text), ui_font_height(ui->font) + 8);
  ui_text(ui, r.x, r.y + 4, text, ui_style.text);
}

void ui_row_end(struct ui_ctx *ui) {
  layout_newline(ui);
}

bool ui_button(struct ui_ctx *ui, uint64_t id, const char *label) {
  int w = ui_text_width(ui, label) + 2 * UI_PAD_X;
  int h = ui_font_height(ui->font) + 2 * 4;
  struct ui_rect r = layout_next(ui, w, h);

  bool hot, held;
  bool clicked = region(ui, id, r, &hot, &held);

  ui_color fill = ui_style.control_bg;
  if (held && hot) {
    fill = ui_style.control_active;
  } else if (hot) {
    fill = ui_style.control_hot;
  }
  if (held && hot) {
    ui_bevel(ui, r.x, r.y, r.w, r.h, fill, ui_style.bevel_dark,
             ui_style.bevel_light);
  } else {
    ui_bevel(ui, r.x, r.y, r.w, r.h, fill, ui_style.bevel_light,
             ui_style.bevel_dark);
  }
  ui_text(ui, r.x + UI_PAD_X, r.y + 4, label, ui_style.text);
  return clicked;
}

static char hex_digit(unsigned v) {
  return (char)(v < 10 ? '0' + v : 'A' + (v - 10));
}

static void color_to_hex(ui_color c, char *out) {
  unsigned v = c & 0xFFFFFFu;
  for (int i = 5; i >= 0; i--) {
    out[i] = hex_digit(v & 0xF);
    v >>= 4;
  }
  out[6] = '\0';
}

static bool hex_to_color(const char *s, ui_color *out) {
  unsigned v = 0;
  int n = 0;
  for (; s[n]; n++) {
    char c = s[n];
    unsigned d;
    if (c >= '0' && c <= '9') {
      d = (unsigned)(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      d = (unsigned)(c - 'a') + 10;
    } else if (c >= 'A' && c <= 'F') {
      d = (unsigned)(c - 'A') + 10;
    } else {
      return false;
    }
    v = (v << 4) | d;
  }
  if (6 != n) {
    return false;
  }
  *out = 0xFF000000u | v;
  return true;
}

bool ui_hex_field(struct ui_ctx *ui, uint64_t id, const char *label,
                  ui_color *value) {
  int label_w = ui->content_w / 2;
  int swatch = ui_font_height(ui->font) + 6;
  int field_w = ui_font_advance(ui->font) * 7 + 2 * 4;
  int h = ui_font_height(ui->font) + 8;

  struct ui_rect lr = layout_next(ui, label_w, h);
  ui_text(ui, lr.x, lr.y + 4, label, ui_style.text_dim);

  ui_same_line(ui);
  struct ui_rect r = layout_next(ui, field_w, h);

  bool hot, held;
  if (region(ui, id, r, &hot, &held) || (hot && ui->mouse_pressed)) {
    if (ui->keyboard_focus != id) {
      ui->keyboard_focus = id;
      color_to_hex(*value, ui->text_edit);
      ui->text_edit_len = 6;
      ui->text_edit_fresh = true;
    }
  }

  bool focused = (ui->keyboard_focus == id);
  bool changed = false;

  if (focused) {
    for (int i = 0; i < ui->text_len; i++) {
      char c = ui->text[i];
      bool is_hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                    (c >= 'A' && c <= 'F');
      if (!is_hex) {
        continue;
      }
      if (ui->text_edit_fresh) {
        ui->text_edit_len = 0;
        ui->text_edit_fresh = false;
      }
      if (ui->text_edit_len < 6) {
        ui->text_edit[ui->text_edit_len++] = c;
      }
    }
    if (UI_KEY_BACKSPACE == ui->key && ui->text_edit_len > 0) {
      ui->text_edit_len--;
      ui->text_edit_fresh = false;
    }
    ui->text_edit[ui->text_edit_len] = '\0';

    ui_color parsed;
    if (hex_to_color(ui->text_edit, &parsed) && parsed != *value) {
      *value = parsed;
      changed = true;
    }
    if (UI_KEY_ENTER == ui->key) {
      ui->keyboard_focus = 0;
    }
  }

  ui_bevel(ui, r.x, r.y, r.w, r.h, ui_style.control_active, ui_style.bevel_dark,
           ui_style.bevel_light);
  if (focused) {
    ui_frame(ui, r.x, r.y, r.w, r.h, ui_style.focus);
  }

  char shown[8];
  if (focused) {
    memcpy(shown, ui->text_edit, (size_t)ui->text_edit_len + 1);
  } else {
    color_to_hex(*value, shown);
  }
  ui_text(ui, r.x + 4, r.y + 4, shown, ui_style.text);
  if (focused) {
    int caret = r.x + 4 + ui_font_advance(ui->font) * ui->text_edit_len;
    ui_fill(ui, caret, r.y + 3, 1, ui_font_height(ui->font) + 2,
            ui_style.focus);
  }

  ui_same_line(ui);
  struct ui_rect sw = layout_next(ui, swatch, h);
  ui_bevel(ui, sw.x, sw.y, sw.w, sw.h, *value, ui_style.bevel_dark,
           ui_style.bevel_light);

  layout_newline(ui);
  return changed;
}

// --- scrolling ---

static int *scroll_slot(struct ui_ctx *ui, uint64_t id) {
  for (int i = 0; i < UI_SCROLL_MAX; i++) {
    if (ui->scrolls[i].id == id) {
      return &ui->scrolls[i].offset;
    }
  }
  for (int i = 0; i < UI_SCROLL_MAX; i++) {
    if (0 == ui->scrolls[i].id) {
      ui->scrolls[i].id = id;
      ui->scrolls[i].offset = 0;
      return &ui->scrolls[i].offset;
    }
  }
  static int discard;
  discard = 0;
  return &discard;
}

#define UI_SCROLLBAR_W 10

void ui_scroll_begin(struct ui_ctx *ui, uint64_t id, int h) {
  int *offset = scroll_slot(ui, id);

  struct ui_rect view = {ui->origin_x, ui->cursor_y,
                         ui->content_w - UI_SCROLLBAR_W, h};
  ui_fill(ui, view.x, view.y, ui->content_w, h, ui_style.control_active);
  clip_push(ui, view);

  ui->scroll_id = id;
  ui->scroll_start_y = ui->cursor_y;
  ui->scroll_view_h = h;

  ui->cursor_y = ui->cursor_y - *offset + UI_PAD_Y;
  ui->content_w -= UI_SCROLLBAR_W;
}

void ui_scroll_end(struct ui_ctx *ui) {
  int *offset = scroll_slot(ui, ui->scroll_id);
  int content_h = (ui->cursor_y + *offset) - ui->scroll_start_y;
  int view_h = ui->scroll_view_h;

  clip_pop(ui);
  ui->content_w += UI_SCROLLBAR_W;

  int max_off = content_h - view_h;
  if (max_off < 0) {
    max_off = 0;
  }

  // A drag anywhere in the bar moves the thumb to the cursor.
  int bar_x = ui->origin_x + ui->content_w - UI_SCROLLBAR_W;
  struct ui_rect bar = {bar_x, ui->scroll_start_y, UI_SCROLLBAR_W, view_h};
  ui_fill(ui, bar.x, bar.y, bar.w, bar.h, ui_style.bevel_dark);

  if (max_off > 0) {
    int thumb_h = view_h * view_h / content_h;
    if (thumb_h < 16) {
      thumb_h = 16;
    }
    bool hot, held;
    uint64_t bar_id = ui->scroll_id ^ 0x5CUL;
    region(ui, bar_id, bar, &hot, &held);
    if (held) {
      int travel = view_h - thumb_h;
      int rel = ui->mouse_y - bar.y - thumb_h / 2;
      if (rel < 0) {
        rel = 0;
      }
      if (rel > travel) {
        rel = travel;
      }
      *offset = travel > 0 ? rel * max_off / travel : 0;
    }
    if (*offset > max_off) {
      *offset = max_off;
    }
    int thumb_y =
        bar.y + (view_h - thumb_h) * *offset / (max_off > 0 ? max_off : 1);
    ui_bevel(ui, bar.x, thumb_y, bar.w, thumb_h,
             held ? ui_style.control_hot : ui_style.control_bg,
             ui_style.bevel_light, ui_style.bevel_dark);
  } else {
    *offset = 0;
  }

  ui->cursor_y = ui->scroll_start_y + view_h + UI_ROW_GAP;
  ui->row_height = 0;
  ui->scroll_id = 0;
}

// --- areas ---

void ui_area_begin(struct ui_ctx *ui, struct ui_rect r) {
  ui->area_saved.origin_x = ui->origin_x;
  ui->area_saved.origin_y = ui->origin_y;
  ui->area_saved.cursor_x = ui->cursor_x;
  ui->area_saved.cursor_y = ui->cursor_y;
  ui->area_saved.content_w = ui->content_w;
  ui->area_saved.row_height = ui->row_height;
  ui->area_saved.same_line = ui->same_line;

  clip_push(ui, r);
  ui->origin_x = r.x;
  ui->origin_y = r.y;
  ui->cursor_x = r.x + UI_PAD_X;
  ui->cursor_y = r.y + UI_PAD_Y;
  ui->content_w = r.w;
  ui->row_height = 0;
  ui->same_line = false;
}

void ui_area_end(struct ui_ctx *ui) {
  clip_pop(ui);
  ui->origin_x = ui->area_saved.origin_x;
  ui->origin_y = ui->area_saved.origin_y;
  ui->cursor_x = ui->area_saved.cursor_x;
  ui->cursor_y = ui->area_saved.cursor_y;
  ui->content_w = ui->area_saved.content_w;
  ui->row_height = ui->area_saved.row_height;
  ui->same_line = ui->area_saved.same_line;
}

int ui_row_height(const struct ui_ctx *ui) {
  return ui_font_height(ui->font) + 2 * 4 + 2 * UI_PAD_Y;
}

// --- canvas ---

struct ui_canvas {
  ui_color *px;
  int w, h;
};

static void canvas_clear(struct ui_canvas *c) {
  size_t n = (size_t)c->w * (size_t)c->h;
  for (size_t i = 0; i < n; i++) {
    c->px[i] = 0xFF000000u;
  }
}

static ui_color *canvas_alloc(int w, int h) {
  size_t n = (size_t)(w > 0 ? w : 0) * (size_t)(h > 0 ? h : 0);
  return malloc((n ? n : 1) * sizeof(ui_color));
}

struct ui_canvas *ui_canvas_new(int w, int h) {
  struct ui_canvas *c = malloc(sizeof(*c));
  if (!c) {
    return NULL;
  }
  c->px = canvas_alloc(w, h);
  if (!c->px) {
    free(c);
    return NULL;
  }
  c->w = w > 0 ? w : 0;
  c->h = h > 0 ? h : 0;
  canvas_clear(c);
  return c;
}

void ui_canvas_free(struct ui_canvas *c) {
  if (!c) {
    return;
  }
  free(c->px);
  free(c);
}

bool ui_canvas_resize(struct ui_canvas *c, int w, int h) {
  ui_color *px = canvas_alloc(w, h);
  if (!px) {
    return false;
  }
  free(c->px);
  c->px = px;
  c->w = w > 0 ? w : 0;
  c->h = h > 0 ? h : 0;
  canvas_clear(c);
  return true;
}

void ui_canvas_size(const struct ui_canvas *c, int *out_w, int *out_h) {
  *out_w = c->w;
  *out_h = c->h;
}

bool ui_canvas_lock(struct ui_canvas *c, struct ui_pixels *out) {
  out->px = c->px;
  out->w = c->w;
  out->h = c->h;
  out->stride = c->w;
  return true;
}

void ui_canvas_unlock(struct ui_canvas *c) {
  (void)c;
}

void ui_canvas_draw(struct ui_ctx *ui, const struct ui_canvas *c, int x,
                    int y) {
  struct ui_rect r = clip_now(ui);
  int x0 = x > r.x ? x : r.x;
  int y0 = y > r.y ? y : r.y;
  int x1 = (x + c->w) < (r.x + r.w) ? (x + c->w) : (r.x + r.w);
  int y1 = (y + c->h) < (r.y + r.h) ? (y + c->h) : (r.y + r.h);
  if (x1 <= x0) {
    return;
  }
  for (int py = y0; py < y1; py++) {
    memcpy(ui->fb + (size_t)py * ui->fb_w + x0,
           c->px + (size_t)(py - y) * c->w + (x0 - x),
           (size_t)(x1 - x0) * sizeof(ui_color));
  }
}
