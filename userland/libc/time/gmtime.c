// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <time.h>

// Inverse of days_from_civil(), by the same March-based year shift.
static void civil_from_days(long long z, int *year, unsigned *month,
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
  *year = (int)(y + (*month <= 2));
}

static long long days_from_civil(long long y, unsigned m, unsigned d) {
  y -= m <= 2;
  const long long era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097LL + (long long)doe - 719468LL;
}

// No timezone support, so gmtime_r and localtime_r are the same conversion.
struct tm *gmtime_r(const time_t *timer, struct tm *out) {
  long long t = (long long)*timer;
  long long days = t / 86400;
  long long rem = t % 86400;
  if (rem < 0) {
    rem += 86400;
    days--;
  }

  int year;
  unsigned month, day;
  civil_from_days(days, &year, &month, &day);

  out->tm_sec = (int)(rem % 60);
  out->tm_min = (int)((rem / 60) % 60);
  out->tm_hour = (int)(rem / 3600);
  out->tm_mday = (int)day;
  out->tm_mon = (int)month - 1;
  out->tm_year = year - 1900;

  // 1970-01-01 was a Thursday.
  long long wd = (days + 4) % 7;
  if (wd < 0) {
    wd += 7;
  }
  out->tm_wday = (int)wd;

  out->tm_yday = (int)(days - days_from_civil(year, 1, 1));

  out->tm_isdst = 0;
  out->__tm_gmtoff = 0;
  out->__tm_zone = "UTC";
  return out;
}

struct tm *gmtime(const time_t *timer) {
  static struct tm result;
  return gmtime_r(timer, &result);
}
