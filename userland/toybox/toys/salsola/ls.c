// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
/* ls.c - list the names in a directory

USE_LS(NEWTOY(ls, 0, TOYFLAG_BIN))

config LS
  bool "ls"
  default y
  help
    usage: ls [DIRECTORY]

    List the names in DIRECTORY, or in the working directory, on one line.
    Names that start with a dot are left out.
*/

#define FOR_ls
#include "toys.h"

void ls_main(void) {
  int list_hidden = 0;
  int newline = 0;
  /*
          for (int ch;-1 != (ch = getopt(argc, argv, "a1"));)
                  switch ((char)ch)
                  {
                  case 'a':
                          list_hidden = 1;
                          break;
                  case '1':
                          newline = 1;
                          break;
                  }*/
  char *path = toys.optargs[0];
  char path_buffer[256];

  if (!path) {
    (void)getcwd(path_buffer, 256);
    path = path_buffer;
  }

  struct dirent **namelist;
  int n;
  if (-1 == (n = scandir(path, &namelist, 0, 0))) {
    perror_exit("scandir");
  }

  int prev = 0;
  for (int i = 0; i < n; i++) {
    if (!list_hidden) {
      if ('.' == *namelist[i]->d_name) {
        continue;
      }
    }

    if (prev) {
      putchar(newline ? '\n' : ' ');
    } else {
      prev = 1;
    }
    printf("%s", namelist[i]->d_name);
  }
  putchar('\n');
  // scandir_sane_free(namelist);
}
