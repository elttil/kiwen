// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <stdio.h>

int nop_compar(const struct dirent **d1, const struct dirent **d2) {
  (void)d1;
  (void)d2;
  return 0;
}

int scandir(const char *dir, struct dirent ***namelist,
            int (*sel)(const struct dirent *),
            int (*compar)(const struct dirent **, const struct dirent **)) {
  if (!compar) {
    compar = nop_compar;
  }

  DIR *d = opendir(dir);
  if (!d) {
    return -1;
  }
  struct dirent **list = NULL;
  struct dirent *e;
  int rc = 0;
  for (; (e = readdir(d));) {
    if (sel) {
      if (!sel(e)) {
        continue;
      }
    }
    struct dirent *p = malloc(sizeof(struct dirent));
    struct dirent **new_list =
        p ? realloc(list, (rc + 1) * sizeof(struct dirent *)) : NULL;
    if (!new_list) {
      free(p);
      for (int i = 0; i < rc; i++) {
        free(list[i]);
      }
      free(list);
      closedir(d);
      return -1;
    }
    memcpy(p, e, sizeof(struct dirent));
    list = new_list;
    list[rc] = p;
    rc++;
  }
  *namelist = list;
  closedir(d);
  return rc;
}
