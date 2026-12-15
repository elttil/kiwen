// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char *const day_names[7] = {"Sunday",    "Monday",   "Tuesday",
                                         "Wednesday", "Thursday", "Friday",
                                         "Saturday"};
static const char *const month_names[12] = {
    "January", "February", "March",     "April",   "May",      "June",
    "July",    "August",   "September", "October", "November", "December"};

struct out {
  char *s;
  size_t size;
  size_t used;
  bool full;
};

static void put(struct out *o, const char *s, size_t n) {
  if (o->full || n >= o->size - o->used) {
    o->full = true;
    return;
  }
  memcpy(o->s + o->used, s, n);
  o->used += n;
}

static void put_str(struct out *o, const char *s) {
  put(o, s, strlen(s));
}

static void put_num(struct out *o, const char *fmt, long long v) {
  char buf[32];
  int n = snprintf(buf, sizeof(buf), fmt, v);
  put(o, buf, (size_t)n);
}

static bool is_leap(long long year) {
  return (0 == year % 4 && 0 != year % 100) || 0 == year % 400;
}

// ISO 8601 week number; *iso_year gets the year that week belongs to.
static int iso_week(const struct tm *tm, long long *iso_year) {
  long long year = 1900LL + tm->tm_year;
  int wday = (tm->tm_wday + 6) % 7;
  int week = (tm->tm_yday - wday + 10) / 7;
  if (week < 1) {
    year--;
    int prev_days = is_leap(year) ? 366 : 365;
    week = (tm->tm_yday + prev_days - wday + 10) / 7;
  } else if (week == 53) {
    int days = is_leap(year) ? 366 : 365;
    if (tm->tm_yday - wday + 3 >= days) {
      week = 1;
      year++;
    }
  }
  *iso_year = year;
  return week;
}

static void format(struct out *o, const char *f, const struct tm *tm) {
  int wday = (tm->tm_wday >= 0 && tm->tm_wday < 7) ? tm->tm_wday : 0;
  int mon = (tm->tm_mon >= 0 && tm->tm_mon < 12) ? tm->tm_mon : 0;
  long long year = 1900LL + tm->tm_year;
  for (; *f && !o->full; f++) {
    if ('%' != *f) {
      put(o, f, 1);
      continue;
    }
    f++;
    if ('E' == *f || 'O' == *f) {
      f++;
    }
    long long iso_year;
    switch (*f) {
    case 'a':
      put(o, day_names[wday], 3);
      break;
    case 'A':
      put_str(o, day_names[wday]);
      break;
    case 'b':
    case 'h':
      put(o, month_names[mon], 3);
      break;
    case 'B':
      put_str(o, month_names[mon]);
      break;
    case 'c':
      format(o, "%a %b %e %H:%M:%S %Y", tm);
      break;
    case 'C':
      put_num(o, "%02lld", year / 100);
      break;
    case 'd':
      put_num(o, "%02lld", tm->tm_mday);
      break;
    case 'D':
      format(o, "%m/%d/%y", tm);
      break;
    case 'e':
      put_num(o, "%2lld", tm->tm_mday);
      break;
    case 'F':
      format(o, "%Y-%m-%d", tm);
      break;
    case 'g':
      iso_week(tm, &iso_year);
      put_num(o, "%02lld", (iso_year % 100 + 100) % 100);
      break;
    case 'G':
      iso_week(tm, &iso_year);
      put_num(o, "%lld", iso_year);
      break;
    case 'H':
      put_num(o, "%02lld", tm->tm_hour);
      break;
    case 'I':
      put_num(o, "%02lld", (tm->tm_hour + 11) % 12 + 1);
      break;
    case 'j':
      put_num(o, "%03lld", tm->tm_yday + 1);
      break;
    case 'm':
      put_num(o, "%02lld", tm->tm_mon + 1);
      break;
    case 'M':
      put_num(o, "%02lld", tm->tm_min);
      break;
    case 'n':
      put(o, "\n", 1);
      break;
    case 'p':
      put_str(o, tm->tm_hour < 12 ? "AM" : "PM");
      break;
    case 'r':
      format(o, "%I:%M:%S %p", tm);
      break;
    case 'R':
      format(o, "%H:%M", tm);
      break;
    case 's': {
      struct tm copy = *tm;
      put_num(o, "%lld", (long long)mktime(&copy));
      break;
    }
    case 'S':
      put_num(o, "%02lld", tm->tm_sec);
      break;
    case 't':
      put(o, "\t", 1);
      break;
    case 'T':
      format(o, "%H:%M:%S", tm);
      break;
    case 'u':
      put_num(o, "%lld", 0 == wday ? 7 : wday);
      break;
    case 'U':
      put_num(o, "%02lld", (tm->tm_yday + 7 - wday) / 7);
      break;
    case 'V':
      put_num(o, "%02lld", iso_week(tm, &iso_year));
      break;
    case 'w':
      put_num(o, "%lld", wday);
      break;
    case 'W':
      put_num(o, "%02lld", (tm->tm_yday + 7 - (wday + 6) % 7) / 7);
      break;
    case 'x':
      format(o, "%m/%d/%y", tm);
      break;
    case 'X':
      format(o, "%H:%M:%S", tm);
      break;
    case 'y':
      put_num(o, "%02lld", (year % 100 + 100) % 100);
      break;
    case 'Y':
      put_num(o, "%lld", year);
      break;
    case 'z':
      put_str(o, "+0000");
      break;
    case 'Z':
      put_str(o, "UTC");
      break;
    case '%':
      put(o, "%", 1);
      break;
    case '\0':
      f--;
      break;
    default:
      put(o, f - 1, 2);
      break;
    }
  }
}

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/strftime.html
size_t strftime(char *restrict s, size_t maxsize, const char *restrict format_,
                const struct tm *restrict timeptr) {
  if (0 == maxsize) {
    return 0;
  }
  struct out o = {.s = s, .size = maxsize};
  format(&o, format_, timeptr);
  if (o.full) {
    s[0] = '\0';
    return 0;
  }
  s[o.used] = '\0';
  return o.used;
}
