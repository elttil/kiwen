// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <sys/random.h>
#include <unistd.h>

int getentropy(void *buffer, size_t length) {
  if (length > GETENTROPY_MAX) {
    errno = EINVAL;
    return -1;
  }
  randomfill(buffer, (uint32_t)length);
  return 0;
}
