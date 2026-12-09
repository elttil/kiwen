// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>

static const char name_chars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";

// Replaces the trailing "XXXXXX", or returns false for a bad template.
static bool fill_template(char *template) {
  size_t length = strlen(template);
  if (length < 6 || 0 != strcmp(template + length - 6, "XXXXXX")) {
    return false;
  }
  unsigned char bytes[6];
  randomfill(bytes, sizeof(bytes));
  for (size_t i = 0; i < 6; i++) {
    template[length - 6 + i] = name_chars[bytes[i] % (sizeof(name_chars) - 1)];
  }
  return true;
}

static void reset_template(char *template) {
  memcpy(template + strlen(template) - 6, "XXXXXX", 6);
}

int mkstemp(char *template) {
  for (int attempt = 0; attempt < 100; attempt++) {
    if (!fill_template(template)) {
      errno = EINVAL;
      return -1;
    }
    int fd = open(template, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (-1 != fd || EEXIST != errno) {
      return fd;
    }
    reset_template(template);
  }
  errno = EEXIST;
  return -1;
}

char *mktemp(char *template) {
  for (int attempt = 0; attempt < 100; attempt++) {
    if (!fill_template(template)) {
      errno = EINVAL;
      template[0] = '\0';
      return template;
    }
    struct stat st;
    if (-1 == stat(template, &st)) {
      return template;
    }
    reset_template(template);
  }
  errno = EEXIST;
  template[0] = '\0';
  return template;
}
