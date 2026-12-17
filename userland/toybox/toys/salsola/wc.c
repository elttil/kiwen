// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
/* wc.c - count lines, words and bytes

USE_WC(NEWTOY(wc, "cwl", TOYFLAG_BIN))

config WC
  bool "wc"
  default y
  help
    usage: wc [-lwc] [FILE...]

    Count lines, words and bytes in each FILE, or in stdin when there is
    none. With more than one FILE, a total follows.

    -l	Show lines
    -w	Show words
    -c	Show bytes

    By default all three are shown.
*/

#define FOR_wc
#include "toys.h"

static void output(const char *str, size_t lines, size_t words, size_t chars) {
  bool add_space = false;
  if (FLAG(l)) {
    printf("%ld", lines);
    add_space = true;
  }

  if (FLAG(w)) {
    if (add_space) {
      putchar(' ');
    }

    printf("%ld", words);
    add_space = true;
  }

  if (FLAG(c)) {
    if (add_space) {
      putchar(' ');
    }

    printf("%ld", chars);
    add_space = true;
  }

  if (str) {
    printf(" %s", str);
  }

  putchar('\n');
}

static void wc(int argc, char **argv) {
  int fd = 0;
  size_t total_chars, total_words, total_lines;
  total_chars = total_words = total_lines = 0;

  if (NULL == *argv) {
    goto read_stdin;
  }

  char buffer[4096 * 2];
  for (; *argv; argv++) {
    int new_word = 1;
    size_t chars = 0, words = chars, lines = chars;

    fd = open(*argv, O_RDONLY, 0);
  read_stdin:
    for (ssize_t rc = 0; (rc = read(fd, buffer, sizeof(buffer))) && -1 != rc;) {
      for (ssize_t i = 0; i < rc; i++) {
        char c = buffer[i];
        if (FLAG(c)) {
          chars++;
        }

        if (FLAG(w)) {
          if (isspace(c)) {
            new_word = 1;
          } else if (new_word) {
            words++;
            new_word = 0;
          }
        }

        if (FLAG(l)) {
          if ('\n' == c) {
            lines++;
          }
        }
      }
    }
    close(fd);
    if (FLAG(l)) {
      total_lines += lines;
    }
    if (FLAG(w)) {
      total_words += words;
    }
    if (FLAG(c)) {
      total_chars += chars;
    }

    output(*argv, lines, words, chars);
    if (NULL == *argv) {
      return; // We read from stdin
    }
  }

  if (argc > 1) {
    output("total", total_lines, total_words, total_chars);
  }
}

void wc_main(void) {
  if (0 == toys.optflags) {
    toys.optflags = FLAG_c | FLAG_w | FLAG_l;
  }

  wc(toys.optc, toys.optargs);
}
