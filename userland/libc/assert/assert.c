// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

int debug_printf(const char *fmt, ...);

void sa_assert_failed(const char *kind, const char *expr, const char *file,
                      int line) {
  fprintf(stderr, "%s failed: %s\n%s : %d\n", kind, expr, file, line);
  exit(1);
  for (;;)
    ;
}

// Prebuilt libstdc++, ncurses and binutils archives still reference this
void aFailed(char *f, int l);
void aFailed(char *f, int l) {
  sa_assert_failed("assert", "?", f, l);
}

void aFailedErrno(const char *expr, const char *f, int l) {
  printf("Assert failed: %s\n", expr);
  printf("%s : %d : errno=%d (%s)\n", f, l, errno, strerror(errno));
  exit(1);
}
