// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int opterr = 1;
int optind = 1;
int optopt;
char *optarg;

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/getopt.html
int getopt(int argc, char *const *argv, const char *optstring) {
  // pos indexes the next option character in argv[pos_ind]
  static int pos;
  static int pos_ind;
  if (0 == optind) {
    optind = 1;
  }
  if (optind != pos_ind) {
    pos = 0;
  }
  if (optind >= argc || !argv[optind]) {
    return -1;
  }
  const char *arg = argv[optind];
  if (0 == pos) {
    if ('-' != arg[0] || '\0' == arg[1]) {
      return -1;
    }
    if (0 == strcmp(arg, "--")) {
      optind++;
      return -1;
    }
    pos = 1;
    pos_ind = optind;
  }

  bool quiet = ':' == optstring[0];
  char c = arg[pos++];
  bool last = '\0' == arg[pos];
  optopt = c;
  const char *p = ':' == c ? NULL : strchr(optstring, c);
  if (!p) {
    if (last) {
      optind++;
    }
    if (opterr && !quiet) {
      fprintf(stderr, "%s: illegal option -- %c\n", argv[0], c);
    }
    return '?';
  }
  if (':' != p[1]) {
    if (last) {
      optind++;
    }
    return c;
  }
  optind++;
  if (!last) {
    optarg = (char *)arg + pos;
    return c;
  }
  if (optind >= argc) {
    if (quiet) {
      return ':';
    }
    if (opterr) {
      fprintf(stderr, "%s: option requires an argument -- %c\n", argv[0], c);
    }
    return '?';
  }
  optarg = argv[optind++];
  return c;
}
