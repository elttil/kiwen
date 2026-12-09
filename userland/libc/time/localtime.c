// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <time.h>

// Identical to gmtime: there is no timezone database and
// __tm_gmtoff is always zero, so local time is UTC here.
struct tm *localtime_r(const time_t *timer, struct tm *out) {
  return gmtime_r(timer, out);
}

struct tm *localtime(const time_t *timer) {
  static struct tm result;
  return gmtime_r(timer, &result);
}
