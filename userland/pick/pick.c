// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// pick: shows the lines of stdin in a window and prints the one chosen.
// Typing filters them, Up and Down move, Enter prints the selected line and
// exits 0, Escape exits 1.
#include "../libtheme/theme.h"
#include "../libui/backend_gfx.h"

#include <ctype.h>
#include <errno.h>
#include <log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/kpoll.h>
#include <unistd.h>

#define LOG(fmt, ...) logmsg("pick", fmt, ##__VA_ARGS__)

// The window holds this many items under the query, each this many
// characters wide.
#define PICK_ROWS 10
#define PICK_COLUMNS 48
// The query fits in the box beside the prompt and the count.
#define QUERY_MAX (PICK_COLUMNS - 12)

enum outcome { PICK_RUNNING, PICK_CHOSEN, PICK_CANCELLED };

static char *input;
static char **items;
static size_t item_count;
// Indices into `items` of those the query matches: the ones it starts first.
static size_t *shown;
static size_t shown_count;
static size_t selected; // into `shown`
static size_t top;      // the first of `shown` on screen
static char query[QUERY_MAX];
static size_t query_len;

static bool item_add(char *line, size_t *capacity) {
  if (item_count == *capacity) {
    size_t grown = 0 == *capacity ? 64 : 2 * *capacity;
    char **bigger = realloc(items, grown * sizeof(*items));
    if (!bigger) {
      LOG("no memory for %zu items\n", grown);
      return false;
    }
    items = bigger;
    *capacity = grown;
  }
  items[item_count] = line;
  item_count++;
  return true;
}

// Reads stdin to its end. Each non-empty line is an item.
static bool input_read(void) {
  size_t size = 0;
  size_t capacity = 4096;
  input = malloc(capacity);
  if (!input) {
    LOG("no memory for the input\n");
    return false;
  }
  for (;;) {
    if (size + 1 == capacity) {
      char *bigger = realloc(input, 2 * capacity);
      if (!bigger) {
        LOG("no memory for %zu bytes of input\n", 2 * capacity);
        return false;
      }
      input = bigger;
      capacity *= 2;
    }
    ssize_t n = read(STDIN_FILENO, input + size, capacity - size - 1);
    if (-1 == n) {
      LOG("read() failed: %s (errno %d)\n", strerror(errno), errno);
      return false;
    }
    if (0 == n) {
      break;
    }
    size += (size_t)n;
  }
  input[size] = '\0';
  size_t item_capacity = 0;
  for (char *line = input; '\0' != *line;) {
    char *end = strchr(line, '\n');
    if (end) {
      *end = '\0';
    }
    if ('\0' != *line) {
      if (!item_add(line, &item_capacity)) {
        return false;
      }
    }
    if (!end) {
      break;
    }
    line = end + 1;
  }
  shown = malloc((item_count + 1) * sizeof(*shown));
  if (!shown) {
    LOG("no memory for %zu items\n", item_count);
    return false;
  }
  return true;
}

// Where the query starts in `s`, ignoring case, or -1.
static ssize_t match(const char *s) {
  size_t length = strlen(s);
  if (length < query_len) {
    return -1;
  }
  for (size_t at = 0; at + query_len <= length; at++) {
    size_t i = 0;
    for (; i < query_len; i++) {
      if (tolower((unsigned char)s[at + i]) !=
          tolower((unsigned char)query[i])) {
        break;
      }
    }
    if (i == query_len) {
      return (ssize_t)at;
    }
  }
  return -1;
}

static void filter(void) {
  shown_count = 0;
  for (int starts = 1; starts >= 0; starts--) {
    for (size_t i = 0; i < item_count; i++) {
      ssize_t at = match(items[i]);
      if (-1 == at) {
        continue;
      }
      if ((0 == at) != (1 == starts)) {
        continue;
      }
      shown[shown_count] = i;
      shown_count++;
    }
  }
  selected = 0;
  top = 0;
}

static enum outcome key(const struct ui_event *ev) {
  if (UI_EVENT_TEXT == ev->type) {
    if (query_len + 1 < QUERY_MAX) {
      query[query_len] = ev->ch;
      query_len++;
      query[query_len] = '\0';
      filter();
    }
    return PICK_RUNNING;
  }
  switch (ev->key) {
  case UI_KEY_BACKSPACE:
    if (query_len > 0) {
      query_len--;
      query[query_len] = '\0';
      filter();
    }
    break;
  case UI_KEY_UP:
    if (selected > 0) {
      selected--;
    }
    break;
  case UI_KEY_DOWN:
    if (selected + 1 < shown_count) {
      selected++;
    }
    break;
  case UI_KEY_ENTER:
    if (shown_count > 0) {
      return PICK_CHOSEN;
    }
    break;
  case UI_KEY_ESCAPE:
    return PICK_CANCELLED;
  }
  if (selected < top) {
    top = selected;
  }
  if (selected >= top + PICK_ROWS) {
    top = selected - PICK_ROWS + 1;
  }
  return PICK_RUNNING;
}

struct layout {
  int pad;    // round the edge, and between the query and the list
  int row;    // the height of the query and of each item
  int text_y; // from the top of a row to the top of its text
  int radius;
  int width, height;
};

static struct layout layout_of(const struct ui_font *font,
                               const struct theme *theme) {
  struct layout l;
  int line = ui_font_height(font);
  l.pad = line * 3 / 4;
  l.row = line * 3 / 2;
  l.text_y = (l.row - line) / 2;
  l.radius =
      theme->window_radius < l.row / 2 ? theme->window_radius : l.row / 2;
  l.width = 2 * l.pad + 2 * l.pad + PICK_COLUMNS * ui_font_advance(font);
  l.height = l.pad + l.row + l.pad + PICK_ROWS * l.row + l.pad;
  return l;
}

// Draws `s` cut to `columns` characters, with the part the query matched in
// `match_color`.
static void text_draw(struct ui_ctx *ui, int x, int y, const char *s,
                      size_t columns, ui_color color, ui_color match_color) {
  char cut[PICK_COLUMNS + 1];
  size_t length = strlen(s);
  if (length > columns) {
    length = columns;
  }
  memcpy(cut, s, length);
  cut[length] = '\0';
  ssize_t at = match(cut);
  if (-1 == at || 0 == query_len) {
    ui_text(ui, x, y, cut, color);
    return;
  }
  char head[PICK_COLUMNS + 1];
  memcpy(head, cut, (size_t)at);
  head[at] = '\0';
  char part[QUERY_MAX];
  memcpy(part, cut + at, query_len);
  part[query_len] = '\0';
  ui_text(ui, x, y, head, color);
  x += ui_text_width(ui, head);
  ui_text(ui, x, y, part, match_color);
  x += ui_text_width(ui, part);
  ui_text(ui, x, y, cut + at + query_len, color);
}

static void draw(struct ui_ctx *ui, const struct layout *l,
                 const struct theme *theme) {
  int advance = ui_font_advance(ui->font);
  ui_fill(ui, 0, 0, ui->fb_w, ui->fb_h, theme->color_bg);

  int box_w = ui->fb_w - 2 * l->pad;
  ui_fill_round(ui, l->pad, l->pad, box_w, l->row, l->radius,
                theme->color_surface);
  int x = 2 * l->pad;
  int y = l->pad + l->text_y;
  ui_text(ui, x, y, ">", theme->color_accent);
  x += 2 * advance;
  ui_text(ui, x, y, query, theme->color_fg);
  x += ui_text_width(ui, query);
  ui_fill(ui, x + 1, y, 2, ui_font_height(ui->font), theme->color_accent);
  char count[48];
  snprintf(count, sizeof(count), "%zu/%zu", shown_count, item_count);
  ui_text(ui, ui->fb_w - 2 * l->pad - ui_text_width(ui, count), y, count,
          theme->color_dim);

  int list_y = l->pad + l->row + l->pad;
  if (0 == shown_count) {
    ui_text(ui, 2 * l->pad, list_y + l->text_y, "no match", theme->color_dim);
    return;
  }
  for (size_t r = 0; r < PICK_ROWS; r++) {
    size_t i = top + r;
    if (i >= shown_count) {
      break;
    }
    int row_y = list_y + (int)r * l->row;
    ui_color color = theme->color_dim;
    if (i == selected) {
      ui_fill_round(ui, l->pad, row_y, box_w, l->row, l->radius,
                    theme->color_overlay);
      ui_fill(ui, l->pad + l->pad / 2 - 1, row_y + l->row / 4, 3, l->row / 2,
              theme->color_accent);
      color = theme->color_fg;
    }
    text_draw(ui, 2 * l->pad, row_y + l->text_y, items[shown[i]], PICK_COLUMNS,
              color, theme->color_accent);
  }
}

// Sleeps until the compositor sends something or a held key repeats.
static bool input_wait(int kpoll_od, struct gfx_window *win) {
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  size_t n = 0;
  err_t e;
  if (ERROR_SUCCESS != (e = kpoll(kpoll_od, &ev, 1, &n, gfx_wait_ms(win)))) {
    LOG("kpoll failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  return true;
}

static bool watch_compositor(int kpoll_od, struct gfx_window *win) {
  int od;
  if (1 != gfx_pending_ods(win, &od, 1)) {
    LOG("no connection to the compositor\n");
    return false;
  }
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = od;
  ev.mod = KEVENT_ADD_OD;
  ev.flags = KEVENT_CAN_READ;
  err_t e;
  if (ERROR_SUCCESS != (e = kpoll(kpoll_od, &ev, 1, NULL, 0))) {
    LOG("watching the compositor failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  return true;
}

// The window until Enter or Escape, or until the compositor closes it.
static enum outcome run(struct ui_ctx *ui, const struct layout *l,
                        const struct theme *theme, int kpoll_od,
                        struct gfx_window *win) {
  for (;;) {
    if (!ui_begin(ui)) {
      return PICK_CANCELLED;
    }
    struct ui_event ev;
    for (; ui_take_key(ui, &ev);) {
      enum outcome o = key(&ev);
      if (PICK_RUNNING != o) {
        return o;
      }
    }
    draw(ui, l, theme);
    ui_end(ui);
    if (!input_wait(kpoll_od, win)) {
      return PICK_CANCELLED;
    }
  }
}

int main(void) {
  if (!input_read()) {
    return 1;
  }
  filter();

  struct theme theme;
  struct theme_msgs msgs;
  theme_load(THEME_PATH, &theme, &msgs);
  for (int i = 0; i < msgs.count; i++) {
    LOG("theme: %s\n", msgs.line[i]);
  }
  if (msgs.dropped > 0) {
    LOG("theme: %d more problems in %s\n", msgs.dropped, THEME_PATH);
  }

  err_t e;
  struct ui_font font;
  if (ERROR_SUCCESS != (e = ui_font_open(&font, theme.font, theme.font_size))) {
    LOG("could not open %s at %dpx: %s (%d)\n", theme.font, theme.font_size,
        error_name(e), e);
    return 1;
  }
  struct layout l = layout_of(&font, &theme);
  struct gfx_window win;
  if (ERROR_SUCCESS !=
      (e = gfx_window_open_fixed(GFX_WANT_KEYBOARD, (u32)l.width, (u32)l.height,
                                 &win))) {
    LOG("could not open a window: %s (%d)\n", error_name(e), e);
    goto err_font;
  }
  UNUSED(gfx_set_title(&win, "pick"));
  int kpoll_od;
  if (ERROR_SUCCESS != (e = sa_kpoll_create(&kpoll_od))) {
    LOG("kpoll_create failed: %s (%d)\n", error_name(e), e);
    goto err_window;
  }
  if (!watch_compositor(kpoll_od, &win)) {
    goto err_kpoll;
  }
  struct ui_backend backend;
  struct backend_gfx backend_state;
  backend_gfx_init(&backend, &backend_state, &win);
  struct ui_ctx ui;
  ui_init(&ui, backend, &font);

  if (PICK_CHOSEN != run(&ui, &l, &theme, kpoll_od, &win)) {
    goto err_kpoll;
  }
  const char *choice = items[shown[selected]];
  write(STDOUT_FILENO, choice, strlen(choice));
  write(STDOUT_FILENO, "\n", 1);
  sa_close(kpoll_od);
  gfx_window_close(&win);
  ui_font_close(&font);
  return 0;
err_kpoll:
  sa_close(kpoll_od);
err_window:
  gfx_window_close(&win);
err_font:
  ui_font_close(&font);
  return 1;
}
