// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <error.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <string.h>
#include <sys/io_port.h>
#include <sys/time.h>
#include <unistd.h>

#include "../libzap/libzap.h"

#define LOG(fmt, ...) logmsg("cmosd", fmt, ##__VA_ARGS__)

/*
 * Why the fuck would somebody go through the effort of converting their
 * seconds counter to minutes, hours IN PM AND AM AND THE DAYS OF THE MONTH???
 * It is obvious that the first thing any person reading these values
 * will do is convert them into seconds SINCE THAT IS THE ONLY SANE WAY
 * OF STORING TIME FOR COMPUTERS.
 *
 * Register  Contents            Range
 * 0x00      Seconds             0–59
 * 0x02      Minutes             0–59
 * 0x04      Hours               0–23 in 24-hour mode,
 *                               1–12 in 12-hour mode, highest bit set if pm
 * 0x06      Weekday             1–7, Sunday = 1
 * 0x07      Day of Month        1–31
 * 0x08      Month               1–12
 * 0x09      Year                0–99
 * 0x32      Century (maybe)     19–20?
 * 0x0A      Status Register A
 * 0x0B      Status Register B
 */
#define CMOS_SECONDS 0x00
#define CMOS_MINUTES 0x02
#define CMOS_HOURS 0x04
#define CMOS_WEEKDAY 0x06
#define CMOS_DAY_OF_MONTH 0x07
#define CMOS_MONTH 0x08
#define CMOS_YEAR 0x09
#define CMOS_CENTURY 0x32
#define CMOS_REG_B 0x0B

// The start of year 10000: the century register holds two digits.
#define CMOS_TIME_END 253402300800

#define NMI_disable_bit 1

static int cmos_key = -1;
static int cmos_value = -1;

static u8 cmos_get_register(u8 reg) {
  UNUSED(sa_io_port_write(cmos_key, (NMI_disable_bit << 7) | reg));
  u64 value = 0;
  UNUSED(sa_io_port_read(cmos_value, &value));
  return value;
}

static void cmos_set_register(u8 reg, u8 value) {
  UNUSED(sa_io_port_write(cmos_key, (NMI_disable_bit << 7) | reg));
  UNUSED(sa_io_port_write(cmos_value, value));
}

static u8 binary_to_bcd(int binary) {
  int result = 0;
  int shift = 0;
  while (binary > 0) {
    result |= (binary % 10) << (shift++ << 2);
    binary /= 10;
  }
  return result;
}

static u8 bcd_to_binary(u8 bcd) {
  return ((bcd / 16) * 10) + (bcd & 0xf);
}

static const u8 days_in_month[] = {
    31, // January: 31 days
    28, // February: 28 days and 29 in every leap year
    31, // March: 31 days
    30, // April: 30 days
    31, // May: 31 days
    30, // June: 30 days
    31, // July: 31 days
    31, // August: 31 days
    30, // September: 30 days
    31, // October: 31 days
    30, // November: 30 days
    31, // December: 31 days
};

// This function returns the current unix timestamp from the CMOS RTC
// TODO: It currently makes the assumption that time travel is not possible and
// as a result will not give negative values. This support should maybe be added
// to prepare ourselves for the past.
static i64 cmos_get_time(void) {
  u8 seconds = cmos_get_register(CMOS_SECONDS);
  u8 minutes = cmos_get_register(CMOS_MINUTES);

  u8 reg_b = cmos_get_register(0x0B);

  u8 hours = cmos_get_register(CMOS_HOURS);
  u8 day_of_month = cmos_get_register(CMOS_DAY_OF_MONTH);
  u8 month = cmos_get_register(CMOS_MONTH);
  u8 incomplete_year = cmos_get_register(CMOS_YEAR);
  u8 century = cmos_get_register(CMOS_CENTURY);
  if (!(reg_b & (1 << 2))) {
    seconds = bcd_to_binary(seconds);
    minutes = bcd_to_binary(minutes);
    hours = bcd_to_binary(hours);
    day_of_month = bcd_to_binary(day_of_month);
    month = bcd_to_binary(month);
    incomplete_year = bcd_to_binary(incomplete_year);
    century = bcd_to_binary(century);
  }
  if (!(reg_b & (1 << 1))) {
    // TODO: Add support for AM/PM so the americans can use this
    return 0;
  }

  u16 year = century * 100 + incomplete_year;

  u64 second_sum = 0;

  // TODO: There is probably a more clever algorithm for this
  const u32 seconds_in_a_day = 24 * 60 * 60;
  for (int i = 1970; i < year; i++) {
    second_sum += 365 * seconds_in_a_day;
    if (0 == i % 4) {
      second_sum += seconds_in_a_day;
    }
  }

  for (int i = 0; i < (int)month - 1
       /*-1 to account for it being 1 indexed*/;
       i++) {
    second_sum += days_in_month[i] * seconds_in_a_day;
    int is_leap_year = 0 == (year % 4);
    if (is_leap_year && 1 == i /*February*/) {
      second_sum += seconds_in_a_day;
    }
  }
  second_sum += (day_of_month - 1) * seconds_in_a_day;
  second_sum += hours * 60 * 60;
  second_sum += minutes * 60;
  second_sum += seconds;
  return second_sum;
}

static void cmos_set_time(i64 time) {
  // TODO: Add support for time travelers
  if (time < 0 || time >= CMOS_TIME_END) {
    LOG("refusing to set the time to %ld\n", (long)time);
    return;
  }
  u8 reg_b = cmos_get_register(0x0B);

  u8 seconds = 0;
  u8 minutes = 0;
  u8 hours = 0;

  const u32 seconds_in_a_day = 24 * 60 * 60;

  // 1 January 1970 was a thursday, that is why there is a +4
  u8 weekday = ((((time / seconds_in_a_day) + 4)) % 7) + 1;
  u8 day_of_month = 0;
  u8 month = 0;
  u16 year = 1970;

  if (!(reg_b & (1 << 1))) {
    // TODO: Add support for AM/PM so the americans can use this
    return;
  }

  // Keep adding years for as long as possible
  for (;;) {
    u32 s = 365 * seconds_in_a_day;
    if (0 == year % 4) {
      s += seconds_in_a_day;
      if (0 == year % 100 && 0 != year % 400) {
        s -= seconds_in_a_day;
      }
    }
    if (s > time) {
      break;
    }
    year++;
    time -= s;
  }
  // Keep adding months
  for (;;) {
    u32 s = days_in_month[month] * seconds_in_a_day;
    if (0 == (year % 4) && 1 == month && (0 != year % 100 || 0 == year % 400)) {
      s += seconds_in_a_day;
    }
    if (s > time) {
      break;
    }
    month++;
    time -= s;
  }
  month++;
  day_of_month = time / seconds_in_a_day;
  day_of_month++;
  time %= seconds_in_a_day;

  hours = time / (60 * 60);
  time %= 60 * 60;

  minutes = time / (60);
  time %= 60;

  seconds = time;

  u8 s_year = year % 100;
  u8 century = (year - (year % 100)) / 100;
  if (!(reg_b & (1 << 2))) {
    seconds = binary_to_bcd(seconds);
    minutes = binary_to_bcd(minutes);
    hours = binary_to_bcd(hours);
    day_of_month = binary_to_bcd(day_of_month);
    month = binary_to_bcd(month);
    weekday = binary_to_bcd(weekday);
    s_year = binary_to_bcd(s_year);
    century = binary_to_bcd(century);
  }
  cmos_set_register(CMOS_SECONDS, seconds);
  cmos_set_register(CMOS_MINUTES, minutes);
  cmos_set_register(CMOS_HOURS, hours);
  cmos_set_register(CMOS_DAY_OF_MONTH, day_of_month);
  cmos_set_register(CMOS_MONTH, month);
  cmos_set_register(CMOS_YEAR, s_year);
  cmos_set_register(CMOS_CENTURY, century);
  cmos_set_register(CMOS_WEEKDAY, weekday);
}

static void cmos_handle(int fd, u8 flags, void *ctx) {
  (void)flags;
  (void)ctx;

  // The largest message a channel carries: one left queued is read forever.
  static u8 buf[IPC_MAX_MSG_SIZE];
  size_t ods_count;
  int od = -1;
  ssize_t rc = ipc_recv(fd, buf, sizeof(buf), &od, 1, &ods_count, 0);
  if (-1 == rc) {
    return;
  }
  if (1 == ods_count) {
    i64 time1;
    i64 time2;

    // CMOS is prone to having race conditions if the `minute` register
    // changes after reading the `seconds` register.
    // So the time can be
    // 00:59 then 01:00
    // in a race it would become
    // 01:59
    // Checking that time1 == time2 significantly reduces the risk.
    do {
      time1 = cmos_get_time();
      time2 = cmos_get_time();
    } while (time1 != time2);
    struct timespec time;
    time.tv_sec = time1;
    time.tv_nsec = 0;
    ipc_send(od, &time, sizeof(time), NULL, 0, 0);
    close(od);
    return;
  }
  UNUSED(sa_close(od));
  struct timespec incoming;
  if (sizeof(incoming) == rc) {
    memcpy(&incoming, buf, sizeof(incoming));
    cmos_set_time(incoming.tv_sec);
  }
}

static bool resolve(const char *path, int *out_od) {
  if (-1 == mount_table_resolve(path, out_od, NULL)) {
    LOG("'%s' not in our mount table\n", path);
    return false;
  }
  return true;
}

int main(int argc, char **argv) {
  if (argc < 4) {
    LOG("usage: cmosd <serve-path> <key-port> <value-port>\n");
    return 1;
  }
  int reader;
  if (!resolve(argv[1], &reader) || !resolve(argv[2], &cmos_key) ||
      !resolve(argv[3], &cmos_value)) {
    return 1;
  }

  err_t e;

  struct zap_ctx *zap;
  if (ERROR_SUCCESS != (e = zap_init(16, &zap))) {
    LOG("zap_init failed: %s (%d)\n", error_name(e), e);
    return 1;
  }

  zap_watch_fd(zap, reader, KEVENT_CAN_READ, cmos_handle, NULL);

  if (ERROR_SUCCESS != zap_run(zap, 50)) {
    return 1;
  }
  return 0;
}
