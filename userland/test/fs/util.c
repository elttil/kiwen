// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harness.h"

#define UNUSED_RESULT(x) ((void)!(x))

const char *fs_root(void) {
#ifdef __salsola__
  return "";
#else
  const char *r = getenv("TEST_FS_ROOT");
  return r ? r : "/tmp";
#endif
}

void path_join(char *out, size_t size, const char *dir, const char *name) {
  snprintf(out, size, "%s/%s", dir, name);
}

void scratch_make(char *out, size_t size, const char *tag) {
  snprintf(out, size, "%s/tfs-%d-%s", fs_root(), (int)getpid(), tag);
  if (exists(out)) {
    rm_tree(out);
  }
  if (0 != mkdir(out, 0755)) {
    test_check_fail(__FILE__, __LINE__, "mkdir %s: %s (errno %d)", out,
                    strerror(errno), errno);
    test_abort();
  }
}

// The run may end, and the machine stop, right after this test.
static void flush_fs(void) {
  char root[FS_PATH];
  snprintf(root, sizeof(root), "%s/", fs_root());
  int fd = open(root, O_RDONLY);
  if (-1 != fd) {
    UNUSED_RESULT(fsync(fd));
    close(fd);
  }
}

void scratch_done(const char *dir) {
  CHECK_MSG(rm_tree(dir), "could not remove %s", dir);
  CHECK_MSG(!exists(dir), "%s still exists", dir);
  flush_fs();
}

bool exists(const char *path) {
  struct stat st;
  return 0 == stat(path, &st);
}

char **list_dir(const char *dir, size_t *out_count, int *dots) {
  DIR *d = opendir(dir);
  if (!d) {
    return NULL;
  }
  size_t count = 0, cap = 16;
  char **names = malloc(cap * sizeof(*names));
  if (dots) {
    *dots = 0;
  }
  struct dirent *e;
  while (names && (e = readdir(d))) {
    if (0 == strcmp(e->d_name, ".") || 0 == strcmp(e->d_name, "..")) {
      if (dots) {
        (*dots)++;
      }
      continue;
    }
    if (count == cap) {
      cap *= 2;
      char **grown = realloc(names, cap * sizeof(*names));
      if (!grown) {
        free_list(names, count);
        names = NULL;
        break;
      }
      names = grown;
    }
    names[count++] = strdup(e->d_name);
  }
  closedir(d);
  *out_count = count;
  return names;
}

void free_list(char **names, size_t count) {
  if (!names) {
    return;
  }
  for (size_t i = 0; i < count; i++) {
    free(names[i]);
  }
  free(names);
}

static bool rm_tree_depth(const char *path, int depth) {
  struct stat st;
  if (0 != stat(path, &st)) {
    return ENOENT == errno;
  }
  if (!S_ISDIR(st.st_mode)) {
    return 0 == unlink(path);
  }
  if (depth > 32) {
    return false;
  }
  // A listing taken while entries are removed can skip some; go again.
  for (int pass = 0; pass < 4; pass++) {
    size_t count = 0;
    char **names = list_dir(path, &count, NULL);
    if (!names || 0 == count) {
      free_list(names, count);
      break;
    }
    for (size_t i = 0; i < count; i++) {
      char child[4 * FS_PATH];
      path_join(child, sizeof(child), path, names[i]);
      rm_tree_depth(child, depth + 1);
    }
    free_list(names, count);
  }
  return 0 == rmdir(path);
}

bool rm_tree(const char *path) {
  return rm_tree_depth(path, 0);
}

bool write_all(int fd, const void *buf, size_t n) {
  const uint8_t *p = buf;
  while (n > 0) {
    ssize_t w = write(fd, p, n);
    if (w <= 0) {
      return false;
    }
    p += w;
    n -= (size_t)w;
  }
  return true;
}

ssize_t read_full(int fd, void *buf, size_t n) {
  uint8_t *p = buf;
  size_t got = 0;
  while (got < n) {
    ssize_t r = read(fd, p + got, n - got);
    if (r < 0) {
      return got ? (ssize_t)got : -1;
    }
    if (0 == r) {
      break;
    }
    got += (size_t)r;
  }
  return (ssize_t)got;
}

bool make_file(const char *path, const void *data, size_t n) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (-1 == fd) {
    return false;
  }
  bool ok = write_all(fd, data, n);
  return 0 == close(fd) && ok;
}

void *slurp(const char *path, size_t *out_n) {
  int fd = open(path, O_RDONLY);
  if (-1 == fd) {
    return NULL;
  }
  size_t cap = 4096, n = 0;
  uint8_t *buf = malloc(cap);
  while (buf) {
    if (n == cap) {
      cap *= 2;
      uint8_t *grown = realloc(buf, cap);
      if (!grown) {
        free(buf);
        buf = NULL;
        break;
      }
      buf = grown;
    }
    ssize_t r = read(fd, buf + n, cap - n);
    if (r < 0) {
      free(buf);
      buf = NULL;
      break;
    }
    if (0 == r) {
      break;
    }
    n += (size_t)r;
  }
  close(fd);
  *out_n = n;
  return buf;
}

void check_file(const char *path, const void *want, size_t n) {
  size_t got_n = 0;
  uint8_t *got = slurp(path, &got_n);
  CHECK_MSG(got, "read %s: %s (errno %d)", path, strerror(errno), errno);
  if (got) {
    CHECK_MSG(got_n == n, "%s holds %zu bytes, want %zu", path, got_n, n);
    CHECK_MEM_EQ(got, want, got_n < n ? got_n : n);
  }
  free(got);
}

void check_text(const char *path, const char *want) {
  size_t n = 0;
  char *got = slurp(path, &n);
  CHECK_MSG(got, "read %s: %s (errno %d)", path, strerror(errno), errno);
  if (got) {
    CHECK_MSG(n == strlen(want) && 0 == memcmp(got, want, n),
              "%s holds \"%.*s\", want \"%s\"", path, (int)n, got, want);
  }
  free(got);
}

long long file_size(const char *path) {
  struct stat st;
  if (0 != stat(path, &st)) {
    return -1;
  }
  return (long long)st.st_size;
}

uint8_t pattern_at(uint64_t salt, uint64_t offset) {
  uint64_t x = (offset >> 2) * 0x9e3779b97f4a7c15ull + salt;
  x ^= x >> 29;
  return (uint8_t)(x >> (8 * (offset & 3)));
}

void pattern_fill(uint8_t *buf, size_t n, uint64_t salt, uint64_t offset) {
  for (size_t i = 0; i < n; i++) {
    buf[i] = pattern_at(salt, offset + i);
  }
}

long long pattern_find_mismatch(const uint8_t *buf, size_t n, uint64_t salt,
                                uint64_t offset) {
  for (size_t i = 0; i < n; i++) {
    if (buf[i] != pattern_at(salt, offset + i)) {
      return (long long)i;
    }
  }
  return -1;
}

void sleep_ms(uint64_t ms) {
#ifdef __salsola__
  msleep(ms);
#else
  usleep((useconds_t)(ms * 1000));
#endif
}

uint64_t elapsed_ms(uint64_t start_ns) {
  return (test_now_ns() - start_ns) / 1000000ull;
}

int errno_code(int r) {
  if (0 == r) {
    return 0;
  }
  return 100 + (errno < 140 ? errno : 140);
}

int code_errno(int code) {
  return code >= 100 ? code - 100 : 0;
}

int isolated(int (*fn)(void *), void *arg, uint64_t timeout_ms) {
  int code = test_wait(test_spawn(fn, arg), timeout_ms);
  if (-1 == code) {
    return FN_TIMEOUT;
  }
  if (1 == code) {
    return FN_ABORTED;
  }
  return code;
}
