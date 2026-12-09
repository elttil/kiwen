// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef SYS_RAND_H
#define SYS_RAND_H
#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>
#include <typedefs.h>
#include <stddef.h>

void randomfill(void *buffer, uint32_t size);
#ifdef __cplusplus
}
#endif
#endif // SYS_RAND_H
