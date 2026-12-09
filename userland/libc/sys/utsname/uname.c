// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

int uname(struct utsname *name) {
  memset(name, 0, sizeof(*name));
  strcpy(name->sysname, "Salsola");
  if (0 != gethostname(name->nodename, sizeof(name->nodename))) {
    strcpy(name->nodename, "salsola");
  }
  strcpy(name->release, "0");
  strcpy(name->version, "0");
  strcpy(name->machine, "x86_64");
  return 0;
}
