// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harness.h"
#include "util.h"

static long long nlink_of(const char *path) {
  struct stat st;
  if (0 != stat(path, &st)) {
    return -1;
  }
  return (long long)st.st_nlink;
}

static bool is_dir(const char *path) {
  struct stat st;
  return 0 == stat(path, &st) && S_ISDIR(st.st_mode);
}

TEST(mkdir_rmdir_keep_link_counts) {
  char dir[FS_PATH], a[FS_PATH], b[FS_PATH], f[FS_PATH];
  scratch_make(dir, sizeof(dir), "mkdir");
  path_join(a, sizeof(a), dir, "a");
  path_join(b, sizeof(b), dir, "b");
  path_join(f, sizeof(f), a, "f");

  CHECK_EQ(nlink_of(dir), 2);
  CHECK_POSIX(mkdir(a, 0755));
  CHECK_POSIX(mkdir(b, 0755));
  CHECK(is_dir(a));
  CHECK_EQ(nlink_of(a), 2);
  CHECK_EQ(nlink_of(dir), 4);
  REQUIRE(make_file(f, "in a", 4));
  CHECK_POSIX(rmdir(b));
  CHECK(!exists(b));
  CHECK_EQ(nlink_of(dir), 3);
  check_text(f, "in a");
  scratch_done(dir);
}

TEST(mkdir_existing_is_eexist) {
  char dir[FS_PATH], sub[FS_PATH], f[FS_PATH], orphan[FS_PATH];
  scratch_make(dir, sizeof(dir), "mkdirex");
  path_join(sub, sizeof(sub), dir, "sub");
  path_join(f, sizeof(f), dir, "f");
  path_join(orphan, sizeof(orphan), dir, "no/such");
  REQUIRE_POSIX(mkdir(sub, 0755));
  REQUIRE(make_file(f, "file", 4));

  errno = 0;
  CHECK_EQ(mkdir(sub, 0755), -1);
  CHECK_EQ(errno, EEXIST);
  errno = 0;
  CHECK_EQ(mkdir(f, 0755), -1);
  CHECK_EQ(errno, EEXIST);
  check_text(f, "file");
  errno = 0;
  CHECK_EQ(mkdir(orphan, 0755), -1);
  CHECK_EQ(errno, ENOENT);
  scratch_done(dir);
}

TEST(rmdir_of_non_empty_dir_fails) {
  char dir[FS_PATH], sub[FS_PATH], f[FS_PATH], sub2[FS_PATH], inner[FS_PATH];
  scratch_make(dir, sizeof(dir), "rmne");
  path_join(sub, sizeof(sub), dir, "sub");
  path_join(f, sizeof(f), sub, "f");
  path_join(sub2, sizeof(sub2), dir, "sub2");
  path_join(inner, sizeof(inner), sub2, "inner");
  REQUIRE_POSIX(mkdir(sub, 0755));
  REQUIRE(make_file(f, "x", 1));
  REQUIRE_POSIX(mkdir(sub2, 0755));
  REQUIRE_POSIX(mkdir(inner, 0755));

  errno = 0;
  CHECK_EQ(rmdir(sub), -1);
  CHECK_MSG(ENOTEMPTY == errno || EEXIST == errno, "errno %d (%s)", errno,
            strerror(errno));
  check_text(f, "x");
  errno = 0;
  CHECK_EQ(rmdir(sub2), -1);
  CHECK_MSG(ENOTEMPTY == errno || EEXIST == errno, "errno %d (%s)", errno,
            strerror(errno));
  CHECK(is_dir(inner));
  CHECK_EQ(nlink_of(sub2), 3);
  scratch_done(dir);
}

TEST(remove_ops_check_the_type) {
  char dir[FS_PATH], sub[FS_PATH], f[FS_PATH], missing[FS_PATH],
      dot[FS_PATH];
  scratch_make(dir, sizeof(dir), "rmtype");
  path_join(sub, sizeof(sub), dir, "sub");
  path_join(f, sizeof(f), dir, "f");
  path_join(missing, sizeof(missing), dir, "missing");
  path_join(dot, sizeof(dot), sub, ".");
  REQUIRE_POSIX(mkdir(sub, 0755));
  REQUIRE(make_file(f, "file", 4));

  errno = 0;
  CHECK_EQ(rmdir(f), -1);
  CHECK_EQ(errno, ENOTDIR);
  check_text(f, "file");
  errno = 0;
  CHECK_EQ(unlink(sub), -1);
  CHECK_MSG(EISDIR == errno || EPERM == errno, "unlink(dir): errno %d (%s)",
            errno, strerror(errno));
  CHECK(is_dir(sub));
  errno = 0;
  CHECK_EQ(rmdir(missing), -1);
  CHECK_EQ(errno, ENOENT);
  errno = 0;
  CHECK_EQ(unlink(missing), -1);
  CHECK_EQ(errno, ENOENT);
  errno = 0;
  CHECK_EQ(rmdir(dot), -1);
  CHECK_EQ(errno, EINVAL);
  CHECK(is_dir(sub));

  REQUIRE_POSIX(chdir(dir));
  errno = 0;
  CHECK_EQ(rmdir("sub/."), -1);
  CHECK_EQ(errno, EINVAL);
  errno = 0;
  CHECK_EQ(rmdir("sub/.."), -1);
  CHECK(EINVAL == errno || ENOTEMPTY == errno || EEXIST == errno);
  CHECK(is_dir(sub));
  scratch_done(dir);
}

#define NEST_DEPTH 8

TEST(nested_directories) {
  char dir[FS_PATH];
  scratch_make(dir, sizeof(dir), "nest");
  char paths[NEST_DEPTH][FS_PATH];
  const char *parent = dir;
  for (int i = 0; i < NEST_DEPTH; i++) {
    char name[8];
    snprintf(name, sizeof(name), "d%d", i);
    path_join(paths[i], sizeof(paths[i]), parent, name);
    REQUIRE_POSIX(mkdir(paths[i], 0755));
    char sibling[FS_PATH];
    path_join(sibling, sizeof(sibling), parent, "s");
    if (!exists(sibling)) {
      REQUIRE(make_file(sibling, name, strlen(name)));
    }
    parent = paths[i];
  }
  char leaf[FS_PATH];
  path_join(leaf, sizeof(leaf), paths[NEST_DEPTH - 1], "leaf");
  REQUIRE(make_file(leaf, "deep", 4));
  check_text(leaf, "deep");
  for (int i = 0; i < NEST_DEPTH; i++) {
    CHECK_MSG(is_dir(paths[i]), "%s is not a directory", paths[i]);
    CHECK_EQ(nlink_of(paths[i]), i == NEST_DEPTH - 1 ? 2 : 3);
  }
  CHECK_POSIX(unlink(leaf));
  for (int i = NEST_DEPTH - 1; i >= 0; i--) {
    char sibling[FS_PATH];
    path_join(sibling, sizeof(sibling), paths[i], "s");
    if (exists(sibling)) {
      CHECK_POSIX(unlink(sibling));
    }
    CHECK_POSIX(rmdir(paths[i]));
  }
  scratch_done(dir);
}

#define MANY_ENTRIES 300

static void entry_name(char *out, size_t size, int i) {
  snprintf(out, size, "entry-%04d-padding-to-make-it-forty-bytes", i);
}

static int entry_index(const char *name) {
  if (0 != strncmp(name, "entry-", 6)) {
    return -1;
  }
  int i = atoi(name + 6);
  char want[64];
  entry_name(want, sizeof(want), i);
  return 0 == strcmp(want, name) ? i : -1;
}

static bool create_entries(const char *dir, int from, int to) {
  for (int i = from; i < to; i++) {
    char name[64], path[FS_PATH];
    entry_name(name, sizeof(name), i);
    path_join(path, sizeof(path), dir, name);
    if (!make_file(path, name, 4)) {
      test_check_fail(__FILE__, __LINE__, "create %s: %s (errno %d)", name,
                      strerror(errno), errno);
      return false;
    }
  }
  return true;
}

static void check_listing(const char *dir, const bool *want, int limit) {
  size_t count = 0;
  int dots = 0;
  char **names = list_dir(dir, &count, &dots);
  REQUIRE(names);
  int *seen = calloc((size_t)limit, sizeof(int));
  REQUIRE(seen);
  int stray = 0;
  for (size_t k = 0; k < count; k++) {
    int i = entry_index(names[k]);
    if (i < 0 || i >= limit) {
      if (0 == stray++) {
        CHECK_MSG(false, "unexpected entry \"%s\"", names[k]);
      }
      continue;
    }
    seen[i]++;
  }
  int missing = 0, dupes = 0, ghosts = 0;
  for (int i = 0; i < limit; i++) {
    if (want[i] && 0 == seen[i] && 0 == missing++) {
      CHECK_MSG(false, "entry %d missing from the listing", i);
    }
    if (seen[i] > 1 && 0 == dupes++) {
      CHECK_MSG(false, "entry %d listed %d times", i, seen[i]);
    }
    if (!want[i] && seen[i] && 0 == ghosts++) {
      CHECK_MSG(false, "removed entry %d still listed", i);
    }
  }
  CHECK_MSG(0 == missing && 0 == dupes && 0 == ghosts && 0 == stray,
            "%d missing, %d duplicated, %d removed but listed, %d stray of "
            "%zu listed",
            missing, dupes, ghosts, stray, count);
  CHECK_MSG(2 == dots || 0 == dots, "\".\" and \"..\" listed %d times", dots);
  free(seen);
  free_list(names, count);
}

TEST_CASE(readdir_lists_exactly_what_was_created, 60000, 0) {
  char dir[FS_PATH];
  scratch_make(dir, sizeof(dir), "rdmany");
  REQUIRE(create_entries(dir, 0, MANY_ENTRIES));
  static bool want[MANY_ENTRIES];
  for (int i = 0; i < MANY_ENTRIES; i++) {
    want[i] = true;
  }
  check_listing(dir, want, MANY_ENTRIES);

  DIR *d = opendir(dir);
  REQUIRE(d);
  struct dirent *e;
  int checked = 0;
  while ((e = readdir(d)) && checked < 20) {
    if (entry_index(e->d_name) < 0) {
      continue;
    }
    char path[FS_PATH];
    path_join(path, sizeof(path), dir, e->d_name);
    struct stat st;
    CHECK_POSIX(stat(path, &st));
    CHECK_EQ(e->d_ino, st.st_ino);
    checked++;
  }
  closedir(d);
  scratch_done(dir);
}

TEST_CASE(readdir_after_unlinking_the_first_half, 60000, 0) {
  char dir[FS_PATH];
  scratch_make(dir, sizeof(dir), "rdunl");
  const int extra = 50;
  REQUIRE(create_entries(dir, 0, MANY_ENTRIES));
  static bool want[MANY_ENTRIES + 50];
  for (int i = 0; i < MANY_ENTRIES; i++) {
    want[i] = i >= MANY_ENTRIES / 2;
  }
  int unlink_failures = 0;
  for (int i = 0; i < MANY_ENTRIES / 2; i++) {
    char name[64], path[FS_PATH];
    entry_name(name, sizeof(name), i);
    path_join(path, sizeof(path), dir, name);
    if (0 != unlink(path) && 0 == unlink_failures++) {
      CHECK_MSG(false, "unlink entry %d: %s (errno %d)", i, strerror(errno),
                errno);
    }
  }
  CHECK_EQ(unlink_failures, 0);
  check_listing(dir, want, MANY_ENTRIES);

  int unreachable = 0;
  for (int i = MANY_ENTRIES / 2; i < MANY_ENTRIES; i++) {
    char name[64], path[FS_PATH];
    entry_name(name, sizeof(name), i);
    path_join(path, sizeof(path), dir, name);
    if (!exists(path) && 0 == unreachable++) {
      CHECK_MSG(false, "surviving entry %d cannot be opened", i);
    }
  }
  CHECK_EQ(unreachable, 0);

  REQUIRE(create_entries(dir, MANY_ENTRIES, MANY_ENTRIES + extra));
  for (int i = MANY_ENTRIES; i < MANY_ENTRIES + extra; i++) {
    want[i] = true;
  }
  check_listing(dir, want, MANY_ENTRIES + extra);
  scratch_done(dir);
}

#define STABLE_ENTRIES 60

TEST_CASE(readdir_survives_unlink_during_iteration, 30000, 0) {
  char dir[FS_PATH];
  scratch_make(dir, sizeof(dir), "rdstab");
  REQUIRE(create_entries(dir, 0, STABLE_ENTRIES));
  int seen[STABLE_ENTRIES] = {0};
  int removed = -1;
  int returned = 0;

  DIR *d = opendir(dir);
  REQUIRE(d);
  struct dirent *e;
  while ((e = readdir(d))) {
    int i = entry_index(e->d_name);
    if (i < 0) {
      continue;
    }
    seen[i]++;
    if (++returned == 20) {
      removed = i;
      char path[FS_PATH];
      path_join(path, sizeof(path), dir, e->d_name);
      CHECK_POSIX(unlink(path));
    }
  }
  closedir(d);
  REQUIRE(removed >= 0);
  for (int i = 0; i < STABLE_ENTRIES; i++) {
    if (i != removed) {
      CHECK_MSG(1 == seen[i], "entry %d returned %d times", i, seen[i]);
    }
  }
  scratch_done(dir);
}

struct rename_args {
  const char *from;
  const char *to;
};

static int do_rename(void *arg) {
  struct rename_args *a = arg;
  return errno_code(rename(a->from, a->to));
}

// The errno rename() set, 0 on success, -1 if it never returned.
static int try_rename(const char *from, const char *to) {
  struct rename_args a = {from, to};
  int code = isolated(do_rename, &a, 10000);
  if (code < 0) {
    return -1;
  }
  return code_errno(code);
}

static bool rename_ok(const char *from, const char *to) {
  int e = try_rename(from, to);
  if (-1 == e) {
    CHECK_MSG(false, "rename(%s, %s) took its process down", from, to);
  } else if (0 != e) {
    CHECK_MSG(false, "rename(%s, %s): %s (errno %d)", from, to, strerror(e),
              e);
  }
  return 0 == e;
}

TEST(rename_replaces_an_existing_file) {
  char dir[FS_PATH], a[FS_PATH], b[FS_PATH];
  scratch_make(dir, sizeof(dir), "renf");
  path_join(a, sizeof(a), dir, "a");
  path_join(b, sizeof(b), dir, "b");
  REQUIRE(make_file(a, "from a", 6));
  REQUIRE(make_file(b, "old b", 5));
  if (rename_ok(a, b)) {
    CHECK(!exists(a));
    check_text(b, "from a");
    size_t count = 0;
    char **names = list_dir(dir, &count, NULL);
    CHECK_EQ(count, 1);
    free_list(names, count);
    CHECK(rename_ok(b, b));
    check_text(b, "from a");
  }
  scratch_done(dir);
}

TEST(rename_moves_a_file_between_directories) {
  char dir[FS_PATH], d1[FS_PATH], d2[FS_PATH], from[FS_PATH], to[FS_PATH];
  scratch_make(dir, sizeof(dir), "renx");
  path_join(d1, sizeof(d1), dir, "d1");
  path_join(d2, sizeof(d2), dir, "d2");
  path_join(from, sizeof(from), d1, "f");
  path_join(to, sizeof(to), d2, "g");
  REQUIRE_POSIX(mkdir(d1, 0755));
  REQUIRE_POSIX(mkdir(d2, 0755));
  REQUIRE(make_file(from, "moving", 6));
  if (rename_ok(from, to)) {
    CHECK(!exists(from));
    check_text(to, "moving");
    CHECK_POSIX(rmdir(d1));
  }
  scratch_done(dir);
}

TEST(rename_a_directory_keeps_its_contents) {
  char dir[FS_PATH], d1[FS_PATH], d2[FS_PATH], inner[FS_PATH],
      moved[FS_PATH], into_self[FS_PATH];
  scratch_make(dir, sizeof(dir), "rend");
  path_join(d1, sizeof(d1), dir, "d1");
  path_join(d2, sizeof(d2), dir, "d2");
  path_join(inner, sizeof(inner), d1, "f");
  path_join(moved, sizeof(moved), d2, "f");
  REQUIRE_POSIX(mkdir(d1, 0755));
  REQUIRE(make_file(inner, "inside", 6));
  long long links = nlink_of(dir);
  if (rename_ok(d1, d2)) {
    CHECK(!exists(d1));
    CHECK(is_dir(d2));
    check_text(moved, "inside");
    CHECK_EQ(nlink_of(dir), links);
    path_join(into_self, sizeof(into_self), d2, "sub");
    CHECK_EQ(try_rename(d2, into_self), EINVAL);
    CHECK(is_dir(d2));
  }
  scratch_done(dir);
}

TEST(paths_with_dots_and_extra_slashes) {
  char dir[FS_PATH], sub[FS_PATH], f[FS_PATH], p[2 * FS_PATH];
  scratch_make(dir, sizeof(dir), "paths");
  path_join(sub, sizeof(sub), dir, "sub");
  path_join(f, sizeof(f), dir, "f");
  REQUIRE_POSIX(mkdir(sub, 0755));
  REQUIRE(make_file(f, "data", 4));

  const char *same[] = {"%s/./f", "%s/sub/../f", "%s//f", "/%s/f",
                        "%s/sub/./../sub/../f"};
  for (size_t i = 0; i < sizeof(same) / sizeof(same[0]); i++) {
    snprintf(p, sizeof(p), same[i], dir);
    check_text(p, "data");
  }

  snprintf(p, sizeof(p), "%s/f/", dir);
  errno = 0;
  int fd = open(p, O_RDONLY);
  CHECK_MSG(-1 == fd && ENOTDIR == errno, "open(\"%s\"): fd %d, errno %d",
            p, fd, errno);
  if (-1 != fd) {
    close(fd);
  }
  snprintf(p, sizeof(p), "%s/f/x", dir);
  errno = 0;
  CHECK_EQ(open(p, O_WRONLY | O_CREAT, 0644), -1);
  CHECK_EQ(errno, ENOTDIR);

  snprintf(p, sizeof(p), "%s/sub/", dir);
  CHECK(is_dir(p));
  snprintf(p, sizeof(p), "%s/new/", dir);
  CHECK_POSIX(mkdir(p, 0755));
  CHECK(is_dir(p));

  struct stat a, b;
  snprintf(p, sizeof(p), "%s/sub/..", dir);
  CHECK_POSIX(stat(p, &a));
  CHECK_POSIX(stat(dir, &b));
  CHECK_EQ(a.st_ino, b.st_ino);
  scratch_done(dir);
}

TEST(long_names_are_exact_or_rejected) {
  char dir[FS_PATH];
  scratch_make(dir, sizeof(dir), "long");
  const size_t lengths[] = {100, 160, 200, 230};
  for (size_t k = 0; k < sizeof(lengths) / sizeof(lengths[0]); k++) {
    size_t len = lengths[k];
    if (strlen(dir) + 1 + len >= PATH_MAX) {
      continue;
    }
    char name[256], path[FS_PATH + 256];
    snprintf(name, sizeof(name), "L%03zu-", len);
    memset(name + 5, 'a' + (int)k, len - 5);
    name[len] = '\0';
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    errno = 0;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (-1 == fd) {
      CHECK_MSG(ENAMETOOLONG == errno, "%zu-byte name: %s (errno %d)", len,
                strerror(errno), errno);
      continue;
    }
    CHECK_EQ(write(fd, "n", 1), 1);
    close(fd);
    CHECK_MSG(1 == file_size(path), "%zu-byte name: stat gives %lld", len,
              file_size(path));
    size_t count = 0;
    char **names = list_dir(dir, &count, NULL);
    bool found = false;
    for (size_t i = 0; names && i < count; i++) {
      if (0 == strncmp(names[i], name, 5)) {
        CHECK_MSG(strlen(names[i]) == len,
                  "%zu-byte name stored as %zu bytes", len, strlen(names[i]));
        found = found || 0 == strcmp(names[i], name);
      }
    }
    CHECK_MSG(found, "%zu-byte name not listed as created", len);
    free_list(names, count);
  }
  scratch_done(dir);
}

TEST(name_longer_than_255_is_rejected) {
  char prefix[64];
  snprintf(prefix, sizeof(prefix), "tfs-%d-x", (int)getpid());
  char name[300];
  size_t plen = strlen(prefix);
  memcpy(name, prefix, plen);
  memset(name + plen, 'x', 256 - plen);
  name[256] = '\0';
  char path[400];
  snprintf(path, sizeof(path), "%s/%s", fs_root(), name);

  errno = 0;
  int fd = open(path, O_WRONLY | O_CREAT, 0644);
  CHECK_MSG(-1 == fd && ENAMETOOLONG == errno,
            "256-byte name: fd %d, errno %d (%s)", fd, errno,
            strerror(errno));
  if (-1 != fd) {
    close(fd);
  }
  errno = 0;
  CHECK_EQ(mkdir(path, 0755), -1);
  CHECK_EQ(errno, ENAMETOOLONG);

  char root[FS_PATH];
  snprintf(root, sizeof(root), "%s/", fs_root());
  size_t count = 0;
  char **names = list_dir(root, &count, NULL);
  int leftovers = 0;
  for (size_t i = 0; names && i < count; i++) {
    if (0 == strncmp(names[i], prefix, plen)) {
      leftovers++;
      char p[FS_PATH + 256];
      snprintf(p, sizeof(p), "%s/%s", fs_root(), names[i]);
      rm_tree(p);
    }
  }
  free_list(names, count);
  CHECK_MSG(0 == leftovers, "%d entries were created from a 256-byte name",
            leftovers);
}

TEST(chdir_and_relative_paths) {
  char dir[FS_PATH], sub[FS_PATH], cwd[FS_PATH];
  scratch_make(dir, sizeof(dir), "chdir");
  path_join(sub, sizeof(sub), dir, "sub");

  REQUIRE_POSIX(chdir(dir));
  CHECK_STR_EQ(getcwd(cwd, sizeof(cwd)), dir);
  REQUIRE(make_file("rel", "R", 1));
  char abs[FS_PATH];
  path_join(abs, sizeof(abs), dir, "rel");
  check_text(abs, "R");

  CHECK_POSIX(mkdir("sub", 0755));
  CHECK_POSIX(chdir("sub"));
  CHECK_STR_EQ(getcwd(cwd, sizeof(cwd)), sub);
  check_text("../rel", "R");
  REQUIRE(make_file("./inner", "I", 1));
  char inner[FS_PATH];
  path_join(inner, sizeof(inner), sub, "inner");
  check_text(inner, "I");

  CHECK_POSIX(chdir(".."));
  CHECK_STR_EQ(getcwd(cwd, sizeof(cwd)), dir);
  size_t count = 0;
  char **names = list_dir(".", &count, NULL);
  CHECK_EQ(count, 2);
  free_list(names, count);

  errno = 0;
  CHECK_EQ(chdir("missing"), -1);
  CHECK_EQ(errno, ENOENT);
  errno = 0;
  CHECK_EQ(chdir("rel"), -1);
  CHECK_EQ(errno, ENOTDIR);
  CHECK_STR_EQ(getcwd(cwd, sizeof(cwd)), dir);
  errno = 0;
  CHECK(NULL == getcwd(cwd, 3));
  CHECK_EQ(errno, ERANGE);

  CHECK_POSIX(chdir("/"));
  scratch_done(dir);
}

TEST(opendir_rejects_files_and_missing_paths) {
  char dir[FS_PATH], f[FS_PATH], missing[FS_PATH];
  scratch_make(dir, sizeof(dir), "opendir");
  path_join(f, sizeof(f), dir, "f");
  path_join(missing, sizeof(missing), dir, "missing");
  REQUIRE(make_file(f, "x", 1));

  errno = 0;
  DIR *d = opendir(f);
  CHECK_MSG(!d && ENOTDIR == errno, "opendir(file): %p, errno %d", (void *)d,
            errno);
  if (d) {
    closedir(d);
  }
  errno = 0;
  d = opendir(missing);
  CHECK_MSG(!d && ENOENT == errno, "opendir(missing): %p, errno %d",
            (void *)d, errno);
  if (d) {
    closedir(d);
  }
  scratch_done(dir);
}

TEST_CASE(root_listing_has_no_duplicates, 0, TEST_SERIAL) {
  char root[FS_PATH];
  snprintf(root, sizeof(root), "%s/", fs_root());
  size_t count = 0;
  char **names = list_dir(root, &count, NULL);
  REQUIRE(names);
  for (size_t i = 0; i < count; i++) {
    for (size_t j = i + 1; j < count; j++) {
      CHECK_MSG(0 != strcmp(names[i], names[j]), "\"%s\" listed twice",
                names[i]);
    }
  }
  free_list(names, count);
}
