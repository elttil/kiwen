// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_PARAM_H
#define SYS_PARAM_H
#ifdef __cplusplus
extern "C" {
#endif
#include <endian.h>
#include <limits.h>

#define MAXPATHLEN PATH_MAX

#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif
#ifdef __cplusplus
}
#endif
#endif // SYS_PARAM_H
