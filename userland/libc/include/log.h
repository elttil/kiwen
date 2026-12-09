// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef LOG_H
#define LOG_H
#ifdef __cplusplus
extern "C" {
#endif

// Timestamped "[tag] ..." line to stderr. `tag` is a runtime string, not a
// format. Not logf(): that is <math.h>'s logf(float).
void logmsg(const char *tag, const char *fmt, ...);

#ifdef __cplusplus
}
#endif
#endif // LOG_H
