// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef MOUNT_TABLE_H
#define MOUNT_TABLE_H
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include <typedefs.h>

#define MOUNT_PREFIX_MAX 64
#define MOUNT_TABLE_MAX_ENTRIES 32

struct mount_entry {
  char prefix[MOUNT_PREFIX_MAX];
  int fd;
  // Advisory, for sandbox_enter() to tell whether to reopen narrower. The
  // server enforces the real restriction.
  int flags;
};

// Records O_RDWR; mount_table_add_flags() is for a caller that knows
// better.
int mount_table_add(const char *prefix, int fd);
int mount_table_add_flags(const char *prefix, int fd, int flags);

// -1 if there is no such entry. Only unnames: the fd stays open and usable
// through open_async_on(). close() after this is what revokes; close() of an
// od still mounted moves it to another number instead.
int mount_table_remove(const char *prefix);

// All or nothing: -1 leaves the existing table untouched. Only unnames;
// close() after this is what revokes.
int mount_table_replace(const struct mount_entry *entries, size_t count);

// mount_table_resolve() reporting the whole entry, for a caller that
// needs the flags too.
const struct mount_entry *mount_table_resolve_entry(const char *path,
                                                    const char **out_remainder);

// mount_table_entry_at() is NULL past the end; the pointer is into the table,
// valid until the next mount_table_add().
size_t mount_table_count(void);
const struct mount_entry *mount_table_entry_at(size_t index);

// Longest-prefix match. *out_remainder is the path after the prefix. -1 if
// nothing matches. A prefix ending in '/' also matches the path without it.
int mount_table_resolve(const char *path, int *out_fd,
                        const char **out_remainder);

// Into exec's mount-table wire format. Bytes written, or (size_t)-1 if it
// does not fit in buf_size.
size_t mount_table_serialize(const struct mount_entry *entries, size_t count,
                             void *buf, size_t buf_size);

// mount_table_serialize() into a malloc()'d buffer the caller frees. NULL on
// allocation failure.
void *mount_table_serialize_alloc(const struct mount_entry *entries,
                                  size_t count, size_t *out_length);

// mount_table_serialize_alloc() of this process's own table.
void *mount_table_export(size_t *out_length);

// Parses the wire format. Called by _libc_setup().
void mount_table_init_from_blob(const void *blob, size_t length);

#ifdef __cplusplus
}
#endif
#endif // MOUNT_TABLE_H
