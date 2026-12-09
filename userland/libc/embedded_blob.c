// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <embedded_blob.h>
#include <string.h>
#include <typedefs.h>

bool embedded_blob_find(const void *blob, size_t blob_length,
                        const char *name, const void **out_address,
                        size_t *out_size) {
  const u8 *p = (const u8 *)blob;
  const u8 *end = p + blob_length;
  size_t name_len_search = strlen(name);

  while (p < end) {
    if (p + 1 > end) {
      break;
    }
    u8 name_len = *p;
    p += 1;

    if (p + name_len + sizeof(u64) > end) {
      break;
    }
    const u8 *entry_name = p;
    p += name_len;

    u64 size;
    memcpy(&size, p, sizeof(size));
    p += sizeof(size);

    if (p + size > end) {
      break;
    }

    if (name_len == name_len_search &&
        0 == memcmp(entry_name, name, name_len)) {
      *out_address = p;
      *out_size = size;
      return true;
    }

    p += size;
  }
  return false;
}
