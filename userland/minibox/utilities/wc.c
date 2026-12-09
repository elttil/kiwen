// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include "include.h"
#include <ctype.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int cmode, wmode, lmode;

static void output(const char *str, size_t lines, size_t words, size_t chars) {
  bool add_space = false;
  if (lmode) {
    printf("%ld", lines);
    add_space = true;
  }

  if (wmode) {
    if (add_space) {
      putchar(' ');
    }

    printf("%ld", words);
    add_space = true;
  }

  if (cmode) {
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
  int fd = fd_stdin;
  size_t total_chars, total_words, total_lines;
  total_chars = total_words = total_lines = 0;

  if (NULL == *argv) {
    goto read_stdin;
  }

  char buffer[4096 * 2];
  FILE *fp;
  for (; *argv; argv++) {
    int new_word = 1;
    size_t chars = 0, words = chars, lines = chars;

    fd = open(*argv, O_RDONLY, 0);
  read_stdin:
    for (ssize_t rc = 0; (rc = read(fd, buffer, sizeof(buffer))) && -1 != rc;) {
      for (ssize_t i = 0; i < rc; i++) {
        char c = buffer[i];
        if (cmode) {
          chars++;
        }

        if (wmode) {
          if (isspace(c)) {
            new_word = 1;
          } else if (new_word) {
            words++;
            new_word = 0;
          }
        }

        if (lmode) {
          if ('\n' == c) {
            lines++;
          }
        }
      }
    }
    close(fd);
    if (lmode) {
      total_lines += lines;
    }
    if (wmode) {
      total_words += words;
    }
    if (cmode) {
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

int wc_main(int argc, char **argv) {
  for (char c; -1 != (c = getopt(argc, argv, "cwl"));) {
    switch (c) {
    case 'c':
      cmode = 1;
      break;
    case 'w':
      wmode = 1;
      break;
    case 'l':
      lmode = 1;
      break;
    default:
      break;
    }
  }
  argc -= optind;
  argv += optind;

  if (!(lmode || cmode || wmode)) {
    cmode = wmode = lmode = 1;
  }

  wc(argc, argv);
  return 0;
}
