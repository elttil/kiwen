// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "ui_window.h"

#include <stdlib.h>
#include <string.h>

static bool parse_size(const char *s, int *out) {
  if (!s || !*s) {
    return false;
  }
  char *end;
  long v = strtol(s, &end, 10);
  if (*end || v <= 0 || v > 65535) {
    return false;
  }
  *out = (int)v;
  return true;
}

// Matches "--name=value" or "--name value". Returns how many argv entries the
// option used, 0 if `arg` is not this option.
static int match(const char *name, char **argv, int i, int argc,
                 const char **value) {
  size_t n = strlen(name);
  const char *arg = argv[i];
  if (0 != strncmp(arg, name, n)) {
    return 0;
  }
  if ('=' == arg[n]) {
    *value = arg + n + 1;
    return 1;
  }
  if ('\0' == arg[n]) {
    *value = (i + 1 < argc) ? argv[i + 1] : NULL;
    return 2;
  }
  return 0;
}

bool ui_window_parse_args(struct ui_window_opts *opts, int *argc,
                          char **argv) {
  int kept = 1;
  int i = 1;
  for (; i < *argc; i++) {
    if (0 == strcmp(argv[i], "--")) {
      break;
    }
    const char *value = NULL;
    int used = match("--width", argv, i, *argc, &value);
    int *target = &opts->width;
    if (0 == used) {
      used = match("--height", argv, i, *argc, &value);
      target = &opts->height;
    }
    if (0 == used) {
      argv[kept++] = argv[i];
      continue;
    }
    if (!parse_size(value, target)) {
      return false;
    }
    i += used - 1;
  }
  for (; i < *argc; i++) {
    argv[kept++] = argv[i];
  }
  argv[kept] = NULL;
  *argc = kept;
  return true;
}
