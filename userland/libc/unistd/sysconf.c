// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "../sys/usage/usage_client.h"
#include <errno.h>
#include <limits.h>
#include <unistd.h>

long sysconf(int name) {
  struct usage_system sys;
  switch (name) {
  case _SC_PAGESIZE:
    return 4096;
  case _SC_CLK_TCK:
    return 100;
  case _SC_ARG_MAX:
    return 131072;
  case _SC_CHILD_MAX:
  case _SC_OPEN_MAX:
    return -1; // no fixed limit
  case _SC_PHYS_PAGES:
    return usage_client_system(&sys) ? (long)sys.total_frames : -1;
  case _SC_AVPHYS_PAGES:
    return usage_client_system(&sys) ? (long)sys.free_frames : -1;
  case _SC_NPROCESSORS_CONF:
  case _SC_NPROCESSORS_ONLN:
    return usage_client_system(&sys) ? __builtin_popcountl(sys.cores_online)
                                     : 1;
  case _SC_HOST_NAME_MAX:
    return 64;
  case _SC_LOGIN_NAME_MAX:
    return 32;
  case _SC_LINE_MAX:
    return 2048;
  case _SC_SYMLOOP_MAX:
    return 0;
  case _SC_TTY_NAME_MAX:
    return 32;
  case _SC_VERSION:
    return 200809L;
  default:
    errno = EINVAL;
    return -1;
  }
}
