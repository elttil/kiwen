// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <grp.h>
#include <pwd.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

static struct group entry;
static char *members[2];

static struct group *the_group(void) {
  struct passwd *pw = getpwuid(getuid());
  members[0] = pw ? pw->pw_name : NULL;
  members[1] = NULL;
  entry.gr_name = members[0] ? members[0] : "root";
  entry.gr_passwd = "x";
  entry.gr_gid = getgid();
  entry.gr_mem = members;
  return &entry;
}

struct group *getgrnam(const char *name) {
  struct group *gr = the_group();
  return (name && 0 == strcmp(name, gr->gr_name)) ? gr : NULL;
}

struct group *getgrgid(gid_t gid) {
  struct group *gr = the_group();
  return (gid == gr->gr_gid) ? gr : NULL;
}
