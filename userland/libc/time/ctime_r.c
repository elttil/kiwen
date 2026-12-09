// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdio.h>
#include <time.h>

char *asctime_r(const struct tm *tm, char *buf) {
  static const char days[7][4] = {"Sun", "Mon", "Tue", "Wed",
                                  "Thu", "Fri", "Sat"};
  static const char months[12][4] = {"Jan", "Feb", "Mar", "Apr",
                                     "May", "Jun", "Jul", "Aug",
                                     "Sep", "Oct", "Nov", "Dec"};
  int wday = (tm->tm_wday >= 0 && tm->tm_wday < 7) ? tm->tm_wday : 0;
  int mon = (tm->tm_mon >= 0 && tm->tm_mon < 12) ? tm->tm_mon : 0;
  // POSIX fixes the buffer at 26 bytes.
  snprintf(buf, 26, "%.3s %.3s%3d %.2d:%.2d:%.2d %d\n", days[wday],
           months[mon], tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec,
           1900 + tm->tm_year);
  return buf;
}

char *asctime(const struct tm *tm) {
  static char buf[26];
  return asctime_r(tm, buf);
}

char *ctime_r(const time_t *clock, char *buf) {
  struct tm tm;
  if (!localtime_r(clock, &tm)) {
    return NULL;
  }
  return asctime_r(&tm, buf);
}

char *ctime(const time_t *clock) {
  static char buf[26];
  return ctime_r(clock, buf);
}
