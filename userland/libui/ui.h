// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef UI_H
#define UI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <error.h>

// An immediate-mode toolkit: a frame calls ui_button()/ui_hex_field()/...
// in the order things should appear, and the return value is the event:
//
//   ui_begin(&ui);
//     ui_label(&ui, "Title bar");
//     ui_hex_field(&ui, UI_ID, &theme.title_bg);
//     if (ui_button(&ui, UI_ID, "Apply")) { apply(&theme); }
//   ui_end(&ui);
//
// Everything draws into a plain 32-bit ARGB buffer; the platform supplies
// only that buffer and input events (struct ui_backend).

typedef uint32_t ui_color; // 0xAARRGGBB, same as every surface here

// --- input ---

enum ui_event_type {
  UI_EVENT_MOUSE_MOVE,
  UI_EVENT_MOUSE_DOWN,
  UI_EVENT_MOUSE_UP,
  UI_EVENT_TEXT, // one printable character
  UI_EVENT_KEY,  // a named key, see UI_KEY_*
};

#define UI_KEY_BACKSPACE 1
#define UI_KEY_ENTER 2
#define UI_KEY_TAB 3
#define UI_KEY_ESCAPE 4
#define UI_KEY_UP 5
#define UI_KEY_DOWN 6
#define UI_KEY_LEFT 7
#define UI_KEY_RIGHT 8
#define UI_KEY_HOME 9
#define UI_KEY_END 10
#define UI_KEY_PAGE_UP 11
#define UI_KEY_PAGE_DOWN 12

#define UI_BUTTON_LEFT 0
#define UI_BUTTON_RIGHT 1

struct ui_event {
  int type;
  int x, y;   // MOUSE_*
  int button; // MOUSE_DOWN/UP, UI_BUTTON_*
  char ch;    // TEXT
  int key;    // KEY
};

// --- backend ---

struct ui_backend {
  // The surface for this frame, and its size. May return a different
  // pointer or size each frame - a window can be resized under us.
  ui_color *(*begin_frame)(void *ctx, int *out_w, int *out_h);
  // Publish what was drawn.
  void (*end_frame)(void *ctx);
  // Drain one input event; false when there are no more this frame.
  bool (*next_event)(void *ctx, struct ui_event *out);
  void *ctx;
};

// --- font ---

// Salsola builds draw from fontd's shared atlas (ui_font_atlas.c); host builds
// rasterise TrueType in-process (ui_font_ttf.c).
#ifdef __salsola__
struct font_atlas;

struct ui_font {
  struct font_atlas *atlas;
  size_t atlas_bytes; // mapped by ui_font_open_fontd(), 0 if the caller's
  int ctl_od;         // asks for glyphs the atlas lacks; -1 means do without
};

// Draws from a region fontd rasterised (see <sys/fontproto.h>). Takes
// `ctl_od`, the channel the region came from; -1 for a read-only atlas,
// where a missing glyph renders as nothing.
err_t ui_font_from_atlas(struct ui_font *f, void *atlas_region, int ctl_od);

// A face fontd is serving, by name and pixel size. ERROR_NO_FILE if fontd
// has no such face, which is a normal answer: the font tree is optional.
err_t ui_font_open_fontd(struct ui_font *f, const char *face, int px);
#else
#include "stb_truetype.h"

#define UI_GLYPH_FIRST 32
#define UI_GLYPH_LAST 126
#define UI_GLYPH_COUNT (UI_GLYPH_LAST - UI_GLYPH_FIRST + 1)

struct ui_glyph {
  unsigned char *coverage; // w*h, 0..255; NULL until first use
  int w, h;
  int xoff, yoff; // from the pen position, with yoff relative to baseline
};

struct ui_font {
  stbtt_fontinfo info;
  // Must outlive the font: stb_truetype reads it per glyph.
  const unsigned char *ttf;
  bool owns_ttf;
  float scale;
  int ascent;
  int line_height;
  int advance;
  struct ui_glyph glyphs[UI_GLYPH_COUNT];
};

// Parses a TrueType face held by the caller, which must outlive the font.
err_t ui_font_load(struct ui_font *f, const void *ttf, size_t ttf_len,
                   int pixel_height);
#endif

// A face by file name, from wherever this platform keeps fonts: fontd on
// Salsola, UI_FONT_DIR on a host. ERROR_NO_FILE if there is no such face.
err_t ui_font_open(struct ui_font *f, const char *face, int px);
void ui_font_close(struct ui_font *f);
int ui_font_advance(const struct ui_font *f); // px per character
int ui_font_height(const struct ui_font *f);  // line height, px

// --- identity ---
//
// UI_ID is unique per call site; UI_IDX adds an index for a widget in a loop.
#define UI_ID ((uint64_t)(__LINE__) << 20)
#define UI_IDX(i) (((uint64_t)(__LINE__) << 20) | (uint64_t)(i))

// --- context ---

#define UI_TEXT_MAX 64
#define UI_KEYS_MAX 64
#define UI_CLIP_STACK_MAX 8
#define UI_SCROLL_MAX 8

struct ui_rect {
  int x, y, w, h;
};

struct ui_ctx {
  struct ui_backend backend;
  struct ui_font *font;

  ui_color *fb;
  int fb_w, fb_h;

  // Input, accumulated between ui_begin() calls.
  int mouse_x, mouse_y;
  bool mouse_down;     // held right now
  bool mouse_pressed;  // went down during this frame
  bool mouse_released; // came up during this frame
  // The right button went down during this frame. No widget uses it.
  bool right_pressed;
  char text[UI_TEXT_MAX];
  int text_len;
  int key;        // last UI_KEY_* this frame, 0 if none
  bool had_input; // any input event arrived for this frame

  // TEXT and KEY events that arrived while no widget had keyboard focus,
  // drained by ui_take_key().
  struct ui_event keys[UI_KEYS_MAX];
  int keys_len, keys_pos;

  // `active` survives between frames: it is what holds a pressed button.
  uint64_t hot, active;
  uint64_t keyboard_focus;

  // The focused field's text; only one field has focus at a time.
  char text_edit[8];
  int text_edit_len;
  // Focus just arrived: the first character typed replaces the value.
  bool text_edit_fresh;

  // Layout cursor.
  int origin_x, origin_y;
  int cursor_x, cursor_y;
  int content_w;
  int row_height;
  bool same_line;

  struct ui_rect clip[UI_CLIP_STACK_MAX];
  int clip_depth;

  // Scroll offsets, keyed by the region's id.
  struct {
    uint64_t id;
    int offset;
  } scrolls[UI_SCROLL_MAX];

  // The region currently being laid out, if any.
  uint64_t scroll_id;
  int scroll_start_y;
  int scroll_view_h;

  // The layout ui_area_begin() replaced, put back by ui_area_end().
  struct {
    int origin_x, origin_y;
    int cursor_x, cursor_y;
    int content_w;
    int row_height;
    bool same_line;
  } area_saved;
};

// --- frame ---

void ui_init(struct ui_ctx *ui, struct ui_backend backend,
             struct ui_font *font);
// False when the backend has no surface this frame (a window that is
// going away); the caller should stop.
bool ui_begin(struct ui_ctx *ui);
void ui_end(struct ui_ctx *ui);

// A key no widget took: one that arrived while nothing had keyboard focus.
// Only TEXT and KEY events come out of here. False once this frame's are
// drained.
bool ui_take_key(struct ui_ctx *ui, struct ui_event *out);

// --- drawing, for callers that want raw shapes ---

// Blends by the colour's alpha byte.
void ui_fill(struct ui_ctx *ui, int x, int y, int w, int h, ui_color c);
void ui_frame(struct ui_ctx *ui, int x, int y, int w, int h, ui_color c);
// A rectangle with its corners rounded by `radius`, at most half its width
// and height.
void ui_fill_round(struct ui_ctx *ui, int x, int y, int w, int h, int radius,
                   ui_color c);
// A disc centred on (cx, cy), edges antialiased from 4x4 samples a pixel:
// right for dots a few pixels across, where ui_fill_round looks square.
void ui_fill_circle(struct ui_ctx *ui, float cx, float cy, float radius,
                    ui_color c);
void ui_bevel(struct ui_ctx *ui, int x, int y, int w, int h, ui_color fill,
              ui_color light, ui_color dark);
void ui_text(struct ui_ctx *ui, int x, int y, const char *s, ui_color c);
// One antialiased pixel, clipped. The font rasteriser's way in.
void ui_blend_pixel(struct ui_ctx *ui, int x, int y, ui_color c, unsigned a);
int ui_text_width(struct ui_ctx *ui, const char *s);
// How far below `y` the ink of ui_text(ui, x, y, s, ...) starts (*top) and
// ends (*bottom). Both 0 when nothing in `s` has ink.
void ui_text_ink(struct ui_ctx *ui, const char *s, int *top, int *bottom);

// --- layout ---

void ui_same_line(struct ui_ctx *ui);
void ui_spacer(struct ui_ctx *ui, int h);
// Everything between these is laid out inside a scrolling viewport
// `h` pixels tall.
void ui_scroll_begin(struct ui_ctx *ui, uint64_t id, int h);
void ui_scroll_end(struct ui_ctx *ui);
// Lays out everything between these inside `r`, clipped to it, wherever
// the flow happens to be. Does not nest.
void ui_area_begin(struct ui_ctx *ui, struct ui_rect r);
void ui_area_end(struct ui_ctx *ui);
// How tall an area has to be for one row of controls, padding included.
int ui_row_height(const struct ui_ctx *ui);

// --- canvas ---
//
// Pixels the caller owns between frames, for content that changes at its
// own rate (a video). Write it when it changes; draw it every frame.
struct ui_canvas;

struct ui_pixels {
  ui_color *px;
  int w, h;
  int stride; // pixels from one row to the next
};

// Starts opaque black. NULL if it could not be allocated.
struct ui_canvas *ui_canvas_new(int w, int h);
void ui_canvas_free(struct ui_canvas *c);
// The contents are opaque black again afterwards. False, with the canvas
// unchanged, if the new size could not be allocated.
bool ui_canvas_resize(struct ui_canvas *c, int w, int h);
void ui_canvas_size(const struct ui_canvas *c, int *out_w, int *out_h);
// Write access. Write-only: what was there before need not survive a lock.
bool ui_canvas_lock(struct ui_canvas *c, struct ui_pixels *out);
void ui_canvas_unlock(struct ui_canvas *c);
// Copies it into this frame at (x, y), 1:1 and clipped. Between ui_begin()
// and ui_end().
void ui_canvas_draw(struct ui_ctx *ui, const struct ui_canvas *c, int x, int y);

// --- widgets ---

// Full width, and always ends the row.
void ui_label(struct ui_ctx *ui, const char *text);
// As wide as its text and does not end the row, for a value shown
// between two controls. Pair it with ui_same_line() either side.
void ui_label_inline(struct ui_ctx *ui, const char *text);
// Ends the current row; only the controls leave one open.
void ui_row_end(struct ui_ctx *ui);
// True on the frame the button is released over itself.
bool ui_button(struct ui_ctx *ui, uint64_t id, const char *label);
// An editable RRGGBB field bound straight to a colour. True on any
// frame the value changed. Shows a swatch of the current colour.
bool ui_hex_field(struct ui_ctx *ui, uint64_t id, const char *label,
                  ui_color *value);

// --- theme of the toolkit itself ---

struct ui_style {
  ui_color window_bg;
  ui_color text;
  ui_color text_dim;
  ui_color control_bg;
  ui_color control_hot;
  ui_color control_active;
  ui_color bevel_light;
  ui_color bevel_dark;
  ui_color focus;
};

extern struct ui_style ui_style;

struct theme;
void ui_style_from_theme(const struct theme *t);

#endif // UI_H
