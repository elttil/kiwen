// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef EMBEDDED_BLOB_H
#define EMBEDDED_BLOB_H
#ifdef __cplusplus
extern "C" {
#endif
#include <stdbool.h>
#include <stddef.h>

// Finds a named entry in repeated <name_len:u8><name><size:u64><data>, the
// format meta/pack_initblob.c produces.
bool embedded_blob_find(const void *blob, size_t blob_length,
                        const char *name, const void **out_address,
                        size_t *out_size);

#ifdef __cplusplus
}
#endif
#endif // EMBEDDED_BLOB_H
