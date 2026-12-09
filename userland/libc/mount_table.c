// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <lock.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct mount_entry table[MOUNT_TABLE_MAX_ENTRIES];
static size_t table_count = 0;
// A leaf: nothing is called while it is held.
static volatile int table_lock;

void __mount_table_fork_lock(void) {
  __lock(&table_lock);
}

void __mount_table_fork_unlock(void) {
  __unlock(&table_lock);
}

int mount_table_add(const char *prefix, int fd) {
  return mount_table_add_flags(prefix, fd, O_RDWR);
}

static int add_locked(const char *prefix, int fd, int flags) {
  for (size_t i = 0; i < table_count; i++) {
    if (0 == strcmp(table[i].prefix, prefix)) {
      table[i].fd = fd;
      table[i].flags = flags;
      return 0;
    }
  }

  if (MOUNT_TABLE_MAX_ENTRIES == table_count) {
    errno = ENFILE;
    return -1;
  }
  strlcpy(table[table_count].prefix, prefix, MOUNT_PREFIX_MAX);
  table[table_count].fd = fd;
  table[table_count].flags = flags;
  table_count++;
  return 0;
}

int mount_table_add_flags(const char *prefix, int fd, int flags) {
  size_t len = strlen(prefix);
  if (len >= MOUNT_PREFIX_MAX) {
    errno = EINVAL;
    return -1;
  }
  __lock(&table_lock);
  int rc = add_locked(prefix, fd, flags);
  __unlock(&table_lock);
  return rc;
}

static int remove_locked(const char *prefix) {
  for (size_t i = 0; i < table_count; i++) {
    if (0 != strcmp(table[i].prefix, prefix)) {
      continue;
    }
    // Resolution is by longest prefix, not position, so the last entry can
    // fill the hole.
    table[i] = table[table_count - 1];
    table_count--;
    return 0;
  }
  errno = ENOENT;
  return -1;
}

int mount_table_remove(const char *prefix) {
  __lock(&table_lock);
  int rc = remove_locked(prefix);
  __unlock(&table_lock);
  return rc;
}

int mount_table_replace(const struct mount_entry *entries, size_t count) {
  if (count > MOUNT_TABLE_MAX_ENTRIES) {
    errno = EINVAL;
    return -1;
  }
  for (size_t i = 0; i < count; i++) {
    if (strlen(entries[i].prefix) >= MOUNT_PREFIX_MAX) {
      errno = EINVAL;
      return -1;
    }
  }

  __lock(&table_lock);
  // entries may alias `table` itself.
  memmove(table, entries, sizeof(struct mount_entry) * count);
  table_count = count;
  __unlock(&table_lock);
  return 0;
}

bool __mount_table_holds_od(int od) {
  bool held = false;
  __lock(&table_lock);
  for (size_t i = 0; i < table_count; i++) {
    if (table[i].fd == od) {
      held = true;
    }
  }
  __unlock(&table_lock);
  return held;
}

void __mount_table_replace_od(int old_od, int new_od) {
  __lock(&table_lock);
  for (size_t i = 0; i < table_count; i++) {
    if (table[i].fd == old_od) {
      table[i].fd = new_od;
    }
  }
  __unlock(&table_lock);
}

size_t mount_table_count(void) { return table_count; }

const struct mount_entry *mount_table_entry_at(size_t index) {
  if (index >= table_count) {
    return NULL;
  }
  return &table[index];
}

static i32 longest_prefix(const char *path, size_t *out_matched) {
  i32 best = -1;
  size_t best_len = 0;
  size_t matched = 0;
  size_t path_len = strlen(path);

  for (size_t i = 0; i < table_count; i++) {
    const char *prefix = table[i].prefix;
    size_t plen = strlen(prefix);
    if (plen <= best_len) {
      continue;
    }
    if (0 == strncmp(path, prefix, plen)) {
      matched = plen;
    } else if (plen > 1 && '/' == prefix[plen - 1] && path_len == plen - 1 &&
               0 == strncmp(path, prefix, path_len)) {
      matched = path_len;
    } else {
      continue;
    }
    best = (i32)i;
    best_len = plen;
  }
  *out_matched = matched;
  return best;
}

int mount_table_resolve(const char *path, int *out_fd,
                        const char **out_remainder) {
  size_t matched;
  __lock(&table_lock);
  i32 best = longest_prefix(path, &matched);
  int fd = -1 == best ? -1 : table[best].fd;
  __unlock(&table_lock);
  if (-1 == best) {
    errno = ENOENT;
    return -1;
  }
  if (out_fd) {
    *out_fd = fd;
  }
  if (out_remainder) {
    *out_remainder = path + matched;
  }
  return 0;
}

const struct mount_entry *mount_table_resolve_entry(
    const char *path, const char **out_remainder) {
  size_t matched;
  __lock(&table_lock);
  i32 best = longest_prefix(path, &matched);
  __unlock(&table_lock);
  if (-1 == best) {
    return NULL;
  }
  if (out_remainder) {
    *out_remainder = path + matched;
  }
  return &table[best];
}

size_t mount_table_serialize(const struct mount_entry *entries, size_t count,
                             void *buf, size_t buf_size) {
  char *p = buf;
  size_t remaining = buf_size;

  for (size_t i = 0; i < count; i++) {
    int n = snprintf(p, remaining, "%s=%d=%d", entries[i].prefix,
                     entries[i].fd, entries[i].flags);
    if (n < 0 || (size_t)n >= remaining) {
      return (size_t)-1;
    }
    p += n + 1; // include snprintf's NUL terminator as the entry separator
    remaining -= (size_t)n + 1;
  }

  return (size_t)(p - (char *)buf);
}

void *mount_table_serialize_alloc(const struct mount_entry *entries,
                                  size_t count, size_t *out_length) {
  size_t cap = 256;
  for (;;) {
    void *buf = malloc(cap);
    if (!buf) {
      return NULL;
    }
    size_t n = mount_table_serialize(entries, count, buf, cap);
    if (n != (size_t)-1) {
      if (out_length) {
        *out_length = n;
      }
      return buf;
    }
    free(buf);
    cap *= 2;
  }
}

void *mount_table_export(size_t *out_length) {
  struct mount_entry copy[MOUNT_TABLE_MAX_ENTRIES];
  __lock(&table_lock);
  size_t count = table_count;
  memcpy(copy, table, sizeof(struct mount_entry) * count);
  __unlock(&table_lock);
  return mount_table_serialize_alloc(copy, count, out_length);
}

void mount_table_init_from_blob(const void *blob, size_t length) {
  const char *p = blob;
  const char *end = p + length;

  while (p < end) {
    size_t entry_len = strnlen(p, (size_t)(end - p));
    if (0 == entry_len) {
      p += 1;
      continue;
    }

    const char *eq = memchr(p, '=', entry_len);
    if (eq) {
      char prefix[MOUNT_PREFIX_MAX];
      size_t prefix_len = (size_t)(eq - p);
      if (prefix_len >= sizeof(prefix)) {
        prefix_len = sizeof(prefix) - 1;
      }
      memcpy(prefix, p, prefix_len);
      prefix[prefix_len] = '\0';
      const char *flags_field = memchr(eq + 1, '=', entry_len - prefix_len - 1);
      mount_table_add_flags(prefix, atoi(eq + 1),
                            flags_field ? atoi(flags_field + 1) : O_RDWR);
    }

    p += entry_len + 1;
  }
}
