// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <getopt.h>
#include <string.h>

// Long options on top of getopt(): anything that is not "--name" is
// handed to it unchanged.
int getopt_long(int argc, char *const *argv, const char *optstring,
                const struct option *longopts, int *longindex) {
  if (optind >= argc || !argv[optind]) {
    return -1;
  }

  const char *arg = argv[optind];
  if ('-' != arg[0] || '-' != arg[1]) {
    return getopt(argc, argv, optstring);
  }
  if ('\0' == arg[2]) {
    optind++; // a bare "--" ends the options
    return -1;
  }

  const char *name = arg + 2;
  const char *eq = strchr(name, '=');
  size_t len = eq ? (size_t)(eq - name) : strlen(name);

  for (int i = 0; longopts && longopts[i].name; i++) {
    if (strlen(longopts[i].name) != len ||
        0 != strncmp(longopts[i].name, name, len)) {
      continue;
    }
    optind++;
    if (longindex) {
      *longindex = i;
    }
    optarg = NULL;
    if (required_argument == longopts[i].has_arg) {
      if (eq) {
        optarg = (char *)eq + 1;
      } else if (optind < argc) {
        optarg = argv[optind++];
      } else {
        optopt = longopts[i].val;
        return '?';
      }
    } else if (optional_argument == longopts[i].has_arg && eq) {
      optarg = (char *)eq + 1;
    }
    if (longopts[i].flag) {
      *longopts[i].flag = longopts[i].val;
      return 0;
    }
    return longopts[i].val;
  }

  optind++;
  optopt = 0;
  return '?';
}
