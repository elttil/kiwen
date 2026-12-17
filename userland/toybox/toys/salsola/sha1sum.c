// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
/* sha1sum.c - print the SHA-1 hash of each file

USE_SHA1SUM(NEWTOY(sha1sum, 0, TOYFLAG_BIN))

config SHA1SUM
  bool "sha1sum"
  default y
  help
    usage: sha1sum [FILE...]

    Print each FILE's name and its SHA-1 hash. With no FILE, or for a FILE
    named "-", hash stdin.
*/

#define FOR_sha1sum
#include "toys.h"
#include <tb/sha1.h>

static int sha1_hash_file(const char *name, int fd) {
  SHA1_CTX ctx;
  SHA1_Init(&ctx);

  for (;;) {
    char buffer[4096];
    int rc = read(fd, buffer, 4096);
    if (-1 == rc) {
      perror("read");
      return 0;
    }
    if (0 == rc) {
      break;
    }
    SHA1_Update(&ctx, buffer, rc);
  }
  unsigned char digest[SHA1_LEN];
  SHA1_Final(&ctx, digest);

  printf("%s: ", name);
  for (int i = 0; i < SHA1_LEN; i++) {
    printf("%02x", digest[i]);
  }
  printf("\n");
  return 1;
}

void sha1sum_main(void) {
  int fd = STDIN_FILENO;

  // If no file operands are specified, the standard input shall be
  // used.
  if (0 == toys.optc) {
    if (!sha1_hash_file("-", 0)) {
      toys.exitval = 1;
    }
    return;
  }

  for (char **argv = toys.optargs; *argv; argv++) {
    if (0 == strcmp(*argv, "-")) {
      if (!sha1_hash_file("-", 0)) {
        toys.exitval = 1;
        return;
      }
      continue;
    }

    if (-1 == (fd = open(*argv, O_RDONLY, 0))) {
      perror(*argv);
      toys.exitval = 1;
      return;
    }
    if (!sha1_hash_file(*argv, fd)) {
      toys.exitval = 1;
      return;
    }
    close(fd);
  }
}
