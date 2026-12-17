// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#ifndef SYS_STAT_H
#define SYS_STAT_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <stddef.h>
#include <sys/types.h>
#include <time.h>

#define S_IFMT 0170000

#define S_IFDIR 0040000
#define S_IFCHR 0020000
#define S_IFBLK 0060000
#define S_IFREG 0100000
#define S_IFIFO 0010000
#define S_IFLNK 0120000
#define S_IFSOCK 0140000

#define S_ISDIR(mode) (((mode) & S_IFMT) == S_IFDIR)
#define S_ISCHR(mode) (((mode) & S_IFMT) == S_IFCHR)
#define S_ISBLK(mode) (((mode) & S_IFMT) == S_IFBLK)
#define S_ISREG(mode) (((mode) & S_IFMT) == S_IFREG)
#define S_ISFIFO(mode) (((mode) & S_IFMT) == S_IFIFO)
#define S_ISLNK(mode) (((mode) & S_IFMT) == S_IFLNK)
#define S_ISSOCK(mode) (((mode) & S_IFMT) == S_IFSOCK)

#define S_ISUID 04000
#define S_ISGID 02000
#define S_ISVTX 01000
#define S_IRWXU 0700
#define S_IRUSR 0400
#define S_IWUSR 0200
#define S_IXUSR 0100
#define S_IRWXG 070
#define S_IRGRP 040
#define S_IWGRP 020
#define S_IXGRP 010
#define S_IRWXO 07
#define S_IROTH 04
#define S_IWOTH 02
#define S_IXOTH 01

struct stat {
  dev_t st_dev;
  dev_t st_rdev;
  ino_t st_ino;
  mode_t st_mode;
  nlink_t st_nlink;
  u16 st_reserved;
  uid_t st_uid;
  gid_t st_gid;
  off_t st_size;
  time_t st_atime;
  time_t st_mtime;
  time_t st_ctime;
  blksize_t st_blksize;
  blkcnt_t st_blocks;
};
#ifndef __cplusplus
_Static_assert(4 == offsetof(struct stat, st_ino), "struct stat is ABI");
_Static_assert(16 == offsetof(struct stat, st_uid), "struct stat is ABI");
_Static_assert(24 == offsetof(struct stat, st_size), "struct stat is ABI");
_Static_assert(72 == sizeof(struct stat), "struct stat is ABI");
#endif
#ifndef KERNEL
int stat(const char *path, struct stat *buf);
int fstat(int od, struct stat *buf);
int mkdir(const char *path, mode_t mode);
int lstat(const char *path, struct stat *buf);
// stat() of `path` relative to the open directory `dir`, resolved as
// openat() resolves it. `flags` is 0 or AT_SYMLINK_NOFOLLOW.
int fstatat(int dir, const char *path, struct stat *buf, int flags);
mode_t umask(mode_t mask);
int chmod(const char *path, mode_t mode);
int fchmod(int od, mode_t mode);
#endif
#ifdef __cplusplus
}
#endif
#endif
