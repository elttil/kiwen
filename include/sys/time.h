// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#ifndef SYS_TIME_H
#define SYS_TIME_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <stddef.h>
#include <sys/types.h>

#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC_RAW 1
#define CLOCK_MONOTONIC 2

struct tm {
  int tm_sec;
  int tm_min;
  int tm_hour;
  int tm_mday;
  int tm_mon;
  int tm_year;
  int tm_wday;
  int tm_yday;
  int tm_isdst;
  long __tm_gmtoff;
  const char *__tm_zone;
};

typedef int clockid_t;
typedef long clock_t;

// clock() has 1 ms resolution whatever this says.
#define CLOCKS_PER_SEC 1000000L
struct timespec {
  time_t tv_sec;
  long tv_nsec;
};

struct timeval {
  time_t tv_sec;
  suseconds_t tv_usec;
};
#ifndef __cplusplus
_Static_assert(16 == sizeof(struct timeval), "struct timeval is ABI");
#endif

time_t time(time_t *tloc);
int clock_gettime(clockid_t clock_id, struct timespec *tp);
struct tm *localtime(const time_t *timer);
struct tm *gmtime(const time_t *timer);
struct tm *gmtime_r(const time_t *timer, struct tm *out);
struct tm *localtime_r(const time_t *timer, struct tm *out);
size_t strftime(char *__restrict s, size_t maxsize,
                const char *__restrict format,
                const struct tm *__restrict timeptr);
int gettimeofday(struct timeval *tp, void *tzp);
clock_t clock(void);
time_t mktime(struct tm *tm);
double difftime(time_t end, time_t start);
char *asctime(const struct tm *tm);
char *asctime_r(const struct tm *tm, char *buf);
char *ctime(const time_t *clock);
char *ctime_r(const time_t *clock, char *buf);
int clock_getres(clockid_t clock_id, struct timespec *res);
void tzset(void);
extern char *tzname[2];
extern long timezone;
extern int daylight;
err_t sa_adjtime(int od, struct timespec *delta);
#ifdef __cplusplus
}
#endif
#ifndef KERNEL
#include <sys/select.h>
#endif
#endif
