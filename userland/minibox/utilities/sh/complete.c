// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// Not built with arena.h: matches_add() reallocs.
#include <tb/sv.h>
#include "complete.h"
#include "lexer.h"
#include <dirent.h>
#include <limits.h>
#include <mount_table.h>
#include <path_resolve.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

struct matches {
  char **names;
  size_t count;
  size_t capacity;
};

static bool matches_add(struct matches *m, const char *name) {
  if (m->count == m->capacity) {
    size_t capacity = m->capacity ? m->capacity * 2 : 16;
    char **names = realloc(m->names, capacity * sizeof(char *));
    if (!names) {
      perror("complete");
      return false;
    }
    m->names = names;
    m->capacity = capacity;
  }
  char *copy = strdup(name);
  if (!copy) {
    perror("complete");
    return false;
  }
  m->names[m->count++] = copy;
  return true;
}

static void matches_free(struct matches *m) {
  for (size_t i = 0; i < m->count; i++) {
    free(m->names[i]);
  }
  free(m->names);
}

static bool is_command_position(char previous) {
  return 0 == previous || '|' == previous || '&' == previous;
}

static bool find_word(const char *s, size_t length, size_t *word,
                      bool *command) {
  char previous = 0;
  for (size_t i = 0;;) {
    while (i < length && (' ' == s[i] || '\t' == s[i] || '\r' == s[i])) {
      i++;
    }
    if (i == length) {
      *word = length;
      *command = is_command_position(previous);
      return true;
    }
    size_t start = i;
    if ('#' == s[i]) {
      return false;
    }
    if ('"' == s[i]) {
      const char *close = memchr(s + i + 1, '"', length - i - 1);
      if (!close || (size_t)(close - s) + 1 == length) {
        return false;
      }
      i = (size_t)(close - s) + 1;
    } else if (is_special_char(s[i])) {
      i++;
    } else {
      while (i < length && !is_special_char(s[i])) {
        i++;
      }
      if (i == length) {
        *word = start;
        *command = is_command_position(previous);
        return true;
      }
    }
    previous = s[i - 1];
  }
}

static bool name_is_insertable(const char *name) {
  if ('"' == name[0] || '#' == name[0]) {
    return false;
  }
  for (; *name; name++) {
    if (is_special_char(*name)) {
      return false;
    }
  }
  return true;
}

static void collect_dir(struct matches *m, const char *dir, const char *prefix,
                        size_t prefix_length) {
  DIR *d = opendir(dir);
  if (!d) {
    return;
  }
  bool want_hidden = prefix_length > 0 && '.' == prefix[0];
  struct dirent *e;
  while ((e = readdir(d))) {
    const char *name = e->d_name;
    if (0 == strcmp(name, ".") || 0 == strcmp(name, "..")) {
      continue;
    }
    if ('.' == name[0] && !want_hidden) {
      continue;
    }
    if (0 != strncmp(name, prefix, prefix_length) ||
        !name_is_insertable(name)) {
      continue;
    }
    if (!matches_add(m, name)) {
      break;
    }
  }
  closedir(d);
}

static void collect_commands(struct matches *m, const char *prefix,
                             size_t prefix_length) {
  static const char *const builtins[] = {"cd", "exit", "export"};
  for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++) {
    if (0 == strncmp(builtins[i], prefix, prefix_length)) {
      if (!matches_add(m, builtins[i])) {
        return;
      }
    }
  }

  const char *path = getenv("PATH");
  if (!path) {
    return;
  }
  char dir[PATH_MAX];
  for (const char *p = path; *p;) {
    const char *end = strchr(p, ':');
    if (!end) {
      end = p + strlen(p);
    }
    size_t n = (size_t)(end - p);
    if (n > 0 && n < sizeof(dir)) {
      memcpy(dir, p, n);
      dir[n] = '\0';
      collect_dir(m, dir, prefix, prefix_length);
    }
    p = *end ? end + 1 : end;
  }
}

static int compare_names(const void *a, const void *b) {
  return strcmp(*(char *const *)a, *(char *const *)b);
}

static void matches_sort_unique(struct matches *m) {
  if (0 == m->count) {
    return;
  }
  qsort(m->names, m->count, sizeof(char *), compare_names);
  size_t kept = 1;
  for (size_t i = 1; i < m->count; i++) {
    if (0 == strcmp(m->names[kept - 1], m->names[i])) {
      free(m->names[i]);
      continue;
    }
    m->names[kept++] = m->names[i];
  }
  m->count = kept;
}

static size_t common_prefix_length(const struct matches *m) {
  size_t n = strlen(m->names[0]);
  for (size_t i = 1; i < m->count; i++) {
    size_t j = 0;
    while (j < n && m->names[0][j] == m->names[i][j]) {
      j++;
    }
    n = j;
  }
  return n;
}

static bool is_directory(const char *path) {
  char absolute[PATH_MAX];
  size_t length = path_make_absolute(path, absolute, sizeof(absolute) - 1);
  if (0 != length) {
    const char *rest;
    const struct mount_entry *mount =
        mount_table_resolve_entry(absolute, &rest);
    if (mount && '\0' == *rest) {
      size_t n = strlen(mount->prefix);
      return n > 0 && '/' == mount->prefix[n - 1];
    }
    absolute[length++] = '/';
    for (size_t i = 0; i < mount_table_count(); i++) {
      if (0 == strncmp(mount_table_entry_at(i)->prefix, absolute, length)) {
        return true;
      }
    }
  }
  struct stat st;
  return 0 == stat(path, &st) && S_ISDIR(st.st_mode);
}

static void insert(struct sb *line, const char *s, size_t n) {
  if (sb_append_buffer(line, s, n)) {
    fwrite(s, 1, n, stdout);
  }
}

static void print_columns(const struct matches *m) {
  size_t width = 0;
  for (size_t i = 0; i < m->count; i++) {
    size_t n = strlen(m->names[i]);
    if (n > width) {
      width = n;
    }
  }
  width += 2;

  size_t columns = 80;
  struct winsize ws;
  if (0 == ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) && ws.ws_col > 0) {
    columns = ws.ws_col;
  }
  size_t per_row = columns / width;
  if (0 == per_row) {
    per_row = 1;
  }

  putchar('\n');
  for (size_t i = 0; i < m->count; i++) {
    fputs(m->names[i], stdout);
    if ((i + 1) % per_row == 0 || i + 1 == m->count) {
      putchar('\n');
      continue;
    }
    for (size_t pad = strlen(m->names[i]); pad < width; pad++) {
      putchar(' ');
    }
  }
}

bool complete_line(struct sb *line, bool list) {
  size_t word;
  bool command;
  if (!find_word(line->string, line->length, &word, &command)) {
    return false;
  }
  const char *w = line->string + word;
  size_t w_length = line->length - word;
  if (command && memchr(w, '/', w_length)) {
    command = false;
  }

  struct matches m = {0};
  char dir[PATH_MAX];
  size_t dir_length = 0;
  size_t base_length = w_length;
  if (command) {
    collect_commands(&m, w, w_length);
  } else {
    for (size_t i = w_length; i > 0; i--) {
      if ('/' == w[i - 1]) {
        dir_length = i;
        break;
      }
    }
    if (dir_length >= sizeof(dir)) {
      return false;
    }
    memcpy(dir, w, dir_length);
    dir[dir_length] = '\0';
    base_length = w_length - dir_length;
    collect_dir(&m, dir_length ? dir : ".", w + dir_length, base_length);
  }
  matches_sort_unique(&m);

  bool listed = false;
  if (1 == m.count) {
    const char *name = m.names[0];
    insert(line, name + base_length, strlen(name) - base_length);
    char suffix = ' ';
    char path[PATH_MAX];
    if (!command &&
        (size_t)snprintf(path, sizeof(path), "%s%s", dir, name) <
            sizeof(path) &&
        is_directory(path)) {
      suffix = '/';
    }
    insert(line, &suffix, 1);
  } else if (m.count > 1) {
    size_t common = common_prefix_length(&m);
    if (common > base_length) {
      insert(line, m.names[0] + base_length, common - base_length);
    } else if (list) {
      print_columns(&m);
      listed = true;
    }
  }
  matches_free(&m);
  return listed;
}
