// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef LANGINFO_H
#define LANGINFO_H
#ifdef __cplusplus
extern "C" {
#endif

typedef int nl_item;

enum {
  CODESET,
  RADIXCHAR,
  THOUSEP,
  D_T_FMT,
  D_FMT,
  T_FMT,
  T_FMT_AMPM,
  AM_STR,
  PM_STR,
  DAY_1,
  DAY_2,
  DAY_3,
  DAY_4,
  DAY_5,
  DAY_6,
  DAY_7,
  ABDAY_1,
  ABDAY_2,
  ABDAY_3,
  ABDAY_4,
  ABDAY_5,
  ABDAY_6,
  ABDAY_7,
  MON_1,
  MON_2,
  MON_3,
  MON_4,
  MON_5,
  MON_6,
  MON_7,
  MON_8,
  MON_9,
  MON_10,
  MON_11,
  MON_12,
  ABMON_1,
  ABMON_2,
  ABMON_3,
  ABMON_4,
  ABMON_5,
  ABMON_6,
  ABMON_7,
  ABMON_8,
  ABMON_9,
  ABMON_10,
  ABMON_11,
  ABMON_12,
  ERA,
  ERA_D_FMT,
  ERA_D_T_FMT,
  ERA_T_FMT,
  ALT_DIGITS,
  YESEXPR,
  NOEXPR,
  CRNCYSTR,
};

// The "C" locale's answers; there is no other locale.
char *nl_langinfo(nl_item item);

#ifdef __cplusplus
}
#endif
#endif // LANGINFO_H
