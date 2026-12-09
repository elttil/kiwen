// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <paths.h>
#include <string.h>
#include <unistd.h>

size_t confstr(int name, char *buf, size_t len) {
  if (_CS_PATH != name) {
    errno = EINVAL;
    return 0;
  }
  const char *value = _PATH_STDPATH;
  size_t size = strlen(value) + 1;
  if (buf && len > 0) {
    size_t n = (len < size) ? len - 1 : size - 1;
    memcpy(buf, value, n);
    buf[n] = '\0';
  }
  return size;
}
