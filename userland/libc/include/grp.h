// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef GRP_H
#define GRP_H
#ifdef __cplusplus
extern "C" {
#endif
#include <sys/types.h>

struct group {
  char *gr_name;
  char *gr_passwd;
  gid_t gr_gid;
  char **gr_mem;
};

// One group, the one getgid() reports, with the one user in it.
struct group *getgrnam(const char *name);
struct group *getgrgid(gid_t gid);

// Accepts only an empty list or {0}.
int setgroups(size_t size, const gid_t *list);

#ifdef __cplusplus
}
#endif
#endif // GRP_H
