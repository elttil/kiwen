// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <time.h>
#include <unistd.h>

int usleep(unsigned int useconds) {
  struct timespec ts = {.tv_sec = (time_t)(useconds / 1000000),
                        .tv_nsec = (long)(useconds % 1000000) * 1000};
  nanosleep(&ts, NULL);
  return 0;
}
