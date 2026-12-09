// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#ifndef DIRENT_H
#define DIRENT_H
#ifdef __cplusplus
extern "C" {
#endif
#include <typedefs.h>
#include <stdbool.h>
#include <stddef.h>

struct dirent {
  u64 d_off; // the server's cookie for the entry after this one
  u32 d_ino;
  u16 d_namelength;
  char d_name[256];
  u8 d_reserved[2];
};
#ifndef __cplusplus
_Static_assert(14 == offsetof(struct dirent, d_name), "struct dirent is ABI");
_Static_assert(272 == sizeof(struct dirent), "struct dirent is ABI");
#endif

typedef struct __dir {
  int fd;
  u64 cookie; // what the server resumes from
  u8 *batch;  // records fetched and not yet returned, from batch_pos
  size_t batch_used;
  size_t batch_pos;
  struct dirent internal_dirent; // fixed-size, so no more malloc/
                                  // realloc dance to grow into
  bool server_done;
  char *mounts; // mount_count names, MOUNT_PREFIX_MAX bytes apart
  u32 mount_count;
  u32 mount_next;
  u32 mount_seen; // bit i: the server listed mount i's name itself
} DIR;

DIR *opendir(const char *dirname);
DIR *fdopendir(int fd);
int closedir(DIR *dir);
void rewinddir(DIR *dir);
struct dirent *readdir(DIR *dir);

#ifdef __cplusplus
}
#endif
#endif // DIRENT_H
