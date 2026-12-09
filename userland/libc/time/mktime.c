// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <time.h>

// Days from 1970-01-01 to the given civil date, by Howard Hinnant's
// days_from_civil: shift the year to start in March so the leap day
// lands at the end of the cycle, which removes the special-casing.
static long long days_from_civil(long long y, unsigned m, unsigned d) {
  y -= m <= 2;
  const long long era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097LL + (long long)doe - 719468LL;
}

static void civil_from_days(long long z, long long *year, unsigned *month,
                            unsigned *day) {
  z += 719468;
  const long long era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = (unsigned)(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const long long y = (long long)yoe + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  *day = doy - (153 * mp + 2) / 5 + 1;
  *month = mp + (mp < 10 ? 3 : -9);
  *year = y + (*month <= 2);
}

// No timezone support anywhere in this libc, so this is UTC - struct
// tm's __tm_gmtoff is ignored, and tm_isdst has no effect.
time_t mktime(struct tm *tm) {
  // Normalise out-of-range fields the way POSIX requires, so callers
  // can do arithmetic like "tm_mday += 40" and get a real date back.
  long long sec = tm->tm_sec;
  long long min = tm->tm_min;
  long long hour = tm->tm_hour;
  long long mday = tm->tm_mday;
  long long mon = tm->tm_mon;
  long long year = (long long)tm->tm_year + 1900;

  min += sec / 60;
  sec %= 60;
  if (sec < 0) {
    sec += 60;
    min--;
  }
  hour += min / 60;
  min %= 60;
  if (min < 0) {
    min += 60;
    hour--;
  }
  mday += hour / 24;
  hour %= 24;
  if (hour < 0) {
    hour += 24;
    mday--;
  }
  year += mon / 12;
  mon %= 12;
  if (mon < 0) {
    mon += 12;
    year--;
  }

  long long days = days_from_civil(year, (unsigned)mon + 1, 1) + (mday - 1);
  time_t t = (time_t)(days * 86400LL + hour * 3600LL + min * 60LL + sec);

  unsigned month, day;
  civil_from_days(days, &year, &month, &day);
  tm->tm_sec = (int)sec;
  tm->tm_min = (int)min;
  tm->tm_hour = (int)hour;
  tm->tm_mday = (int)day;
  tm->tm_mon = (int)month - 1;
  tm->tm_year = (int)(year - 1900);
  // 1970-01-01 was a Thursday.
  long long wd = (days + 4) % 7;
  if (wd < 0) {
    wd += 7;
  }
  tm->tm_wday = (int)wd;
  tm->tm_yday = (int)(days - days_from_civil(year, 1, 1));
  tm->tm_isdst = 0;
  return t;
}
