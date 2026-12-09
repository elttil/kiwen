// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#ifndef LIBGEN_H
#define LIBGEN_H
#ifdef __cplusplus
extern "C" {
#endif

char *basename(char *path);
char *dirname(char *path);
#ifdef __cplusplus
}
#endif
#endif
