// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <mount_table.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <font8x8.h>
#include <sys/gfxproto.h>
#include <sys/termproto.h>
#include <sys/mman.h>
#include <sys/uptime.h>
#include <sys/usage.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"
#include "../libgfx/gfx_client.h"
#include "../libui/backend_gfx.h"

#define LOG(fmt, ...) logmsg("terminal", fmt, ##__VA_ARGS__)

// font8x8 when fontd has no face, the normal state of a clean checkout.
#define FALLBACK_CELL_W 8
#define FALLBACK_CELL_H 8

#define TERM_MENU_SETTINGS 1

#define TERM_FACE "Iosevka-Regular.ttf"
#define TERM_FONT_PX_MIN 8
#define TERM_FONT_PX_MAX 32

// Shortest gap between repaints. term_wait_ms() must wake the loop when it
// is up, or a dirty grid waits for the next input.
#define TERM_REPAINT_INTERVAL_MS 16

#define TERM_MAX_COLS 256
#define TERM_MAX_ROWS 128
#define TERM_DRAIN_MAX 32

// Lines kept, including the ones on screen. A cell is four bytes, so
// this is 256KB.
#define TERM_SCROLLBACK 256

// fg/bg are palette indices, used only when the matching *_SET bit is on;
// otherwise `settings` applies, so the panel recolours unstyled text.
#define TERM_ATTR_BOLD (1 << 0)
#define TERM_ATTR_REVERSE (1 << 1)
#define TERM_ATTR_FG_SET (1 << 2)
#define TERM_ATTR_BG_SET (1 << 3)

struct term_cell {
  char ch;
  u8 fg, bg;
  u8 attr;
};

// Everything the settings panel can change.
struct term_settings {
  int font_px;
  u32 bg, fg, cursor;
};

static struct term_settings settings = {
    .font_px = 15,
    .bg = 0xFF101418,
    .fg = 0xFFD8D8D8,
    .cursor = 0xFF61AFEF,
};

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

// A read of sh's stdin waiting for the next keystroke.
static struct {
  bool active;
  u64 request_id;
  int reply;
  size_t count;
} parked_in;

static void parked_in_answer(void) {
  static char out[SHELL_IN_MAX];
  bool eof;
  size_t n = shell_in_peek(
      out, parked_in.count < sizeof(out) ? parked_in.count : sizeof(out), &eof);
  parked_in.active = false;
  if (fs_server_reply(parked_in.request_id, parked_in.reply, ERROR_SUCCESS, out,
                      n, -1)) {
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
  if (parked_in.active && shell_in_len > 0) {
    parked_in_answer();
  }
  shell_in_settle();
  return len;
}

// font8x8: bitmap[r] is row r, and bit c (LSB first) is column c.
static void draw_char(u32 *px, u32 fb_w, int col, int row, char c, u32 fg,
                      u32 bg) {
  const unsigned char *bitmap = font8x8_basic[(unsigned char)c & 0x7F];
  int ox = col * FALLBACK_CELL_W, oy = row * FALLBACK_CELL_H;
  for (int i = 0; i < FALLBACK_CELL_W * FALLBACK_CELL_H; i++) {
    int bit_row = i / 8;
    int bit_col = i % 8;
    bool set = (bitmap[bit_row] >> bit_col) & 0x1;
    px[(size_t)(oy + bit_row) * fb_w + (size_t)(ox + bit_col)] =
        set ? fg : bg;
  }
}

// xterm's 256 colours: sixteen named, a 6x6x6 cube, twenty-four greys.
static u32 palette[256];

static void palette_init(void) {
  static const u32 base[16] = {
      0xFF000000, 0xFFCD0000, 0xFF00CD00, 0xFFCDCD00,
      0xFF0000EE, 0xFFCD00CD, 0xFF00CDCD, 0xFFE5E5E5,
      0xFF7F7F7F, 0xFFFF0000, 0xFF00FF00, 0xFFFFFF00,
      0xFF5C5CFF, 0xFFFF00FF, 0xFF00FFFF, 0xFFFFFFFF,
  };
  static const u32 level[6] = {0, 95, 135, 175, 215, 255};

  for (int i = 0; i < 16; i++) {
    palette[i] = base[i];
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
  u32 fg = (c->attr & TERM_ATTR_FG_SET) ? palette[c->fg] : settings.fg;
  u32 bg = (c->attr & TERM_ATTR_BG_SET) ? palette[c->bg] : settings.bg;
  // Bold on colours 0-7 means the bright variant, as on a VT.
  if ((c->attr & TERM_ATTR_BOLD) && (c->attr & TERM_ATTR_FG_SET) &&
      c->fg < 8) {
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

static void line_blank(u64 line) {
  struct term_cell *l = line_at(line);
  for (int i = 0; i < TERM_MAX_COLS; i++) {
    l[i].ch = ' ';
    l[i].fg = l[i].bg = 0;
    l[i].attr = 0;
  }
}

// Not derivable from line_next: an erase leaves the cursor a screenful
// above the newest line.
static u64 screen_base = 0;

static u64 live_top(void) { return screen_base; }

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
}

static u64 term_view_top(void) { return view_follow ? live_top() : view_top; }

// Brings `line` into existence, blanking it and retiring the oldest
// lines once the ring is full.
static void line_reach(u64 line) {
  while (line_next <= line) {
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
      (e = ui_font_open_fontd(&font_storage, TERM_FACE, settings.font_px))) {
    cell_w = FALLBACK_CELL_W;
    cell_h = FALLBACK_CELL_H;
    LOG("no %s at %dpx from fontd: %s (%d) - drawing with the built-in 8x8 "
        "font\n",
        TERM_FACE, settings.font_px, error_name(e), e);
    return;
  }
  font = &font_storage;
  // The grid assumes a monospace face: one advance for every glyph.
  cell_w = ui_font_advance(font);
  cell_h = ui_font_height(font);
  if (cell_w <= 0) {
    cell_w = FALLBACK_CELL_W;
  }
  if (cell_h <= 0) {
    cell_h = FALLBACK_CELL_H;
  }
  text.font = font;
  LOG("%s at %dpx, cell %dx%d\n", TERM_FACE, settings.font_px, cell_w,
      cell_h);
}

static void fill_cells(u32 *px, u32 width, u32 height, int col, int row,
                       int count, u32 color) {
  int x0 = col * cell_w, y0 = row * cell_h;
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
    px[i] = settings.bg;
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
    while (col < cols) {
      u32 fg, bg;
      cell_colors(&src[col], &fg, &bg);
      int run = 1;
      while (col + run < cols) {
        u32 nfg, nbg;
        cell_colors(&src[col + run], &nfg, &nbg);
        if (nfg != fg || nbg != bg) {
          break;
        }
        run++;
      }

      if (bg != settings.bg) {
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
          ui_text(&text, col * cell_w, row * cell_h, out, fg);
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
    int cx = cursor_col * cell_w;
    int cy = (int)(cursor_line - top) * cell_h;
    for (int row = cell_h - 2; row < cell_h; row++) {
      for (int col = 0; col < cell_w; col++) {
        int x = cx + col, y = cy + row;
        if (x < 0 || y < 0 || x >= (int)width || y >= (int)height) {
          continue;
        }
        px[(size_t)y * width + (size_t)x] = settings.cursor;
      }
    }
  }
  dirty = false;
}

// --- escape sequences ---
// Questions go over FS_OP_CTL (term_control()), never in-band.

#define CSI_PARAM_MAX 8

static int csi_param[CSI_PARAM_MAX];
static int csi_params;
static char csi_prefix;        // '?', '>', '<' or '=' before the parameters
static bool csi_intermediate; // a byte in 0x20-0x2F before the final one

enum parse_state {
  PARSE_TEXT,
  PARSE_ESC,
  PARSE_ESC_INTERMEDIATE, // ESC ( B and the like: one more byte to drop
  PARSE_CSI,
  PARSE_STRING, // OSC and the like, up to BEL or ST
  PARSE_STRING_ESC,
};

static int parse_state = PARSE_TEXT;
static char str_buf[WM_TITLE_MAX];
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
  }
  for (int r = bottom - n + 1; r <= bottom; r++) {
    erase_cells(base + (u64)r, 0, TERM_MAX_COLS - 1);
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
  }
  for (int r = top; r < top + n; r++) {
    erase_cells(base + (u64)r, 0, TERM_MAX_COLS - 1);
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
    } else {
      erase_cells(cursor_line, cursor_col, cols - 1);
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
    if (']' == c || 'k' == c || 'P' == c || 'X' == c || '^' == c ||
        '_' == c) {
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
      csi_param[csi_params - 1] =
          csi_param[csi_params - 1] * 10 + (c - '0');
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
static err_t term_shell_read(int connection, void *buf, size_t count,
                             size_t offset, size_t *out_len, u64 request_id,
                             int reply) {
  (void)connection;
  (void)offset;
  bool eof;
  *out_len = shell_in_pop(buf, count, &eof);
  if (*out_len > 0 || eof) {
    return ERROR_SUCCESS;
  }
  if (fs_server_current_oflags() & O_NONBLOCK) {
    fs_server_reply(request_id, reply, ERROR_READ_WOULD_BLOCK, NULL, 0, -1);
    return ERROR_READ_WOULD_BLOCK;
  }
  if (parked_in.active) {
    parked_in.active = false;
    fs_server_reply(parked_in.request_id, parked_in.reply,
                    ERROR_READ_WOULD_BLOCK, NULL, 0, -1);
  }
  parked_in.active = true;
  parked_in.request_id = request_id;
  parked_in.reply = reply;
  parked_in.count = count;
  return ERROR_READ_WOULD_BLOCK;
}

static err_t term_shell_write(int connection, const void *buf, size_t count,
                              size_t offset, size_t *out_len, u64 request_id,
                              int reply) {
  (void)connection;
  (void)offset;
  (void)request_id;
  (void)reply;
  const char *p = buf;
  for (size_t i = 0; i < count; i++) {
    term_feed(p[i]);
  }
  *out_len = count;
  return ERROR_SUCCESS;
}

static err_t term_control(int connection, const void *in, size_t in_len,
                          void *out, size_t out_max, size_t *out_len,
                          int *out_od, u64 request_id, int reply) {
  (void)connection;
  (void)out_od;
  (void)request_id;
  (void)reply;
  if (in_len < sizeof(struct term_ctl)) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct term_ctl req;
  memcpy(&req, in, sizeof(req));

  switch (req.op) {
  case TERM_CTL_SIZE: {
    if (out_max < sizeof(struct term_ctl_size)) {
      return ERROR_INVALID_ARGUMENT;
    }
    struct term_ctl_size size = {.cols = (u32)cols,
                                 .rows = (u32)rows,
                                 .width = win.width,
                                 .height = win.height};
    memcpy(out, &size, sizeof(size));
    *out_len = sizeof(size);
    return ERROR_SUCCESS;
  }
  case TERM_CTL_GET_MODE:
    if (out_max < sizeof(term_mode)) {
      return ERROR_INVALID_ARGUMENT;
    }
    memcpy(out, &term_mode, sizeof(term_mode));
    *out_len = sizeof(term_mode);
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

  // Not just win: the settings panel may be open too.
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

  // channel() and the window may hold fds 0-2: close the reader and the
  // window before the dup2s, and keep the writer if it is now one of stdio.
  close(reader);
  // sh holding our window's objects would keep the window up after us.
  // It keeps /graphics/self/, so programs it starts can claim the window.
  gfx_close_all();
  dup2(writer, STDIN_FILENO);
  dup2(writer, STDOUT_FILENO);
  // Without fd 2 libc leaves stderr NULL and sh's errors vanish.
  dup2(writer, STDERR_FILENO);
  if (writer > STDERR_FILENO) {
    close(writer);
  }

  char *args[] = {"sh", NULL};
  execv("/bin/minibox", args);
  LOG("shell: execv(/bin/minibox) failed: %s (errno %d)\n", strerror(errno),
      errno);
  exit(1);
}

static void term_fit_grid(void) {
  cols = (int)(win.width / cell_w);
  rows = (int)(win.height / cell_h);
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
  // Only the column needs clamping: cursor_line is a buffer coordinate.
  if (cursor_col >= cols) {
    cursor_col = cols - 1;
  }
  scroll_top = 0;
  scroll_bottom = rows - 1;
  line_reach(cursor_line);
  screen_fit();
}

// --- the settings panel ---

#define PANEL_W 320
#define PANEL_H 180
#define PANEL_FONT_PX 15

static bool panel_open = false;
static struct gfx_window panel;
static struct backend_gfx panel_backend;
static struct ui_ctx panel_ui;
static struct ui_font panel_font;

static void panel_close(void) {
  if (!panel_open) {
    return;
  }
  panel_open = false;
  gfx_window_close(&panel);
  ui_font_close(&panel_font);
}

static void panel_show(void) {
  if (panel_open) {
    return;
  }
  // Its own size, so the panel's labels do not follow the terminal's.
  err_t e;
  if (ERROR_SUCCESS !=
      (e = ui_font_open_fontd(&panel_font, TERM_FACE, PANEL_FONT_PX))) {
    LOG("no font: %s (%d), so no settings panel - the terminal needs none to "
        "run\n",
        error_name(e), e);
    return;
  }
  if (ERROR_SUCCESS !=
      (e = gfx_window_new(PANEL_W, PANEL_H, GFX_WANT_KEYBOARD | GFX_WANT_MOUSE,
                          &panel))) {
    LOG("could not open a settings window: %s (%d)\n", error_name(e), e);
    ui_font_close(&panel_font);
    return;
  }
  UNUSED(gfx_set_title(&panel, "terminal settings"));

  struct ui_backend backend;
  backend_gfx_init(&backend, &panel_backend, &panel);
  ui_init(&panel_ui, backend, &panel_font);
  panel_open = true;
}

static void panel_set_font_px(int px) {
  if (px < TERM_FONT_PX_MIN || px > TERM_FONT_PX_MAX) {
    return;
  }
  settings.font_px = px;
  term_font_open();
  term_fit_grid();
  dirty = true;
}

static void panel_tick(void) {
  if (!panel_open) {
    return;
  }
  if (!ui_begin(&panel_ui)) {
    // The panel's [X] closes only the panel.
    panel_close();
    return;
  }

  ui_label(&panel_ui, "Font size");
  if (ui_button(&panel_ui, UI_ID, "-")) {
    panel_set_font_px(settings.font_px - 1);
  }
  ui_same_line(&panel_ui);
  char shown[16];
  snprintf(shown, sizeof(shown), "%d px", settings.font_px);
  ui_label_inline(&panel_ui, shown);
  ui_same_line(&panel_ui);
  if (ui_button(&panel_ui, UI_ID, "+")) {
    panel_set_font_px(settings.font_px + 1);
  }
  ui_row_end(&panel_ui);

  ui_spacer(&panel_ui, 8);
  bool changed = ui_hex_field(&panel_ui, UI_ID, "Background", &settings.bg);
  changed |= ui_hex_field(&panel_ui, UI_ID, "Foreground", &settings.fg);
  changed |= ui_hex_field(&panel_ui, UI_ID, "Cursor", &settings.cursor);
  if (changed) {
    dirty = true;
  }

  ui_end(&panel_ui);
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

// The settings panel's window is not watched, so it is polled.
static i32 term_wait_ms(void) {
  if (panel_open) {
    return TERM_REPAINT_INTERVAL_MS;
  }
  if (!dirty && !input_ready) {
    return -1;
  }
  u64 since = uptime_ms() - last_service;
  return since >= TERM_REPAINT_INTERVAL_MS
             ? 0
             : (i32)(TERM_REPAINT_INTERVAL_MS - since);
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

  // Snap wmx's suggested size down to whole cells.
  u32 want_w, want_h;
  if (gfx_take_resize_request(&win, &want_w, &want_h)) {
    u32 snapped_w = (want_w / cell_w) * cell_w;
    u32 snapped_h = (want_h / cell_h) * cell_h;
    if (snapped_w < cell_w) {
      snapped_w = cell_w;
    }
    if (snapped_h < cell_h) {
      snapped_h = cell_h;
    }
    err_t e;
    if (ERROR_SUCCESS !=
        (e = gfx_window_set_size(&win, snapped_w, snapped_h))) {
      LOG("could not take the suggested size: %s (%d)\n", error_name(e), e);
    }
  }

  u32 picked;
  if (gfx_take_menu(&win, &picked) && TERM_MENU_SETTINGS == picked) {
    panel_show();
  }
  panel_tick();

  if (gfx_take_resized(&win)) {
    term_fit_grid();
    dirty = true;
    LOG("resized to %ux%u (%dx%d cells)\n", win.width, win.height, cols, rows);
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

  // Not drawn while another program has claimed the window, but the shell
  // keeps being served: it launched that program.
  if (dirty && win.visible) {
    term_redraw(gfx_begin_frame(&win), win.width, win.height);
    gfx_end_frame(&win);
  }
}

int main(void) {
  LOG("started\n");

  err_t err = gfx_window_open(GFX_WANT_KEYBOARD, &win);
  if (ERROR_SUCCESS != err) {
    LOG("could not open a window: %s (%d)\n", error_name(err), err);
    return 1;
  }
  if (-1 == win.kb_od) {
    LOG("no keyboard stream\n");
    gfx_window_close(&win);
    return 1;
  }
  UNUSED(gfx_set_title(&win, "terminal"));
  // We answer resize suggestions ourselves - see term_poll().
  win.auto_resize = false;
  UNUSED(gfx_add_menu_item(&win, TERM_MENU_SETTINGS, "Terminal settings"));

  palette_init();
  term_font_open();
  term_fit_grid();
  for (u64 i = 0; i < TERM_SCROLLBACK; i++) {
    line_blank(i);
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
    fs_server_wait(term_wait_ms());
    fs_server_dispatch();
    window_unwatch();
    u64 serviced_before = last_service;
    term_poll();
    if (last_service != serviced_before) {
      input_ready = false;
    }
  }
}
