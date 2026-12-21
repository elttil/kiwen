// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <font8x8.h>
#include <log.h>
#include <mount_table.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/termproto.h>
#include <sys/uptime.h>
#include <sys/usage.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"
#include "../libgfx/gfx_client.h"
#include "../libtheme/theme.h"
#include "../libtheme/theme_watch.h"
#include "../libui/ui.h"

#define LOG(fmt, ...) logmsg("terminal", fmt, ##__VA_ARGS__)

// font8x8 when fontd has no face, the normal state of a clean checkout.
#define FALLBACK_CELL_W 8
#define FALLBACK_CELL_H 8

// Shortest gap between repaints. term_wait_ms() must wake the loop when it
// is up, or a dirty grid waits for the next input.
#define TERM_REPAINT_INTERVAL_MS 16

#define TERM_MAX_COLS 256
#define TERM_MAX_ROWS 128
#define TERM_DRAIN_MAX 32
// Lines per wheel notch.
#define TERM_WHEEL_ROWS 3

// Lines kept, including the ones on screen. A cell is four bytes, so
// this is 256KB.
#define TERM_SCROLLBACK 256

// fg/bg are palette indices, used only when the matching *_SET bit is on;
// otherwise the theme's terminal colours apply.
#define TERM_ATTR_BOLD (1 << 0)
#define TERM_ATTR_REVERSE (1 << 1)
#define TERM_ATTR_FG_SET (1 << 2)
#define TERM_ATTR_BG_SET (1 << 3)

struct term_cell {
  char ch;
  u8 fg, bg;
  u8 attr;
};

static struct theme theme;
// Pixels between the window's edge and the grid on the left and top, and the
// fewest there are on the right and bottom.
static int pad;
// Where column 0 and row 0 start. Pinned to `pad`, with what is left over
// past the last column or row going to the right and bottom edges, so the
// text stays put while the window is resized.
static int pad_x, pad_y;
// Whether the last redraw showed the window as having the keyboard.
static bool drawn_focused;
// How far down its cell a line's text starts, half of the line gap, and
// how tall the text is.
static int glyph_y, glyph_h = FALLBACK_CELL_H;

// The shared atlas from fontd, or NULL when we are on font8x8.
static struct ui_font font_storage;
static struct ui_font *font = NULL; // &font_storage while it is open
// Renderer only, backend zeroed: ui_begin() keeps one named key per frame
// and would drop a fast typist's keystrokes.
static struct ui_ctx text;

static int cell_w = FALLBACK_CELL_W;
static int cell_h = FALLBACK_CELL_H;

// Indexed by monotonic line number; the slot is line % TERM_SCROLLBACK.
static struct term_cell lines[TERM_SCROLLBACK][TERM_MAX_COLS];
static u64 line_first = 0; // oldest line still retained
static u64 line_next = 1;  // one past the newest
static u64 cursor_line = 0;
static int cursor_col = 0;
static int cols, rows;
// Same slots as `lines`. Whether the line's text runs on into the next
// line because it filled the row and the cursor wrapped. A resize joins
// such lines back into one and wraps it again at the new width.
static bool line_wrapped[TERM_SCROLLBACK];

// What the next character written will look like.
static struct term_cell pen = {.ch = ' '};
// Saved by CSI s or ESC 7 and put back by CSI u or ESC 8.
static u64 saved_line = 0;
static int saved_col = 0;
static struct term_cell saved_pen = {.ch = ' '};
// Screen rows, inclusive. Only a region narrower than the screen keeps
// scrolled-off lines out of the scrollback.
static int scroll_top = 0, scroll_bottom = 0;
// What REP repeats.
static char last_char = ' ';
static bool cursor_visible = true;
// Deferred wrap: a full row followed by a newline costs one line, not two.
static bool wrap_pending = false;

// view_top is meaningful only while view_follow is false.
static bool view_follow = true;
static u64 view_top = 0;

// CSI ?1049h moves the main screen in here and gives the program a blank
// grid in `lines`; CSI ?1049l moves it back.
static bool alt_active = false;
static struct {
  struct term_cell lines[TERM_SCROLLBACK][TERM_MAX_COLS];
  bool wrapped[TERM_SCROLLBACK];
  u64 line_first, line_next, screen_base;
  u64 cursor_line;
  int cursor_col;
  bool wrap_pending;
  struct term_cell pen;
  u64 saved_line;
  int saved_col;
  struct term_cell saved_pen;
  // The width its text is wrapped at.
  int cols;
} main_screen;

static bool dirty = true;

// Static because fs_server callbacks reach it through bare function pointers.
static struct gfx_window win;

// sh echoes its own input, so the terminal must not.
static int shell_child = -1;
static int shell_group = -1;

static u32 term_mode = TERM_MODE_INTERRUPT | TERM_MODE_EOF;

#define SHELL_IN_MAX 512
static char shell_in_buf[SHELL_IN_MAX];
static size_t shell_in_len = 0;

// *out_eof when a Ctrl-D ends this read with nothing; a read stops short of
// one that comes after other bytes.
static size_t shell_in_peek(void *out, size_t max, bool *out_eof) {
  size_t n = max < shell_in_len ? max : shell_in_len;
  *out_eof = false;
  const char *eot;
  if ((term_mode & TERM_MODE_EOF) && (eot = memchr(shell_in_buf, 0x04, n))) {
    n = (size_t)(eot - shell_in_buf);
    *out_eof = (0 == n);
  }
  memcpy(out, shell_in_buf, n);
  return n;
}

static void shell_in_settle(void) {
  fs_server_set_ready(shell_child,
                      FS_POLL_OUT | ((shell_in_len > 0) ? FS_POLL_IN : 0));
}

static void shell_in_drop(size_t n) {
  memmove(shell_in_buf, shell_in_buf + n, shell_in_len - n);
  shell_in_len -= n;
  shell_in_settle();
}

static size_t shell_in_pop(void *out, size_t max, bool *out_eof) {
  size_t n = shell_in_peek(out, max, out_eof);
  shell_in_drop(*out_eof ? 1 : n);
  return n;
}

// A read of sh's stdin waiting for the next keystroke, NULL for none.
static struct fs_server_request *parked_in;

// Where up to FS_DATA_MAX bytes of r's answer go: the client's buffer when
// it named one, else ours, which fs_server_complete() copies from.
static char *answer_bytes(struct fs_server_request *r) {
  static char bytes[FS_DATA_MAX];
  if (!r->buf) {
    r->buf = bytes;
  }
  return r->buf;
}

static void parked_in_answer(void) {
  struct fs_server_request *r = parked_in;
  bool eof;
  size_t max = r->count < SHELL_IN_MAX ? r->count : SHELL_IN_MAX;
  size_t n = shell_in_peek(answer_bytes(r), max, &eof);
  parked_in = NULL;
  r->length = n;
  if (fs_server_complete(r, ERROR_SUCCESS)) {
    shell_in_drop(eof ? 1 : n);
  }
}

static size_t shell_in_push(const void *data, size_t len) {
  size_t room = SHELL_IN_MAX - shell_in_len;
  if (len > room) {
    len = room;
  }
  memcpy(shell_in_buf + shell_in_len, data, len);
  shell_in_len += len;
  if (parked_in && shell_in_len > 0) {
    parked_in_answer();
  }
  shell_in_settle();
  return len;
}

static void shell_in_push_arrow(char final) {
  char seq[3] = {0x1B, '[', final};
  // Half a sequence would be read as typed characters.
  if (SHELL_IN_MAX - shell_in_len < sizeof(seq)) {
    return;
  }
  shell_in_push(seq, sizeof(seq));
}

// font8x8: bitmap[r] is row r, and bit c (LSB first) is column c.
static void draw_char(u32 *px, u32 fb_w, int col, int row, char c, u32 fg,
                      u32 bg) {
  const unsigned char *bitmap = font8x8_basic[(unsigned char)c & 0x7F];
  int ox = pad_x + col * FALLBACK_CELL_W, oy = pad_y + row * FALLBACK_CELL_H;
  for (int i = 0; i < FALLBACK_CELL_W * FALLBACK_CELL_H; i++) {
    int bit_row = i / 8;
    int bit_col = i % 8;
    bool set = (bitmap[bit_row] >> bit_col) & 0x1;
    px[(size_t)(oy + bit_row) * fb_w + (size_t)(ox + bit_col)] = set ? fg : bg;
  }
}

// xterm's 256 colours: sixteen named, a 6x6x6 cube, twenty-four greys.
static u32 palette[256];

static void palette_init(void) {
  static const u32 level[6] = {0, 95, 135, 175, 215, 255};

  for (int i = 0; i < 16; i++) {
    palette[i] = theme.terminal_colors[i];
  }
  for (int i = 0; i < 216; i++) {
    u32 r = level[(i / 36) % 6], g = level[(i / 6) % 6], b = level[i % 6];
    palette[16 + i] = 0xFF000000u | (r << 16) | (g << 8) | b;
  }
  for (int i = 0; i < 24; i++) {
    u32 v = (u32)(8 + i * 10);
    palette[232 + i] = 0xFF000000u | (v << 16) | (v << 8) | v;
  }
}

static void cell_colors(const struct term_cell *c, u32 *out_fg, u32 *out_bg) {
  u32 fg = (c->attr & TERM_ATTR_FG_SET) ? palette[c->fg] : theme.terminal_fg;
  u32 bg = (c->attr & TERM_ATTR_BG_SET) ? palette[c->bg] : theme.terminal_bg;
  // Bold on colours 0-7 means the bright variant, as on a VT.
  if ((c->attr & TERM_ATTR_BOLD) && (c->attr & TERM_ATTR_FG_SET) && c->fg < 8) {
    fg = palette[c->fg + 8];
  }
  if (c->attr & TERM_ATTR_REVERSE) {
    u32 t = fg;
    fg = bg;
    bg = t;
  }
  *out_fg = fg;
  *out_bg = bg;
}

static struct term_cell *line_at(u64 line) {
  return lines[line % TERM_SCROLLBACK];
}

static bool *wrapped_at(u64 line) {
  return &line_wrapped[line % TERM_SCROLLBACK];
}

static void cells_blank(struct term_cell *l) {
  for (int i = 0; i < TERM_MAX_COLS; i++) {
    l[i].ch = ' ';
    l[i].fg = l[i].bg = 0;
    l[i].attr = 0;
  }
}

static void line_blank(u64 line) {
  cells_blank(line_at(line));
  *wrapped_at(line) = false;
}

// Not derivable from line_next: an erase leaves the cursor a screenful
// above the newest line.
static u64 screen_base = 0;

static u64 live_top(void) {
  return screen_base;
}

static void screen_fit(void) {
  if (cursor_line >= screen_base + (u64)rows) {
    screen_base = cursor_line - (u64)rows + 1;
  }
  // Pull history into a window that outgrew it, but never over the blank
  // lines an erase left below the cursor.
  if (line_next == cursor_line + 1 && screen_base + (u64)rows > line_next) {
    u64 want = (line_next > (u64)rows) ? line_next - (u64)rows : 0;
    if (want < screen_base) {
      screen_base = want;
    }
  }
  if (screen_base < line_first) {
    screen_base = line_first;
  }
  // The alternate screen keeps no lines above its top.
  if (alt_active) {
    line_first = screen_base;
  }
}

static u64 term_view_top(void) {
  return view_follow ? live_top() : view_top;
}

// Brings `line` into existence, blanking it and retiring the oldest
// lines once the ring is full.
static void line_reach(u64 line) {
  for (; line_next <= line;) {
    line_blank(line_next);
    line_next++;
    if (line_next - line_first > TERM_SCROLLBACK) {
      line_first = line_next - TERM_SCROLLBACK;
    }
  }
  // A view parked on a retired line follows the ring.
  if (!view_follow && view_top < line_first) {
    view_top = line_first;
  }
  if (screen_base < line_first) {
    screen_base = line_first;
  }
}

static void line_feed(void);

static void term_putc(char c) {
  if ('\n' == c) {
    wrap_pending = false;
    cursor_col = 0;
    line_feed();
  } else if ('\r' == c) {
    wrap_pending = false;
    cursor_col = 0;
  } else if (8 == c) { // backspace: moves, never erases
    if (wrap_pending) {
      wrap_pending = false;
    } else if (cursor_col > 0) {
      cursor_col--;
    } else if (cursor_line > screen_base) {
      // Never past the top row, or the cursor leaves the window.
      cursor_line--;
      cursor_col = cols - 1;
    }
  } else if ('\t' == c) {
    wrap_pending = false;
    cursor_col = (cursor_col / 8 + 1) * 8;
    if (cursor_col >= cols) {
      cursor_col = cols - 1;
    }
  } else if (c >= 0x20 && c < 0x7F) {
    if (wrap_pending) {
      wrap_pending = false;
      *wrapped_at(cursor_line) = true;
      cursor_col = 0;
      line_feed();
      line_reach(cursor_line);
      screen_fit();
    }
    last_char = c;
    if (cursor_col < TERM_MAX_COLS) {
      struct term_cell *cell = &line_at(cursor_line)[cursor_col];
      *cell = pen;
      cell->ch = c;
    }
    if (cursor_col + 1 >= cols) {
      wrap_pending = true;
    } else {
      cursor_col++;
    }
  } else {
    return; // unprintable, non-newline, non-backspace control byte: ignore
  }

  line_reach(cursor_line);
  screen_fit();
  dirty = true;
}

// Leaves following mode on the way up and rejoins it at the bottom.
static void term_scroll(int rows_delta) {
  // The alternate screen has no history to scroll back into.
  if (alt_active) {
    return;
  }
  u64 top = term_view_top();
  if (rows_delta < 0) {
    u64 back = (u64)(-rows_delta);
    top = (top > line_first + back) ? top - back : line_first;
    view_follow = false;
    view_top = top;
    dirty = true;
    return;
  }
  top += (u64)rows_delta;
  if (top >= live_top()) {
    view_follow = true;
  } else {
    view_top = top;
  }
  dirty = true;
}

static void term_wheel(int notches) {
  int count = notches * TERM_WHEEL_ROWS;
  if (!alt_active) {
    term_scroll(count);
    return;
  }
  for (; count < 0; count++) {
    shell_in_push_arrow('A');
  }
  for (; count > 0; count--) {
    shell_in_push_arrow('B');
  }
}

static void term_view_home(void) {
  if (!view_follow) {
    view_follow = true;
    dirty = true;
  }
}

// Escape sequences address the screen, so cursor positioning goes through
// here.
static u64 screen_top(void) {
  line_reach(live_top() + (u64)rows - 1);
  return live_top();
}

static void term_erase_screen(void) {
  u64 top = screen_top();
  for (int i = 0; i < rows; i++) {
    line_blank(top + (u64)i);
  }
  view_follow = true;
  dirty = true;
}

static void term_font_open(void) {
  if (font) {
    ui_font_close(font);
    font = NULL;
  }

  err_t e;
  if (ERROR_SUCCESS !=
      (e = ui_font_open_fontd(&font_storage, theme.font, theme.font_size))) {
    cell_w = FALLBACK_CELL_W;
    cell_h = FALLBACK_CELL_H;
    LOG("no %s at %dpx from fontd: %s (%d) - drawing with the built-in 8x8 "
        "font\n",
        theme.font, theme.font_size, error_name(e), e);
    return;
  }
  font = &font_storage;
  // The grid assumes a monospace face: one advance for every glyph.
  cell_w = ui_font_advance(font);
  cell_h = ui_font_height(font) + theme.terminal_line_gap;
  glyph_h = ui_font_height(font);
  glyph_y = theme.terminal_line_gap / 2;
  if (cell_w <= 0) {
    cell_w = FALLBACK_CELL_W;
  }
  if (cell_h <= 0) {
    cell_h = FALLBACK_CELL_H;
  }
  text.font = font;
  LOG("%s at %dpx, cell %dx%d\n", theme.font, theme.font_size, cell_w, cell_h);
}

static void fill_rect(u32 *px, u32 width, u32 height, int x0, int y0, int w,
                      int h, u32 color) {
  for (int y = y0; y < y0 + h; y++) {
    if (y < 0 || y >= (int)height) {
      continue;
    }
    for (int x = x0; x < x0 + w; x++) {
      if (x < 0 || x >= (int)width) {
        continue;
      }
      px[(size_t)y * width + (size_t)x] = color;
    }
  }
}

static void fill_cells(u32 *px, u32 width, u32 height, int col, int row,
                       int count, u32 color) {
  int x0 = pad_x + col * cell_w, y0 = pad_y + row * cell_h;
  for (int y = y0; y < y0 + cell_h; y++) {
    if (y < 0 || y >= (int)height) {
      continue;
    }
    for (int x = x0; x < x0 + count * cell_w; x++) {
      if (x < 0 || x >= (int)width) {
        continue;
      }
      px[(size_t)y * width + (size_t)x] = color;
    }
  }
}

// One fill and one string per run of same-coloured cells, not per cell.
static void term_redraw(u32 *px, u32 width, u32 height) {
  for (u32 i = 0; i < width * height; i++) {
    px[i] = theme.terminal_bg;
  }
  u64 top = term_view_top();

  if (font) {
    text.fb = px;
    text.fb_w = (int)width;
    text.fb_h = (int)height;
  }

  char out[TERM_MAX_COLS + 1];
  for (int row = 0; row < rows; row++) {
    u64 line = top + (u64)row;
    if (line >= line_next) {
      break;
    }
    const struct term_cell *src = line_at(line);

    int col = 0;
    for (; col < cols;) {
      u32 fg, bg;
      cell_colors(&src[col], &fg, &bg);
      u8 bold = src[col].attr & TERM_ATTR_BOLD;
      int run = 1;
      for (; col + run < cols;) {
        u32 nfg, nbg;
        cell_colors(&src[col + run], &nfg, &nbg);
        if (nfg != fg || nbg != bg) {
          break;
        }
        if ((src[col + run].attr & TERM_ATTR_BOLD) != bold) {
          break;
        }
        run++;
      }

      if (bg != theme.terminal_bg) {
        fill_cells(px, width, height, col, row, run, bg);
      }

      int last = -1;
      for (int i = 0; i < run; i++) {
        char c = src[col + i].ch;
        out[i] = (c >= ' ' && c <= '~') ? c : ' ';
        if (' ' != out[i]) {
          last = i;
        }
      }
      if (last >= 0) {
        out[last + 1] = '\0';
        if (font) {
          ui_text(&text, pad_x + col * cell_w, pad_y + row * cell_h + glyph_y,
                  out, fg);
          // There is no bold face: the second copy a pixel over thickens
          // every stroke.
          if (bold) {
            ui_text(&text, pad_x + col * cell_w + 1,
                    pad_y + row * cell_h + glyph_y, out, fg);
          }
        } else {
          for (int i = 0; i <= last; i++) {
            if (' ' != out[i]) {
              draw_char(px, width, col + i, row, out[i], fg, bg);
            }
          }
        }
      }
      col += run;
    }
  }

  if (cursor_visible && cursor_line >= top && cursor_line < top + (u64)rows) {
    // As tall as the text, not the line gap. With the keyboard a block,
    // with the character under it in the background colour; without it
    // a dim outline, so only one window looks ready for typing.
    int row = (int)(cursor_line - top);
    int x = pad_x + cursor_col * cell_w;
    int y = pad_y + row * cell_h + glyph_y;
    u32 c = theme.terminal_cursor;
    if (win.focused) {
      fill_rect(px, width, height, x, y, cell_w, glyph_h, c);
      char ch = line_at(cursor_line)[cursor_col].ch;
      if (font && ch > ' ' && ch <= '~') {
        char under[2] = {ch, '\0'};
        ui_text(&text, x, y, under, theme.terminal_bg);
      }
    } else {
      c = theme.color_dim;
      fill_rect(px, width, height, x, y, cell_w, 1, c);
      fill_rect(px, width, height, x, y + glyph_h - 1, cell_w, 1, c);
      fill_rect(px, width, height, x, y, 1, glyph_h, c);
      fill_rect(px, width, height, x + cell_w - 1, y, 1, glyph_h, c);
    }
  }
  drawn_focused = win.focused;
  dirty = false;
}

// --- escape sequences ---
// Questions go over FS_OP_CTL (term_control()), never in-band.

#define CSI_PARAM_MAX 8

static int csi_param[CSI_PARAM_MAX];
static int csi_params;
static char csi_prefix;       // '?', '>', '<' or '=' before the parameters
static bool csi_intermediate; // a byte in 0x20-0x2F before the final one

enum parse_state {
  PARSE_TEXT,
  PARSE_ESC,
  PARSE_ESC_INTERMEDIATE, // ESC ( B and the like: one more byte to drop
  PARSE_CSI,
  PARSE_STRING, // OSC and the like, up to BEL or ST
  PARSE_STRING_ESC,
};

// A window title is the one string kept; a longer one is cut short.
#define STRING_MAX 64

static int parse_state = PARSE_TEXT;
static char str_buf[STRING_MAX];
static size_t str_len;
static char str_kind;

static int csi_arg(int index, int fallback) {
  if (index >= csi_params || csi_param[index] < 0) {
    return fallback;
  }
  return csi_param[index];
}

static void cursor_to(int row, int col) {
  u64 top = screen_top();
  if (row < 0) {
    row = 0;
  }
  if (row >= rows) {
    row = rows - 1;
  }
  if (col < 0) {
    col = 0;
  }
  if (col >= cols) {
    col = cols - 1;
  }
  cursor_line = top + (u64)row;
  cursor_col = col;
  wrap_pending = false;
  view_follow = true;
}

static int cursor_row(void) {
  u64 top = screen_top();
  if (cursor_line < top) {
    return 0;
  }
  return (int)(cursor_line - top);
}

static void erase_cells(u64 line, int from, int to) {
  struct term_cell *l = line_at(line);
  for (int i = from; i <= to && i < TERM_MAX_COLS; i++) {
    l[i] = pen;
    l[i].ch = ' ';
    // Erased cells keep the pen's background but none of its attributes.
    l[i].attr &= (u8)(TERM_ATTR_BG_SET | TERM_ATTR_REVERSE);
  }
}

static bool region_is_screen(void) {
  return 0 == scroll_top && scroll_bottom >= rows - 1;
}

// Moves screen rows [top+n, bottom] up to [top, bottom-n] and blanks the
// rest; region_down() the other way.
static void region_up(int top, int bottom, int n) {
  u64 base = screen_top();
  if (n > bottom - top + 1) {
    n = bottom - top + 1;
  }
  for (int r = top; r <= bottom - n; r++) {
    memcpy(line_at(base + (u64)r), line_at(base + (u64)(r + n)),
           sizeof(lines[0]));
    *wrapped_at(base + (u64)r) = *wrapped_at(base + (u64)(r + n));
  }
  for (int r = bottom - n + 1; r <= bottom; r++) {
    erase_cells(base + (u64)r, 0, TERM_MAX_COLS - 1);
    *wrapped_at(base + (u64)r) = false;
  }
  dirty = true;
}

static void region_down(int top, int bottom, int n) {
  u64 base = screen_top();
  if (n > bottom - top + 1) {
    n = bottom - top + 1;
  }
  for (int r = bottom; r >= top + n; r--) {
    memcpy(line_at(base + (u64)r), line_at(base + (u64)(r - n)),
           sizeof(lines[0]));
    *wrapped_at(base + (u64)r) = *wrapped_at(base + (u64)(r - n));
  }
  for (int r = top; r < top + n; r++) {
    erase_cells(base + (u64)r, 0, TERM_MAX_COLS - 1);
    *wrapped_at(base + (u64)r) = false;
  }
  dirty = true;
}

// Only a narrowed region is handled here: a whole-screen scroll is the
// cursor walking off the bottom, which is what grows the scrollback.
static void line_feed(void) {
  if (!region_is_screen()) {
    int row = (int)(cursor_line - live_top());
    if (row == scroll_bottom) {
      region_up(scroll_top, scroll_bottom, 1);
      return;
    }
    if (row >= rows - 1) {
      return;
    }
  }
  cursor_line++;
}

static void index_down(void) {
  line_feed();
  line_reach(cursor_line);
  screen_fit();
  dirty = true;
}

static void reverse_index(void) {
  int row = cursor_row();
  if (row == scroll_top) {
    region_down(scroll_top, scroll_bottom, 1);
  } else if (row > 0) {
    cursor_line--;
  }
  wrap_pending = false;
  dirty = true;
}

static void insert_cells(int n) {
  struct term_cell *l = line_at(cursor_line);
  if (n > cols - cursor_col) {
    n = cols - cursor_col;
  }
  memmove(&l[cursor_col + n], &l[cursor_col],
          sizeof(l[0]) * (size_t)(cols - cursor_col - n));
  erase_cells(cursor_line, cursor_col, cursor_col + n - 1);
  dirty = true;
}

static void delete_cells(int n) {
  struct term_cell *l = line_at(cursor_line);
  if (n > cols - cursor_col) {
    n = cols - cursor_col;
  }
  memmove(&l[cursor_col], &l[cursor_col + n],
          sizeof(l[0]) * (size_t)(cols - cursor_col - n));
  erase_cells(cursor_line, cols - n, cols - 1);
  dirty = true;
}

static void cursor_save(void) {
  saved_line = cursor_line;
  saved_col = cursor_col;
  saved_pen = pen;
}

static void cursor_restore(bool with_pen) {
  cursor_line = saved_line;
  cursor_col = saved_col;
  if (with_pen) {
    pen = saved_pen;
  }
  wrap_pending = false;
  view_follow = true;
  dirty = true;
}

static void term_fit_grid(void);

// As xterm's mode 1049: the cursor stays where it is on the screen, and
// the pen carries over.
static void alt_screen_enter(void) {
  if (alt_active) {
    return;
  }
  int row = cursor_row();
  memcpy(main_screen.lines, lines, sizeof(lines));
  memcpy(main_screen.wrapped, line_wrapped, sizeof(line_wrapped));
  main_screen.line_first = line_first;
  main_screen.line_next = line_next;
  main_screen.screen_base = screen_base;
  main_screen.cursor_line = cursor_line;
  main_screen.cursor_col = cursor_col;
  main_screen.wrap_pending = wrap_pending;
  main_screen.pen = pen;
  main_screen.saved_line = saved_line;
  main_screen.saved_col = saved_col;
  main_screen.saved_pen = saved_pen;
  main_screen.cols = cols;

  alt_active = true;
  line_first = 0;
  line_next = 0;
  screen_base = 0;
  saved_line = 0;
  saved_col = 0;
  saved_pen = (struct term_cell){.ch = ' '};
  // screen_top() blanks the rows into existence.
  cursor_to(row, cursor_col);
  dirty = true;
}

// The cursor, pen and saved cursor are back where they were on entering.
static void alt_screen_leave(void) {
  if (!alt_active) {
    return;
  }
  memcpy(lines, main_screen.lines, sizeof(lines));
  memcpy(line_wrapped, main_screen.wrapped, sizeof(line_wrapped));
  line_first = main_screen.line_first;
  line_next = main_screen.line_next;
  screen_base = main_screen.screen_base;
  cursor_line = main_screen.cursor_line;
  cursor_col = main_screen.cursor_col;
  wrap_pending = main_screen.wrap_pending;
  pen = main_screen.pen;
  saved_line = main_screen.saved_line;
  saved_col = main_screen.saved_col;
  saved_pen = main_screen.saved_pen;

  alt_active = false;
  // The window may have changed size while the alternate screen was up:
  // from the width the text was wrapped at, term_fit_grid() reflows it.
  cols = main_screen.cols;
  term_fit_grid();
  view_follow = true;
  dirty = true;
}

static void term_reset(void) {
  pen = (struct term_cell){.ch = ' '};
  scroll_top = 0;
  scroll_bottom = rows - 1;
  cursor_visible = true;
  term_erase_screen();
  cursor_to(0, 0);
}

static void sgr_apply(void) {
  if (0 == csi_params) {
    csi_param[0] = 0;
    csi_params = 1;
  }
  for (int i = 0; i < csi_params; i++) {
    int p = csi_arg(i, 0);
    // 38;5;n and 48;5;n consume the parameters after them.
    if ((38 == p || 48 == p) && 5 == csi_arg(i + 1, -1)) {
      int idx = csi_arg(i + 2, 0) & 0xFF;
      if (38 == p) {
        pen.fg = (u8)idx;
        pen.attr |= TERM_ATTR_FG_SET;
      } else {
        pen.bg = (u8)idx;
        pen.attr |= TERM_ATTR_BG_SET;
      }
      i += 2;
      continue;
    }
    if (0 == p) {
      pen.attr = 0;
      pen.fg = pen.bg = 0;
    } else if (1 == p) {
      pen.attr |= TERM_ATTR_BOLD;
    } else if (7 == p) {
      pen.attr |= TERM_ATTR_REVERSE;
    } else if (22 == p) {
      pen.attr &= (u8)~TERM_ATTR_BOLD;
    } else if (27 == p) {
      pen.attr &= (u8)~TERM_ATTR_REVERSE;
    } else if (p >= 30 && p <= 37) {
      pen.fg = (u8)(p - 30);
      pen.attr |= TERM_ATTR_FG_SET;
    } else if (39 == p) {
      pen.attr &= (u8)~TERM_ATTR_FG_SET;
    } else if (p >= 40 && p <= 47) {
      pen.bg = (u8)(p - 40);
      pen.attr |= TERM_ATTR_BG_SET;
    } else if (49 == p) {
      pen.attr &= (u8)~TERM_ATTR_BG_SET;
    } else if (p >= 90 && p <= 97) {
      pen.fg = (u8)(p - 90 + 8);
      pen.attr |= TERM_ATTR_FG_SET;
    } else if (p >= 100 && p <= 107) {
      pen.bg = (u8)(p - 100 + 8);
      pen.attr |= TERM_ATTR_BG_SET;
    }
    // Italic, underline, blink and the rest are dropped.
  }
}

static void csi_dispatch(char final) {
  if (csi_intermediate) {
    return;
  }
  if ('?' == csi_prefix) {
    if (('h' == final || 'l' == final) && 25 == csi_arg(0, 0)) {
      cursor_visible = ('h' == final);
      dirty = true;
    }
    if ('h' == final && 1049 == csi_arg(0, 0)) {
      alt_screen_enter();
    }
    if ('l' == final && 1049 == csi_arg(0, 0)) {
      alt_screen_leave();
    }
    return;
  }
  if (csi_prefix) {
    return;
  }
  int n = csi_arg(0, 1);
  if (n < 1) {
    n = 1;
  }
  int row = cursor_row();
  switch (final) {
  case 'H':
  case 'f':
    cursor_to(csi_arg(0, 1) - 1, csi_arg(1, 1) - 1);
    break;
  case 'A':
    cursor_to(cursor_row() - csi_arg(0, 1), cursor_col);
    break;
  case 'B':
    cursor_to(cursor_row() + csi_arg(0, 1), cursor_col);
    break;
  case 'C':
    cursor_to(cursor_row(), cursor_col + csi_arg(0, 1));
    break;
  case 'D':
    cursor_to(cursor_row(), cursor_col - csi_arg(0, 1));
    break;
  case 'G':
    cursor_to(cursor_row(), csi_arg(0, 1) - 1);
    break;
  case 'd':
    cursor_to(csi_arg(0, 1) - 1, cursor_col);
    break;
  case 'J': {
    int mode = csi_arg(0, 0);
    u64 top = screen_top();
    int row = cursor_row();
    if (2 == mode || 3 == mode) {
      term_erase_screen();
      break;
    }
    if (0 == mode) {
      erase_cells(cursor_line, cursor_col, cols - 1);
      // The text ends here now, so it no longer runs on into the next line.
      *wrapped_at(cursor_line) = false;
      for (int i = row + 1; i < rows; i++) {
        line_blank(top + (u64)i);
      }
    } else {
      for (int i = 0; i < row; i++) {
        line_blank(top + (u64)i);
      }
      erase_cells(cursor_line, 0, cursor_col);
    }
    dirty = true;
    break;
  }
  case 'K': {
    int mode = csi_arg(0, 0);
    if (1 == mode) {
      erase_cells(cursor_line, 0, cursor_col);
    } else if (2 == mode) {
      erase_cells(cursor_line, 0, cols - 1);
      *wrapped_at(cursor_line) = false;
    } else {
      erase_cells(cursor_line, cursor_col, cols - 1);
      *wrapped_at(cursor_line) = false;
    }
    dirty = true;
    break;
  }
  case 'E':
    cursor_to(row + n, 0);
    break;
  case 'F':
    cursor_to(row - n, 0);
    break;
  case 'e':
    cursor_to(row + n, cursor_col);
    break;
  case 'a':
    cursor_to(row, cursor_col + n);
    break;
  case '`':
    cursor_to(row, n - 1);
    break;
  case 'I':
    for (int i = 0; i < n && cursor_col < cols - 1; i++) {
      term_putc('\t');
    }
    break;
  case 'Z':
    for (int i = 0; i < n && cursor_col > 0; i++) {
      cursor_to(row, (cursor_col - 1) / 8 * 8);
    }
    break;
  case 'L':
    if (row >= scroll_top && row <= scroll_bottom) {
      region_down(row, scroll_bottom, n);
      cursor_col = 0;
      wrap_pending = false;
    }
    break;
  case 'M':
    if (row >= scroll_top && row <= scroll_bottom) {
      region_up(row, scroll_bottom, n);
      cursor_col = 0;
      wrap_pending = false;
    }
    break;
  case '@':
    insert_cells(n);
    break;
  case 'P':
    delete_cells(n);
    break;
  case 'X':
    erase_cells(cursor_line, cursor_col, cursor_col + n - 1);
    dirty = true;
    break;
  case 'S':
    region_up(scroll_top, scroll_bottom, n);
    break;
  case 'T':
    // With more parameters this is a mouse-tracking reply, not SD.
    if (csi_params <= 1) {
      region_down(scroll_top, scroll_bottom, n);
    }
    break;
  case 'r': {
    int top = csi_arg(0, 1) - 1;
    int bottom = csi_arg(1, rows) - 1;
    if (bottom >= rows) {
      bottom = rows - 1;
    }
    if (top >= 0 && top < bottom) {
      scroll_top = top;
      scroll_bottom = bottom;
      cursor_to(0, 0);
    }
    break;
  }
  case 'b':
    if (n > TERM_MAX_COLS * TERM_MAX_ROWS) {
      n = TERM_MAX_COLS * TERM_MAX_ROWS;
    }
    for (int i = 0; i < n; i++) {
      term_putc(last_char);
    }
    break;
  case 'm':
    sgr_apply();
    break;
  case 's':
    // With parameters this is xterm's left/right margins, not SCP.
    if (0 == csi_params) {
      cursor_save();
    }
    break;
  case 'u':
    cursor_restore(false);
    break;
  default:
    break;
  }
}

// OSC 0/1/2 set the window title, and this has a window to set it on.
static void string_dispatch(void) {
  str_buf[str_len] = '\0';
  const char *title = str_buf;
  if (']' == str_kind) {
    // "<n>;<text>": icon name and title are the same thing here, and the
    // other OSCs are colour queries and the like.
    char *end;
    long which = strtol(str_buf, &end, 10);
    if (end == str_buf || ';' != *end || which < 0 || which > 2) {
      return;
    }
    title = end + 1;
  } else if ('k' != str_kind) {
    return; // DCS, PM, APC, SOS
  }
  UNUSED(gfx_set_title(&win, title));
}

static void term_feed(char c) {
  switch (parse_state) {
  case PARSE_TEXT:
    if (0x1B == (u8)c) {
      parse_state = PARSE_ESC;
      return;
    }
    term_putc(c);
    return;

  case PARSE_ESC:
    parse_state = PARSE_TEXT;
    if ('[' == c) {
      csi_params = 0;
      csi_prefix = 0;
      csi_intermediate = false;
      csi_param[0] = -1;
      parse_state = PARSE_CSI;
      return;
    }
    if (']' == c || 'k' == c || 'P' == c || 'X' == c || '^' == c || '_' == c) {
      str_kind = c;
      str_len = 0;
      parse_state = PARSE_STRING;
      return;
    }
    if ((u8)c >= 0x20 && (u8)c <= 0x2F) {
      parse_state = PARSE_ESC_INTERMEDIATE;
      return;
    }
    switch (c) {
    case '7':
      cursor_save();
      break;
    case '8':
      cursor_restore(true);
      break;
    case 'D':
      index_down();
      break;
    case 'E':
      cursor_col = 0;
      wrap_pending = false;
      index_down();
      break;
    case 'M':
      reverse_index();
      break;
    case 'c':
      term_reset();
      break;
    default:
      // Anything else is a sequence this terminal does not implement.
      break;
    }
    return;

  case PARSE_ESC_INTERMEDIATE:
    if ((u8)c >= 0x30 && (u8)c <= 0x7E) {
      parse_state = PARSE_TEXT;
    }
    return;

  case PARSE_CSI:
    if ((u8)c >= 0x3C && (u8)c <= 0x3F) {
      if (0 == csi_params) {
        csi_prefix = c;
      }
      return;
    }
    if (c >= '0' && c <= '9') {
      if (0 == csi_params) {
        csi_params = 1;
        csi_param[0] = 0;
      }
      if (csi_param[csi_params - 1] < 0) {
        csi_param[csi_params - 1] = 0;
      }
      csi_param[csi_params - 1] = csi_param[csi_params - 1] * 10 + (c - '0');
      return;
    }
    if (';' == c) {
      if (0 == csi_params) {
        csi_params = 1;
        csi_param[0] = -1;
      }
      if (csi_params < CSI_PARAM_MAX) {
        csi_param[csi_params++] = -1;
      }
      return;
    }
    if ((u8)c >= 0x40 && (u8)c <= 0x7E) {
      csi_dispatch(c);
      parse_state = PARSE_TEXT;
      return;
    }
    if ((u8)c >= 0x20 && (u8)c <= 0x2F) {
      csi_intermediate = true;
    }
    return;

  case PARSE_STRING:
    if (0x07 == (u8)c) {
      string_dispatch();
      parse_state = PARSE_TEXT;
      return;
    }
    if (0x1B == (u8)c) {
      parse_state = PARSE_STRING_ESC;
      return;
    }
    if (str_len < sizeof(str_buf) - 1) {
      str_buf[str_len++] = c;
    }
    return;

  case PARSE_STRING_ESC:
    // ST is ESC backslash; an escape followed by anything else ends
    // the string too rather than leaving the parser stuck in it.
    string_dispatch();
    parse_state = PARSE_TEXT;
    return;

  default:
    parse_state = PARSE_TEXT;
    return;
  }
}

// A displaced waiting reader gets ERROR_READ_WOULD_BLOCK, never 0 bytes:
// to read() 0 is end of input.
static err_t term_shell_read(struct fs_server_request *r) {
  bool eof;
  r->length = shell_in_pop(answer_bytes(r), r->count, &eof);
  if (r->length > 0 || eof) {
    return ERROR_SUCCESS;
  }
  if (fs_server_current_oflags() & O_NONBLOCK) {
    return ERROR_READ_WOULD_BLOCK;
  }
  if (parked_in) {
    fs_server_complete(parked_in, ERROR_READ_WOULD_BLOCK);
  }
  parked_in = r;
  return ERROR_COMPLETES_LATER;
}

static err_t term_shell_write(struct fs_server_request *r) {
  const char *p = r->buf;
  for (size_t i = 0; i < r->count; i++) {
    term_feed(p[i]);
  }
  r->length = r->count;
  return ERROR_SUCCESS;
}

static err_t term_control(struct fs_server_request *r) {
  struct term_ctl req;
  if (r->count < sizeof(req)) {
    return ERROR_INVALID_ARGUMENT;
  }
  memcpy(&req, r->buf, sizeof(req));

  switch (req.op) {
  case TERM_CTL_SIZE: {
    struct term_ctl_size size = {.cols = (u32)cols,
                                 .rows = (u32)rows,
                                 .width = win.width,
                                 .height = win.height};
    memcpy(r->out, &size, sizeof(size));
    r->length = sizeof(size);
    return ERROR_SUCCESS;
  }
  case TERM_CTL_GET_MODE:
    memcpy(r->out, &term_mode, sizeof(term_mode));
    r->length = sizeof(term_mode);
    return ERROR_SUCCESS;
  case TERM_CTL_SET_MODE:
    term_mode = req.a & (TERM_MODE_INTERRUPT | TERM_MODE_EOF);
    return ERROR_SUCCESS;
  default:
    return ERROR_OPERATION_NOT_SUPPORTED;
  }
}

static void term_shutdown(void) {
  LOG("closing\n");

  gfx_close_all();
  exit(0);
}

static void term_interrupt(void) {
  shell_in_drop(shell_in_len);
  term_putc('^');
  term_putc('C');
  err_t e;
  if (ERROR_SUCCESS != (e = sa_signal_send(shell_group, SIGINT))) {
    LOG("could not interrupt sh: %s (%d)\n", error_name(e), e);
  }
}

static void term_shell_closed(int connection) {
  if (shell_child == connection) {
    term_shutdown();
  }
}

static const struct fs_server_ops term_ops = {
    .open = NULL,
    .read = term_shell_read,
    .write = term_shell_write,
    .ctl = term_control,
    .close = term_shell_closed,
};

static bool start_shell(void) {
  int reader, writer;
  if (-1 == channel(&reader, &writer)) {
    LOG("shell: channel() failed: %s (errno %d)\n", strerror(errno), errno);
    return false;
  }

  err_t e;
  if (ERROR_SUCCESS != (e = sa_group_create(&shell_group))) {
    LOG("shell: sa_group_create() failed: %s (%d)\n", error_name(e), e);
    close(reader);
    close(writer);
    return false;
  }

  pid_t pid = fork();
  if (-1 == pid) {
    LOG("shell: fork() failed: %s (errno %d)\n", strerror(errno), errno);
    close(shell_group);
    shell_group = -1;
    close(reader);
    close(writer);
    return false;
  }

  if (0 != pid) {
    close(writer); // now owned by the child
    shell_child = reader;
    LOG("spawned sh, pid=%d\n", pid);
    return true;
  }

  // Before sh can fork, so all it starts inherits the group.
  if (ERROR_SUCCESS != (e = sa_group_attach(shell_group, OD_SELF))) {
    LOG("shell: sa_group_attach() failed: %s (%d)\n", error_name(e), e);
  }
  close(shell_group);

  // channel() and the Wayland connection may hold fds 0-2: close the reader
  // and the connection before the dup2s, and keep the writer if it is now
  // one of stdio.
  close(reader);
  // sh holding our connection would keep the window up after us.
  gfx_close_all();
  dup2(writer, STDIN_FILENO);
  dup2(writer, STDOUT_FILENO);
  // Without fd 2 libc leaves stderr NULL and sh's errors vanish.
  dup2(writer, STDERR_FILENO);
  if (writer > STDERR_FILENO) {
    close(writer);
  }

  // What this terminal emulates, so vim and others send what it understands.
  setenv("TERM", "xterm", 1);
  // A login shell, which reads /etc/profile.
  char *args[] = {"-sh", NULL};
  execv("/bin/sh", args);
  LOG("shell: execv(/bin/sh) failed: %s (errno %d)\n", strerror(errno), errno);
  exit(1);
}

// The ring a resize wraps the text into, copied back over `lines`.
static struct term_cell reflow_lines[TERM_SCROLLBACK][TERM_MAX_COLS];
static bool reflow_wrapped[TERM_SCROLLBACK];

// A space with no background of its own: what a line holds past its text.
static bool cell_is_blank(const struct term_cell *c) {
  if (' ' != c->ch) {
    return false;
  }
  return 0 == (c->attr & (TERM_ATTR_BG_SET | TERM_ATTR_REVERSE));
}

// How far into the text of a logical line that starts at old line `from`
// the cell at `col` of old line `line` is.
static int reflow_offset(u64 from, int old_cols, u64 line, int col) {
  return (int)(line - from) * old_cols + col;
}

// Joins each run of wrapped lines back into the one line of text it was
// written as, and wraps that at `cols`. The cursor, the saved cursor, the
// top of the screen and the view stay on the text they were on.
static void term_reflow(int old_cols) {
  u64 new_cursor_line = line_first;
  int new_cursor_col = 0;
  bool new_wrap_pending = false;
  u64 new_saved_line = line_first;
  int new_saved_col = 0;
  u64 new_screen_base = line_first;
  u64 new_view_top = line_first;

  u64 to = line_first;
  u64 end;
  for (u64 from = line_first; from < line_next; from = end) {
    // The logical line is old lines [from, end).
    end = from + 1;
    for (; end < line_next && *wrapped_at(end - 1); end++)
      ;
    const struct term_cell *last = line_at(end - 1);
    int last_len = old_cols;
    for (; last_len > 0 && cell_is_blank(&last[last_len - 1]); last_len--)
      ;
    int len = reflow_offset(from, old_cols, end - 1, last_len);

    // Cells the new rows must hold: the text, and the cursors past its end.
    int need = len;
    if (cursor_line >= from && cursor_line < end) {
      int at = reflow_offset(from, old_cols, cursor_line, cursor_col);
      new_cursor_line = to + (u64)(at / cols);
      new_cursor_col = at % cols;
      new_wrap_pending = wrap_pending;
      // No longer at the end of a row, the next character goes beside the
      // last one rather than on the next row.
      if (wrap_pending && new_cursor_col < cols - 1) {
        new_cursor_col++;
        new_wrap_pending = false;
      }
      if (at + 1 > need) {
        need = at + 1;
      }
    }
    if (saved_line >= from && saved_line < end) {
      int at = reflow_offset(from, old_cols, saved_line, saved_col);
      new_saved_line = to + (u64)(at / cols);
      new_saved_col = at % cols;
      if (at + 1 > need) {
        need = at + 1;
      }
    }
    if (screen_base >= from && screen_base < end) {
      int at = reflow_offset(from, old_cols, screen_base, 0);
      new_screen_base = to + (u64)(at / cols);
    }
    if (view_top >= from && view_top < end) {
      int at = reflow_offset(from, old_cols, view_top, 0);
      new_view_top = to + (u64)(at / cols);
    }

    int n = (need + cols - 1) / cols;
    if (n < 1) {
      n = 1;
    }
    for (int r = 0; r < n; r++) {
      cells_blank(reflow_lines[(to + (u64)r) % TERM_SCROLLBACK]);
      reflow_wrapped[(to + (u64)r) % TERM_SCROLLBACK] = (r < n - 1);
    }
    for (int i = 0; i < len; i++) {
      u64 dst = (to + (u64)(i / cols)) % TERM_SCROLLBACK;
      reflow_lines[dst][i % cols] =
          line_at(from + (u64)(i / old_cols))[i % old_cols];
    }
    to += (u64)n;
  }

  memcpy(lines, reflow_lines, sizeof(lines));
  memcpy(line_wrapped, reflow_wrapped, sizeof(line_wrapped));
  // A narrower window takes more lines, and the oldest fall out of the ring.
  if (to - line_first > TERM_SCROLLBACK) {
    line_first = to - TERM_SCROLLBACK;
  }
  line_next = to;
  cursor_line = new_cursor_line;
  cursor_col = new_cursor_col;
  wrap_pending = new_wrap_pending;
  saved_line = new_saved_line;
  saved_col = new_saved_col;
  screen_base = new_screen_base;
  view_top = new_view_top;
  if (cursor_line < line_first) {
    cursor_line = line_first;
  }
  if (saved_line < line_first) {
    saved_line = line_first;
  }
  // line_reach() pulls screen_base and view_top up to line_first.
}

static void term_fit_grid(void) {
  int cols_was = cols;
  cols = ((int)win.width - 2 * pad) / cell_w;
  rows = ((int)win.height - 2 * pad) / cell_h;
  if (cols > TERM_MAX_COLS) {
    cols = TERM_MAX_COLS;
  }
  if (rows > TERM_MAX_ROWS) {
    rows = TERM_MAX_ROWS;
  }
  if (cols < 1) {
    cols = 1;
  }
  if (rows < 1) {
    rows = 1;
  }
  pad_x = pad;
  pad_y = pad;
  // The first fit, from main(), has no text laid out yet.
  if (0 != cols_was && cols != cols_was) {
    if (alt_active) {
      // Not reflowed: the program on it redraws it on SIGWINCH. Cells past
      // the new edge stay but are not drawn, and the cursors come in off
      // them.
      if (cursor_col >= cols) {
        cursor_col = cols - 1;
      }
      if (saved_col >= cols) {
        saved_col = cols - 1;
      }
    } else {
      term_reflow(cols_was);
    }
  }
  scroll_top = 0;
  scroll_bottom = rows - 1;
  line_reach(cursor_line);
  screen_fit();
}

// A full-screen program such as vim asks for the size again only when its
// group is sent SIGWINCH.
static void term_refit(void) {
  int cols_was = cols;
  int rows_was = rows;
  term_fit_grid();
  if (cols == cols_was) {
    if (rows == rows_was) {
      return;
    }
  }
  err_t e;
  if (ERROR_SUCCESS != (e = sa_signal_send(shell_group, SIGWINCH))) {
    LOG("could not tell sh the size changed: %s (%d)\n", error_name(e), e);
  }
}

static u64 last_service = 0;

// fs_server drops a watch once it fires.
#define TERM_WATCH_MAX 3
static int watched[TERM_WATCH_MAX];
static int watched_count = 0;
static bool input_ready = false;

static void on_window_ready(int od) {
  input_ready = true;
  for (int i = 0; i < watched_count; i++) {
    if (watched[i] == od) {
      watched[i] = watched[--watched_count];
      return;
    }
  }
}

static void window_watch(void) {
  int ods[TERM_WATCH_MAX];
  int n = gfx_pending_ods(&win, ods, TERM_WATCH_MAX);
  for (int i = 0; i < n && watched_count < TERM_WATCH_MAX; i++) {
    if (fs_server_watch_od(ods[i], on_window_ready)) {
      watched[watched_count++] = ods[i];
    }
  }
}

// Before anything that can consume an event: that closes the reply
// channel, which must not still be registered.
static void window_unwatch(void) {
  for (int i = 0; i < watched_count; i++) {
    fs_server_unwatch_od(watched[i]);
  }
  watched_count = 0;
}

// The watch on THEME_PATH, -1 for none.
static int theme_od = -1;
static bool theme_ready = false;

static void on_theme_ready(int od) {
  (void)od;
  theme_ready = true;
}

static void theme_watch_arm(void) {
  if (-1 == theme_od) {
    return;
  }
  if (!fs_server_watch_od(theme_od, on_theme_ready)) {
    LOG("could not wait for %s to change\n", THEME_PATH);
  }
}

static bool theme_read(struct theme *out, struct theme_msgs *msgs) {
  bool read = theme_load(THEME_PATH, out, msgs);
  for (int i = 0; i < msgs->count; i++) {
    LOG("theme: %s\n", msgs->line[i]);
  }
  if (msgs->dropped > 0) {
    LOG("theme: %d more problems in %s\n", msgs->dropped, THEME_PATH);
  }
  return read;
}

// Cells keep palette indices, so the whole screen takes the new colours.
static void theme_reload(void) {
  bool changed;
  err_t e;
  if (ERROR_SUCCESS != (e = theme_watch_take(theme_od, &changed))) {
    LOG("stopped following %s: %s (%d)\n", THEME_PATH, error_name(e), e);
    sa_close(theme_od);
    theme_od = -1;
  }
  if (!changed) {
    return;
  }
  struct theme_msgs msgs;
  struct theme next;
  // A file missing in the middle of a save keeps the theme there was.
  if (!theme_read(&next, &msgs)) {
    return;
  }
  theme = next;
  pad = theme.terminal_padding;
  palette_init();
  term_font_open();
  term_refit();
  dirty = true;
}

// A held key repeats with no new input, so the window can set a deadline.
static i32 term_wait_ms(void) {
  i32 window_ms = gfx_wait_ms(&win);
  bool waiting = dirty || input_ready;
  if (!waiting && -1 == window_ms) {
    return -1;
  }
  u64 since = uptime_ms() - last_service;
  i32 service_ms = since >= TERM_REPAINT_INTERVAL_MS
                       ? 0
                       : (i32)(TERM_REPAINT_INTERVAL_MS - since);
  if (!waiting && window_ms > service_ms) {
    return window_ms;
  }
  return service_ms;
}

static void term_poll(void) {
  u64 service_now = uptime_ms();
  if (service_now - last_service < TERM_REPAINT_INTERVAL_MS) {
    return;
  }
  last_service = service_now;

  if (!gfx_poll(&win)) {
    term_shutdown();
  }

  if (gfx_take_resized(&win)) {
    term_refit();
    dirty = true;
  }
  // The cursor is drawn differently with and without the keyboard.
  if (win.focused != drawn_focused) {
    dirty = true;
  }

  for (int i = 0; i < TERM_DRAIN_MAX; i++) {
    struct mouse_event ev;
    if (!gfx_next_mouse(&win, &ev)) {
      break;
    }
    if (0 != ev.wheel) {
      term_wheel(ev.wheel);
    }
  }

  for (int i = 0; i < TERM_DRAIN_MAX; i++) {
    struct key_event ev;
    if (!gfx_next_key(&win, &ev)) {
      break;
    }
    if (ev.release) {
      continue;
    }
    // Shift only: the bare paging keys belong to the program running.
    if ((ev.mode & 1) && KEY_PAGE_UP == ev.key) {
      term_scroll(-(rows / 2));
      continue;
    }
    if ((ev.mode & 1) && KEY_PAGE_DOWN == ev.key) {
      term_scroll(rows / 2);
      continue;
    }
    if (KEY_UP == ev.key) {
      shell_in_push_arrow('A');
      term_view_home();
      continue;
    }
    if (KEY_DOWN == ev.key) {
      shell_in_push_arrow('B');
      term_view_home();
      continue;
    }
    char c = ev.c;
    // Ctrl folds a key onto C0, as on any terminal: Ctrl-[ is Escape.
    if ((ev.mode & 4) && c >= '@' && c <= '~' && '`' != c) {
      c &= 0x1F;
    }
    // ps2d reports 0 for a key with no character.
    if (0 == c || 0x7F == (u8)c) {
      continue;
    }
    if (0x03 == c && (term_mode & TERM_MODE_INTERRUPT)) {
      term_interrupt();
      term_view_home();
      continue;
    }
    shell_in_push(&c, 1);
    term_view_home();
  }

  if (dirty) {
    term_redraw(gfx_begin_frame(&win), win.width, win.height);
    gfx_end_frame(&win);
  }
}

// Shown in the grid, where the shell's output follows it.
static void term_puts(const char *s) {
  for (; *s; s++) {
    term_putc(*s);
  }
}

int main(void) {
  LOG("started\n");
  err_t e;
  if (ERROR_SUCCESS != (e = theme_watch(&theme_od))) {
    LOG("not following %s: %s (%d)\n", THEME_PATH, error_name(e), e);
  }
  struct theme_msgs msgs;
  theme_read(&theme, &msgs);
  pad = theme.terminal_padding;

  err_t err = gfx_window_open(GFX_WANT_KEYBOARD | GFX_WANT_MOUSE, &win);
  if (ERROR_SUCCESS != err) {
    LOG("could not open a window: %s (%d)\n", error_name(err), err);
    return 1;
  }
  UNUSED(gfx_set_title(&win, "terminal"));

  palette_init();
  term_font_open();
  term_fit_grid();
  for (u64 i = 0; i < TERM_SCROLLBACK; i++) {
    line_blank(i);
  }
  for (int i = 0; i < msgs.count; i++) {
    term_puts("theme: ");
    term_puts(msgs.line[i]);
    term_puts("\n");
  }
  if (msgs.dropped > 0) {
    char line[64];
    snprintf(line, sizeof(line), "theme: %d more problems in %s\n",
             msgs.dropped, THEME_PATH);
    term_puts(line);
  }

  LOG("got %ux%u frame (%dx%d cells), drawing\n", win.width, win.height, cols,
      rows);
  term_redraw(gfx_begin_frame(&win), win.width, win.height);
  gfx_end_frame(&win);

  int channels[1];
  size_t num_channels = 0;
  if (start_shell()) {
    channels[num_channels++] = shell_child;
  } else {
    LOG("continuing without a shell\n");
  }

  fs_server_set_offsets(FS_SERVER_OFFSETS_STREAM);
  fs_server_set_own_output(FS_OP_READ);
  if (!fs_server_init(channels, num_channels, &term_ops)) {
    LOG("could not start serving the shell\n");
    return 1;
  }
  shell_in_settle();
  term_poll();
  for (;;) {
    if (!input_ready) {
      window_watch();
    }
    theme_watch_arm();
    fs_server_wait(term_wait_ms());
    fs_server_dispatch();
    window_unwatch();
    fs_server_unwatch_od(theme_od);
    if (theme_ready) {
      theme_ready = false;
      theme_reload();
    }
    u64 serviced_before = last_service;
    term_poll();
    if (last_service != serviced_before) {
      input_ready = false;
    }
  }
}
