// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <dirent.h>
#include <errno.h>
#include <mount_table.h>
#include <stdlib.h>
#include <string.h>

#define DIR_BATCH_SIZE FS_DATA_MAX

static bool fetch_batch(DIR *dir) {
  if (!dir->batch && !(dir->batch = malloc(DIR_BATCH_SIZE))) {
    errno = ENOMEM;
    return false;
  }
  dir->batch_used = 0;
  dir->batch_pos = 0;
  err_t err = fs_getdents_once(dir->od, dir->cookie, dir->batch, DIR_BATCH_SIZE,
                               &dir->batch_used);
  // POSIX: the end of the directory leaves errno untouched.
  if (ERROR_END_OF_DIRECTORY == err) {
    dir->server_done = true;
  } else if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
    return false;
  }
  return true;
}

struct dirent *readdir(DIR *dir) {
  struct dirent *e = &dir->internal_dirent;
  if (!dir->server_done && dir->batch_pos >= dir->batch_used &&
      !fetch_batch(dir)) {
    return NULL;
  }
  size_t header = offsetof(struct dirent, d_name);
  if (!dir->server_done && dir->batch_pos + header < dir->batch_used) {
    memcpy(e, dir->batch + dir->batch_pos, header);
    size_t len = e->d_namelength;
    size_t record = FS_DIRENT_SIZE(len);
    if (len > sizeof(e->d_name) - 1 ||
        dir->batch_pos + record > dir->batch_used) {
      errno = EIO;
      return NULL;
    }
    memcpy(e->d_name, dir->batch + dir->batch_pos + header, len);
    e->d_name[len] = '\0';
    dir->batch_pos += record;
    dir->cookie = e->d_off;
    for (u32 i = 0; i < dir->mount_count; i++) {
      if (0 == strcmp(e->d_name, dir->mounts + i * MOUNT_PREFIX_MAX)) {
        dir->mount_seen |= 1u << i;
      }
    }
    return e;
  }
  dir->server_done = true;

  while (dir->mount_next < dir->mount_count) {
    u32 i = dir->mount_next++;
    if (dir->mount_seen & (1u << i)) {
      continue;
    }
    const char *name = dir->mounts + i * MOUNT_PREFIX_MAX;
    e->d_off = 0;
    e->d_ino = 0;
    e->d_namelength = (u16)strlen(name);
    memcpy(e->d_name, name, e->d_namelength + 1);
    return e;
  }
  return NULL;
}
