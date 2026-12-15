// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "theme.h"

#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define LINE_MAX_LEN 256
#define LENGTH_MAX 1000

enum kind { KIND_COLOR, KIND_LENGTH, KIND_TEXT };

struct key {
  const char *name;
  enum kind kind;
  size_t offset;
  // A key that appears earlier in `keys`, or NULL to use `value`.
  const char *fallback;
  uint32_t value;
  int32_t min, max; // KIND_LENGTH; KIND_TEXT's max is its buffer's size
};

#define COLOR(name, field, fallback, value)                                    \
  {name, KIND_COLOR, offsetof(struct theme, field), fallback, value, 0, 0}
#define LENGTH(name, field, value, min)                                        \
  {name, KIND_LENGTH, offsetof(struct theme, field), NULL, value,              \
   min,  LENGTH_MAX}
#define LENGTH_RANGE(name, field, value, min, max)                             \
  {name, KIND_LENGTH, offsetof(struct theme, field), NULL, value, min, max}
#define LENGTH_FROM(name, field, fallback)                                     \
  {name, KIND_LENGTH, offsetof(struct theme, field), fallback, 0, 1, LENGTH_MAX}
#define TEXT(name, field)                                                      \
  {name, KIND_TEXT, offsetof(struct theme, field),     NULL,                   \
   0,    0,         sizeof(((struct theme *)0)->field)}

static const struct key keys[] = {
    COLOR("color.bg", color_bg, NULL, 0xff101418),
    COLOR("color.surface", color_surface, NULL, 0xff1c2026),
    COLOR("color.overlay", color_overlay, NULL, 0xff3a3f46),
    COLOR("color.fg", color_fg, NULL, 0xffd8d8d8),
    COLOR("color.dim", color_dim, NULL, 0xff8a8f96),
    COLOR("color.accent", color_accent, NULL, 0xff61afef),

    TEXT("font", font),
    LENGTH("font.size", font_size, 14, 1),

    COLOR("desktop", desktop, "color.bg", 0),
    TEXT("wallpaper", wallpaper),

    LENGTH("window.gap.inner", window_gap_inner, 0, 0),
    LENGTH("window.gap.outer", window_gap_outer, 0, 0),
    LENGTH("window.border", window_border, 1, 0),
    LENGTH("window.radius", window_radius, 0, 0),
    LENGTH("window.shadow", window_shadow, 0, 0),
    LENGTH_RANGE("window.shadow.opacity", window_shadow_opacity, 40, 0, 100),
    LENGTH_RANGE("window.dim", window_dim, 0, 0, 100),
    COLOR("window.border.focus", window_border_focus, "color.accent", 0),
    COLOR("window.border.normal", window_border_normal, "color.overlay", 0),

    LENGTH("bar.margin", bar_margin, 0, 0),
    LENGTH("bar.radius", bar_radius, 0, 0),
    LENGTH_FROM("bar.font.size", bar_font_size, "font.size"),
    LENGTH("bar.border", bar_border, 1, 0),
    LENGTH_RANGE("bar.clock.seconds", bar_clock_seconds, 1, 0, 1),
    LENGTH_RANGE("bar.workspaces.empty", bar_workspaces_empty, 1, 0, 1),
    LENGTH("bar.padding.x", bar_padding_x, 6, 0),
    LENGTH("bar.padding.y", bar_padding_y, 3, 0),
    LENGTH("bar.spacing", bar_spacing, 0, 0),
    LENGTH("bar.pill.radius", bar_pill_radius, 0, 0),
    COLOR("bar.bg", bar_bg, "color.surface", 0),
    COLOR("bar.fg", bar_fg, "color.dim", 0),
    COLOR("bar.current.bg", bar_current_bg, "color.accent", 0),
    COLOR("bar.current.fg", bar_current_fg, "color.bg", 0),
    COLOR("bar.occupied.bg", bar_occupied_bg, "color.overlay", 0),
    COLOR("bar.occupied.fg", bar_occupied_fg, "color.fg", 0),
    COLOR("bar.empty.fg", bar_empty_fg, "bar.fg", 0),
    COLOR("bar.time.fg", bar_time_fg, "color.fg", 0),
    COLOR("bar.border.color", bar_border_color, "window.border.normal", 0),

    LENGTH("terminal.padding", terminal_padding, 0, 0),
    LENGTH("terminal.line.gap", terminal_line_gap, 0, 0),
    COLOR("terminal.bg", terminal_bg, "color.bg", 0),
    COLOR("terminal.fg", terminal_fg, "color.fg", 0),
    COLOR("terminal.cursor", terminal_cursor, "color.accent", 0),
    COLOR("terminal.color0", terminal_colors[0], NULL, 0xff000000),
    COLOR("terminal.color1", terminal_colors[1], NULL, 0xffcd0000),
    COLOR("terminal.color2", terminal_colors[2], NULL, 0xff00cd00),
    COLOR("terminal.color3", terminal_colors[3], NULL, 0xffcdcd00),
    COLOR("terminal.color4", terminal_colors[4], NULL, 0xff0000ee),
    COLOR("terminal.color5", terminal_colors[5], NULL, 0xffcd00cd),
    COLOR("terminal.color6", terminal_colors[6], NULL, 0xff00cdcd),
    COLOR("terminal.color7", terminal_colors[7], NULL, 0xffe5e5e5),
    COLOR("terminal.color8", terminal_colors[8], NULL, 0xff7f7f7f),
    COLOR("terminal.color9", terminal_colors[9], NULL, 0xffff0000),
    COLOR("terminal.color10", terminal_colors[10], NULL, 0xff00ff00),
    COLOR("terminal.color11", terminal_colors[11], NULL, 0xffffff00),
    COLOR("terminal.color12", terminal_colors[12], NULL, 0xff5c5cff),
    COLOR("terminal.color13", terminal_colors[13], NULL, 0xffff00ff),
    COLOR("terminal.color14", terminal_colors[14], NULL, 0xff00ffff),
    COLOR("terminal.color15", terminal_colors[15], NULL, 0xffffffff),

    COLOR("ui.window", ui_window, "color.surface", 0),
    COLOR("ui.text", ui_text, "color.fg", 0),
    COLOR("ui.text.dim", ui_text_dim, "color.dim", 0),
    COLOR("ui.control", ui_control, "color.overlay", 0),
    COLOR("ui.control.hot", ui_control_hot, "color.overlay", 0),
    COLOR("ui.control.active", ui_control_active, "color.bg", 0),
    COLOR("ui.bevel.light", ui_bevel_light, "color.overlay", 0),
    COLOR("ui.bevel.dark", ui_bevel_dark, "color.bg", 0),
    COLOR("ui.focus", ui_focus, "color.accent", 0),
};

#define NKEYS ((int)(sizeof(keys) / sizeof(*keys)))
#define DEFAULT_FONT "OpenMono-Regular.ttf"
#define DEFAULT_WALLPAPER "/share/wallpaper.jpg"

static void msg(struct theme_msgs *msgs, const char *fmt, ...) {
  if (THEME_MSG_MAX == msgs->count) {
    msgs->dropped++;
    return;
  }
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msgs->line[msgs->count], THEME_MSG_LEN, fmt, ap);
  va_end(ap);
  msgs->count++;
}

static int key_find(const char *name, size_t length) {
  for (int i = 0; i < NKEYS; i++) {
    if (length != strlen(keys[i].name)) {
      continue;
    }
    if (0 == memcmp(keys[i].name, name, length)) {
      return i;
    }
  }
  return -1;
}

static bool hex_digit(char c, uint32_t *out) {
  if (c >= '0' && c <= '9') {
    *out = (uint32_t)(c - '0');
    return true;
  }
  if (c >= 'a' && c <= 'f') {
    *out = (uint32_t)(c - 'a' + 10);
    return true;
  }
  if (c >= 'A' && c <= 'F') {
    *out = (uint32_t)(c - 'A' + 10);
    return true;
  }
  return false;
}

// #rrggbb
static bool parse_color(const char *s, size_t length, uint32_t *out) {
  if (7 != length) {
    return false;
  }
  if ('#' != s[0]) {
    return false;
  }
  uint32_t v = 0;
  for (size_t i = 1; i < length; i++) {
    uint32_t d;
    if (!hex_digit(s[i], &d)) {
      return false;
    }
    v = v << 4 | d;
  }
  *out = 0xff000000u | v;
  return true;
}

static bool parse_length(const char *s, size_t length, int32_t min, int32_t max,
                         int32_t *out) {
  if (0 == length) {
    return false;
  }
  int32_t v = 0;
  for (size_t i = 0; i < length; i++) {
    if (s[i] < '0' || s[i] > '9') {
      return false;
    }
    v = v * 10 + (s[i] - '0');
    if (v > max) {
      return false;
    }
  }
  if (v < min) {
    return false;
  }
  *out = v;
  return true;
}

static bool is_space(char c) {
  return ' ' == c || '\t' == c || '\r' == c || '\n' == c;
}

// [*start, *end) without the spaces around it.
static void trim(const char **start, const char **end) {
  for (; *start < *end && is_space(**start);) {
    (*start)++;
  }
  for (; *end > *start && is_space((*end)[-1]);) {
    (*end)--;
  }
}

static void parse_line(const char *path, int number, const char *line,
                       struct theme *out, bool *set, struct theme_msgs *msgs) {
  const char *start = line;
  const char *end = line + strlen(line);
  trim(&start, &end);
  if (start == end) {
    return;
  }
  if ('#' == *start) {
    return;
  }
  const char *equals = memchr(start, '=', (size_t)(end - start));
  if (!equals) {
    msg(msgs, "%s:%d: no '=' in the line", path, number);
    return;
  }
  const char *name = start;
  const char *name_end = equals;
  trim(&name, &name_end);
  const char *value = equals + 1;
  const char *value_end = end;
  trim(&value, &value_end);
  size_t name_length = (size_t)(name_end - name);
  size_t value_length = (size_t)(value_end - value);

  int i = key_find(name, name_length);
  if (-1 == i) {
    msg(msgs, "%s:%d: no key '%.*s'", path, number, (int)name_length, name);
    return;
  }
  char *field = (char *)out + keys[i].offset;
  switch (keys[i].kind) {
  case KIND_COLOR:
    if (!parse_color(value, value_length, (uint32_t *)field)) {
      msg(msgs, "%s:%d: %s wants a colour as #rrggbb, not '%.*s'", path, number,
          keys[i].name, (int)value_length, value);
      return;
    }
    break;
  case KIND_LENGTH:
    if (!parse_length(value, value_length, keys[i].min, keys[i].max,
                      (int32_t *)field)) {
      msg(msgs, "%s:%d: %s wants a whole number from %d to %d, not '%.*s'",
          path, number, keys[i].name, keys[i].min, keys[i].max,
          (int)value_length, value);
      return;
    }
    break;
  case KIND_TEXT:
    if (0 == value_length || value_length >= (size_t)keys[i].max) {
      msg(msgs, "%s:%d: %s wants 1 to %d characters", path, number,
          keys[i].name, keys[i].max - 1);
      return;
    }
    memcpy(field, value, value_length);
    field[value_length] = '\0';
    break;
  default:
    assert(0);
  }
  set[i] = true;
}

static bool parse_file(const char *path, struct theme *out, bool *set,
                       struct theme_msgs *msgs) {
  FILE *f = fopen(path, "r");
  if (!f) {
    msg(msgs, "%s: %s (errno %d)", path, strerror(errno), errno);
    return false;
  }
  char line[LINE_MAX_LEN];
  for (int number = 1; fgets(line, sizeof(line), f); number++) {
    size_t length = strlen(line);
    if ('\n' != line[length - 1] && !feof(f)) {
      msg(msgs, "%s:%d: longer than %d characters", path, number,
          LINE_MAX_LEN - 2);
      int c;
      do {
        c = fgetc(f);
      } while (EOF != c && '\n' != c);
      continue;
    }
    parse_line(path, number, line, out, set, msgs);
  }
  fclose(f);
  return true;
}

bool theme_load(const char *path, struct theme *out, struct theme_msgs *msgs) {
  bool set[NKEYS];
  memset(set, 0, sizeof(set));
  memset(out, 0, sizeof(*out));
  memset(msgs, 0, sizeof(*msgs));
  strcpy(out->font, DEFAULT_FONT);
  strcpy(out->wallpaper, DEFAULT_WALLPAPER);
  bool opened = parse_file(path, out, set, msgs);
  for (int i = 0; i < NKEYS; i++) {
    if (set[i]) {
      continue;
    }
    char *field = (char *)out + keys[i].offset;
    if (KIND_TEXT == keys[i].kind) {
      continue;
    }
    if (!keys[i].fallback) {
      if (KIND_COLOR == keys[i].kind) {
        *(uint32_t *)field = keys[i].value;
      } else {
        *(int32_t *)field = (int32_t)keys[i].value;
      }
      continue;
    }
    int from = key_find(keys[i].fallback, strlen(keys[i].fallback));
    assert(from >= 0);
    assert(from < i);
    assert(keys[from].kind == keys[i].kind);
    memcpy(field, (char *)out + keys[from].offset, sizeof(uint32_t));
  }
  return opened;
}
