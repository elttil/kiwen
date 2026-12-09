// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <mount_table.h>
#include <path_resolve.h>
#include <sandbox.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

void sandbox_init(struct sandbox *sandbox) {
  memset(sandbox, 0, sizeof(*sandbox));
}

void sandbox_init_base(struct sandbox *sandbox) {
  sandbox_init(sandbox);
  sandbox_keep_allocator(sandbox);
}

void sandbox_free(struct sandbox *sandbox) {
  free(sandbox->mounts);
  free(sandbox->keep_ods);
  memset(sandbox, 0, sizeof(*sandbox));
}

void sandbox_clear(struct sandbox *sandbox) {
  sandbox->mounts_count = 0;
  sandbox->keep_count = 0;
  sandbox->strip_other_ods = false;
}

void sandbox_strip_other_fds(struct sandbox *sandbox) {
  sandbox->strip_other_ods = true;
}

void sandbox_keep_all_fds(struct sandbox *sandbox) {
  sandbox->strip_other_ods = false;
}

int sandbox_keep_od(struct sandbox *sandbox, int fd) {
  if (sandbox->keep_count == sandbox->keep_cap) {
    size_t new_cap = sandbox->keep_cap ? sandbox->keep_cap * 2 : 4;
    int *grown = realloc(sandbox->keep_ods, sizeof(int) * new_cap);
    if (!grown) {
      errno = ENOMEM;
      return -1;
    }
    sandbox->keep_ods = grown;
    sandbox->keep_cap = new_cap;
  }
  sandbox->keep_ods[sandbox->keep_count++] = fd;
  sandbox->strip_other_ods = true;
  return 0;
}

static bool keep_fd_drop_one(struct sandbox *sandbox, int fd) {
  for (size_t i = 0; i < sandbox->keep_count; i++) {
    if (sandbox->keep_ods[i] != fd) {
      continue;
    }
    sandbox->keep_ods[i] = sandbox->keep_ods[sandbox->keep_count - 1];
    sandbox->keep_count--;
    return true;
  }
  return false;
}

int sandbox_revoke_od(struct sandbox *sandbox, int fd) {
  if (!keep_fd_drop_one(sandbox, fd)) {
    errno = ENOENT;
    return -1;
  }
  return 0;
}

static bool same_dest(const char *a, const char *b) {
  char ca[MOUNT_PREFIX_MAX];
  char cb[MOUNT_PREFIX_MAX];
  if (0 == path_canonical(a, ca, sizeof(ca)) ||
      0 == path_canonical(b, cb, sizeof(cb))) {
    return 0 == strcmp(a, b);
  }
  return 0 == strcmp(ca, cb);
}

static struct sandbox_mount *entry_for_dest(struct sandbox *sandbox,
                                            const char *dest) {
  for (size_t i = 0; i < sandbox->mounts_count; i++) {
    if (same_dest(sandbox->mounts[i].dest, dest)) {
      return &sandbox->mounts[i];
    }
  }
  return NULL;
}

// Replaces a destination rather than duplicating it: two entries for
// one place resolve by whichever mount_table_resolve() reaches first.
static struct sandbox_mount *entry_claim(struct sandbox *sandbox,
                                         const char *dest) {
  if (strlen(dest) >= MOUNT_PREFIX_MAX) {
    errno = EINVAL;
    return NULL;
  }
  struct sandbox_mount *existing = entry_for_dest(sandbox, dest);
  if (existing) {
    if (-1 != existing->fd) {
      keep_fd_drop_one(sandbox, existing->fd);
    }
    return existing;
  }

  if (sandbox->mounts_count == sandbox->mounts_cap) {
    size_t new_cap = sandbox->mounts_cap ? sandbox->mounts_cap * 2 : 4;
    struct sandbox_mount *grown =
        realloc(sandbox->mounts, sizeof(struct sandbox_mount) * new_cap);
    if (!grown) {
      errno = ENOMEM;
      return NULL;
    }
    sandbox->mounts = grown;
    sandbox->mounts_cap = new_cap;
  }
  struct sandbox_mount *entry = &sandbox->mounts[sandbox->mounts_count++];
  memset(entry, 0, sizeof(*entry));
  strlcpy(entry->dest, dest, sizeof(entry->dest));
  return entry;
}

int sandbox_add_mount(struct sandbox *sandbox, const char *prefix, int fd,
                      int flags) {
  struct sandbox_mount *entry = entry_claim(sandbox, prefix);
  if (!entry) {
    return -1;
  }
  entry->source[0] = '\0';
  entry->fd = fd;
  entry->flags = flags;
  return sandbox_keep_od(sandbox, fd);
}

bool __sandbox_table_allocator(const struct mount_entry *table, size_t count,
                               int *out_allocator) {
  for (size_t i = 0; i < count; i++) {
    if (0 == strcmp(table[i].prefix, "/mem/self")) {
      *out_allocator = table[i].fd;
      return true;
    }
  }
  return false;
}

int sandbox_keep_mount(struct sandbox *sandbox, const char *prefix) {
  const char *remainder = NULL;
  const struct mount_entry *held =
      mount_table_resolve_entry(prefix, &remainder);
  if (!held || !remainder || '\0' != *remainder) {
    errno = ENOENT;
    return -1;
  }
  return sandbox_add_mount(sandbox, held->prefix, held->fd, held->flags);
}

int sandbox_keep_allocator(struct sandbox *sandbox) {
  return sandbox_add_mount(sandbox, "/mem/self", sa_default_allocator(),
                           O_RDWR);
}

int sandbox_bind(struct sandbox *sandbox, const char *source, const char *dest,
                 int flags) {
  if (strlen(source) >= MOUNT_PREFIX_MAX) {
    errno = EINVAL;
    return -1;
  }
  struct sandbox_mount *entry = entry_claim(sandbox, dest);
  if (!entry) {
    return -1;
  }
  strlcpy(entry->source, source, sizeof(entry->source));
  entry->fd = -1;
  entry->flags = flags;
  sandbox->strip_other_ods = true;
  return 0;
}

int sandbox_revoke(struct sandbox *sandbox, const char *dest) {
  struct sandbox_mount *entry = entry_for_dest(sandbox, dest);
  if (!entry) {
    errno = ENOENT;
    return -1;
  }
  if (-1 != entry->fd) {
    keep_fd_drop_one(sandbox, entry->fd);
  }
  // Resolution is by longest prefix, not by position, so the last entry
  // can fill the hole.
  *entry = sandbox->mounts[sandbox->mounts_count - 1];
  sandbox->mounts_count--;
  return 0;
}

// Differing only in flags has to fail this: narrowing flags is a
// reopen, and reusing the fd would leave the wider connection mounted.
static bool bind_already_held(const struct sandbox_mount *entry, int *out_fd) {
  const char *remainder = NULL;
  const struct mount_entry *held =
      mount_table_resolve_entry(entry->dest, &remainder);
  if (!held || !remainder || '\0' != *remainder) {
    return false;
  }
  if (held->flags != entry->flags) {
    return false;
  }
  const char *source_remainder = NULL;
  const struct mount_entry *from =
      mount_table_resolve_entry(entry->source, &source_remainder);
  if (!from || from->fd != held->fd || !source_remainder ||
      '\0' != *source_remainder) {
    return false;
  }
  *out_fd = held->fd;
  return true;
}

int __sandbox_resolve(const struct sandbox *sandbox,
                      struct sandbox_resolved *out) {
  memset(out, 0, sizeof(*out));
  if (sandbox->mounts_count > MOUNT_TABLE_MAX_ENTRIES) {
    errno = EINVAL;
    return -1;
  }

  // +1 on both: allocarray(n, 0) has no useful answer, and the exec
  // paths append their own shm od to the keep list.
  out->table =
      allocarray(sizeof(struct mount_entry), sandbox->mounts_count + 1);
  out->keep =
      allocarray(sizeof(int), sandbox->keep_count + sandbox->mounts_count + 2);
  out->opened = allocarray(sizeof(int), sandbox->mounts_count + 1);
  if (!out->table || !out->keep || !out->opened) {
    free(out->table);
    free(out->keep);
    free(out->opened);
    memset(out, 0, sizeof(*out));
    errno = ENOMEM;
    return -1;
  }
  memcpy(out->keep, sandbox->keep_ods, sizeof(int) * sandbox->keep_count);
  out->keep_count = sandbox->keep_count;
  out->count = sandbox->mounts_count;

  for (size_t i = 0; i < sandbox->mounts_count; i++) {
    const struct sandbox_mount *entry = &sandbox->mounts[i];
    int fd = entry->fd;
    if ('\0' != entry->source[0]) {
      if (bind_already_held(entry, &fd)) {
        // Reused, so the caller never named it - but it is in the table
        // being installed, which must not name a closed fd.
        out->keep[out->keep_count++] = fd;
      } else {
        fd = open(entry->source, entry->flags);
        if (-1 == fd) {
          int saved = errno;
          __sandbox_resolved_abandon(out);
          __sandbox_resolved_free(out);
          errno = saved;
          return -1;
        }
        out->keep[out->keep_count++] = fd;
        out->opened[out->opened_count++] = fd;
      }
    }
    strlcpy(out->table[i].prefix, entry->dest, sizeof(out->table[i].prefix));
    out->table[i].fd = fd;
    out->table[i].flags = entry->flags;
  }
  return 0;
}

void __sandbox_resolved_abandon(struct sandbox_resolved *resolved) {
  for (size_t i = 0; i < resolved->opened_count; i++) {
    close(resolved->opened[i]);
  }
  resolved->opened_count = 0;
}

void __sandbox_resolved_free(struct sandbox_resolved *resolved) {
  free(resolved->table);
  free(resolved->keep);
  free(resolved->opened);
  memset(resolved, 0, sizeof(*resolved));
}

int sandbox_enter(const struct sandbox *sandbox) {
  struct sandbox_resolved resolved;
  if (-1 == __sandbox_resolve(sandbox, &resolved)) {
    return -1;
  }

  // After __sandbox_resolve(), so every fd this names is already in
  // hand; before the close, so a failure here drops nothing.
  if (-1 == mount_table_replace(resolved.table, resolved.count)) {
    int saved = errno;
    __sandbox_resolved_abandon(&resolved);
    __sandbox_resolved_free(&resolved);
    errno = saved;
    return -1;
  }

  int rc = 0;
  if (sandbox->strip_other_ods) {
    rc = close_all_except(resolved.keep, resolved.keep_count);
  }
  // Unconditional: without "/mem/self" the strip just closed the allocator
  // libc was charging.
  sa_adopt_default_allocator();
  __sandbox_resolved_free(&resolved);
  return rc;
}
