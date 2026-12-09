// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mount_table.h>
#include <path_resolve.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

_Static_assert(MOUNT_TABLE_MAX_ENTRIES <= 32, "mount_seen is a u32 bitmask");

static void collect_mounts(DIR *dir, const char *dirname) {
  char path[PATH_MAX];
  size_t length = path_make_absolute(dirname, path, sizeof(path) - 1);
  if (0 == length) {
    return;
  }
  if ('/' != path[length - 1]) {
    path[length++] = '/';
    path[length] = '\0';
  }

  for (size_t i = 0; i < mount_table_count(); i++) {
    const char *prefix = mount_table_entry_at(i)->prefix;
    if (0 != strncmp(prefix, path, length) || '\0' == prefix[length]) {
      continue;
    }
    const char *name = prefix + length;
    size_t n = strcspn(name, "/");

    bool duplicate = false;
    for (u32 j = 0; j < dir->mount_count; j++) {
      const char *have = dir->mounts + j * MOUNT_PREFIX_MAX;
      if (0 == strncmp(have, name, n) && '\0' == have[n]) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) {
      continue;
    }

    if (!dir->mounts) {
      dir->mounts = malloc(MOUNT_TABLE_MAX_ENTRIES * MOUNT_PREFIX_MAX);
      if (!dir->mounts) {
        return;
      }
    }
    char *slot = dir->mounts + dir->mount_count * MOUNT_PREFIX_MAX;
    memcpy(slot, name, n);
    slot[n] = '\0';
    dir->mount_count++;
  }
}

DIR *opendir(const char *dirname) {
  DIR *rc = calloc(1, sizeof(DIR));
  if (!rc) {
    return NULL;
  }
  collect_mounts(rc, dirname);
  rc->fd = open(dirname, O_RDONLY, 0);
  if (-1 == rc->fd) {
    if (ENOENT != errno || 0 == rc->mount_count) {
      free(rc->mounts);
      free(rc);
      return NULL;
    }
    rc->server_done = true;
    return rc;
  }
  struct stat st;
  if (ERROR_SUCCESS == fs_stat_once(rc->fd, &st) && !S_ISDIR(st.st_mode)) {
    closedir(rc);
    errno = ENOTDIR;
    return NULL;
  }
  return rc;
}
