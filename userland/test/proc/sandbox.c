// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <mount_table.h>
#include <netinet/in.h>
#include <sandbox.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harness.h"
#include "proc.h"
#include "report.h"

static void sandbox_with_allocator(struct sandbox *sb) {
  sandbox_init(sb);
  int allocator;
  REQUIRE_OK(sa_alloc_mint(sa_default_allocator(), ALLOC_TIER_BEST_EFFORT,
                           ((u64)64 << 20) / 4096, &allocator));
  REQUIRE_POSIX(sandbox_add_mount(sb, "/mem/self", allocator, O_RDWR));
  REQUIRE_POSIX(sandbox_keep_od(sb, 1));
}

struct confined_cat {
  const char *root;
  const char *file;
};

static void exec_confined_cat(void *arg) {
  const struct confined_cat *k = arg;
  // With any of 0 to 2 closed, cat opens "/dev/null", which "/" here lacks.
  int input = REQUIRE_POSIX(dup(1));
  REQUIRE(stdin_from(input));
  REQUIRE_POSIX(dup2(1, 2));
  struct sandbox sb;
  sandbox_with_allocator(&sb);
  REQUIRE_POSIX(sandbox_keep_od(&sb, 0));
  REQUIRE_POSIX(sandbox_keep_od(&sb, 2));
  REQUIRE_POSIX(sandbox_bind(&sb, k->root, "/", O_RDONLY));
  char *argv[] = {"/bin/cat", (char *)k->file, NULL};
  execv_sandboxed("/bin/cat", argv, &sb);
  test_note("execv_sandboxed: %s (errno %d)", strerror(errno), errno);
}

static int confined_cat(const char *root, const char *file, struct capture *c) {
  struct confined_cat k = {root, file};
  REQUIRE(capture_run(exec_confined_cat, &k, c));
  return c->code;
}

TEST_CASE(sandbox_bind_confines_the_child, 20000, 0) {
  char dir[96], inside[160];
  scratch_path(dir, sizeof(dir), "sandbox");
  REQUIRE_POSIX(mkdir(dir, 0755));
  snprintf(inside, sizeof(inside), "%s/inside.txt", dir);
  REQUIRE(write_file(inside, "inside\n", 7));

  struct capture c;
  CHECK_EQ(confined_cat(dir, "/inside.txt", &c), 0);
  CHECK_STR_EQ(c.data, "inside\n");
  capture_free(&c);

  static const char outside[] = "outside the sandbox\n";
  char outside_path[96];
  scratch_path(outside_path, sizeof(outside_path), "outside.txt");
  REQUIRE(write_file(outside_path, outside, sizeof(outside) - 1));
  static const char *const escapes[] = {"/", "/../", "../", "/../../",
                                        "/./../"};
  for (size_t i = 0; i < sizeof(escapes) / sizeof(escapes[0]); i++) {
    char escape[160];
    snprintf(escape, sizeof(escape), "%s%s", escapes[i], outside_path + 1);
    int code = confined_cat(dir, escape, &c);
    CHECK_MSG(0 != code, "cat %s inside the sandbox exited 0", escape);
    CHECK_MSG(NULL == strstr(c.data, outside), "cat %s read the file outside",
              escape);
    capture_free(&c);
  }
  CHECK_POSIX(unlink(outside_path));
  CHECK_POSIX(unlink(inside));
  CHECK_POSIX(rmdir(dir));
}

#define PROBE_CLOSED_OD 40
#define PROBE_OPEN_OD 41

TEST_CASE(helper_od_probe, 0, TEST_EXPLICIT) {
  const char *closed = getenv("PROC_PROBE_CLOSED");
  const char *open = getenv("PROC_PROBE_OPEN");
  REQUIRE(closed && open);
  if ('\0' != *closed) {
    CHECK_MSG(!od_is_open(atoi(closed)), "od %s survived the strip", closed);
  }
  CHECK_MSG(od_is_open(atoi(open)), "od %s was closed", open);
}

static void exec_od_probe(void *arg) {
  bool keep_all = *(bool *)arg;
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_dup2(r, PROBE_CLOSED_OD));
  REQUIRE_OK(sa_dup2(w, PROBE_OPEN_OD));
  close(r);
  close(w);
  struct sandbox sb;
  sandbox_with_allocator(&sb);
  REQUIRE_POSIX(sandbox_keep_od(&sb, PROBE_OPEN_OD));
  char buf[16];
  if (keep_all) {
    sandbox_keep_all_fds(&sb);
    setenv("PROC_PROBE_CLOSED", "", 1);
    snprintf(buf, sizeof(buf), "%d", PROBE_CLOSED_OD);
    setenv("PROC_PROBE_OPEN", buf, 1);
  } else {
    snprintf(buf, sizeof(buf), "%d", PROBE_CLOSED_OD);
    setenv("PROC_PROBE_CLOSED", buf, 1);
    snprintf(buf, sizeof(buf), "%d", PROBE_OPEN_OD);
    setenv("PROC_PROBE_OPEN", buf, 1);
  }
  char *argv[] = {"/test/proc", "proc.helper_od_probe", NULL};
  execv_sandboxed(argv[0], argv, &sb);
  test_note("execv_sandboxed: %s (errno %d)", strerror(errno), errno);
}

static void check_probe(bool keep_all) {
  struct capture c;
  REQUIRE(capture_run(exec_od_probe, &keep_all, &c));
  CHECK_EQ(c.code, 0);
  if (0 != c.code) {
    test_note("helper said: %.400s", c.data);
  }
  CHECK(NULL != strstr(c.data, "PASS"));
  capture_free(&c);
}

TEST(sandbox_strip_closes_ods_not_kept) {
  check_probe(false);
}

TEST(sandbox_keep_all_keeps_every_od) {
  check_probe(true);
}

// Refused before the strip, so the caller keeps everything it had.
static int exec_without_allocator(void *arg) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  struct sandbox sb;
  sandbox_init(&sb);
  REQUIRE_POSIX(sandbox_keep_od(&sb, 1));
  char *argv[] = {"/bin/true", NULL};
  errno = 0;
  int rc = execv_sandboxed(argv[0], argv, &sb);
  CHECK_EQ(rc, -1);
  CHECK_NE(errno, 0);
  CHECK(od_is_open(r));
  CHECK(od_is_open(w));
  return 0;
}

TEST(sandbox_exec_without_allocator_fails_cleanly) {
  CHECK_EQ(test_wait(test_spawn(exec_without_allocator, NULL), 10000), 0);
}

static int exec_missing_sandboxed(void *arg) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  struct sandbox sb;
  sandbox_with_allocator(&sb);
  char path[96];
  scratch_path(path, sizeof(path), "nope");
  char *argv[] = {path, NULL};
  errno = 0;
  CHECK_EQ(execv_sandboxed(path, argv, &sb), -1);
  CHECK_EQ(errno, ENOENT);
  CHECK(od_is_open(r));
  CHECK(od_is_open(w));
  return 0;
}

TEST(sandbox_exec_of_missing_path_strips_nothing) {
  CHECK_EQ(test_wait(test_spawn(exec_missing_sandboxed, NULL), 10000), 0);
}

// Straight to the server: libc's mount table must not be what refuses these.
static int open_beneath(int connection, const char *path, int flags) {
  int reply_od;
  int offered;
  if (0 != open_async_on(connection, path, flags, &reply_od, &offered)) {
    return -1;
  }
  return open_result(reply_od, offered);
}

static bool refused(int od) {
  if (-1 == od) {
    return true;
  }
  close(od);
  return false;
}

TEST(read_only_connection_refuses_create_and_truncate) {
  char dir[96], kept[160], created[160];
  scratch_path(dir, sizeof(dir), "ro");
  REQUIRE_POSIX(mkdir(dir, 0755));
  snprintf(kept, sizeof(kept), "%s/kept", dir);
  snprintf(created, sizeof(created), "%s/created", dir);
  REQUIRE(write_file(kept, "hello", 5));

  int ro = REQUIRE_POSIX(open(dir, O_RDONLY));
  CHECK(refused(open_beneath(ro, "kept", O_RDONLY | O_TRUNC)));
  struct stat st;
  CHECK_POSIX(stat(kept, &st));
  CHECK_EQ(st.st_size, 5);
  CHECK(refused(open_beneath(ro, "created", O_RDONLY | O_CREAT)));
  CHECK_EQ(stat(created, &st), -1);
  close(ro);

  unlink(created);
  CHECK_POSIX(unlink(kept));
  CHECK_POSIX(rmdir(dir));
}

TEST(file_connection_is_not_walked_as_a_directory) {
  char path[96];
  scratch_path(path, sizeof(path), "dirent");
  // One ext2 dirent naming "a" -> inode 2 (the root), type directory.
  u8 entry[12] = {2, 0, 0, 0, 12, 0, 1, 2, 'a', 0, 0, 0};
  REQUIRE(write_file(path, entry, sizeof(entry)));

  int file = REQUIRE_POSIX(open(path, O_RDONLY));
  CHECK(refused(open_beneath(file, "a", O_RDONLY)));
  CHECK(refused(open_beneath(file, "a/init.sh", O_RDONLY)));
  close(file);
  CHECK_POSIX(unlink(path));
}

TEST(netd_socket_is_not_a_directory) {
  int sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (-1 == sock) {
    test_skip("no udp socket: %s (errno %d)", strerror(errno), errno);
  }
  CHECK(refused(open_beneath(sock, "udp", O_RDWR)));
  CHECK(refused(open_beneath(sock, "", O_RDWR)));
  close(sock);
}

static bool allowed(int od) {
  if (-1 == od) {
    return false;
  }
  close(od);
  return true;
}

// <dir>/inner/in and <dir>/out: "inner" is the scope, "out" what it must not
// reach.
struct scope_tree {
  char dir[96];
  char inner[128];
  char in[160];
  char out[160];
};

static void scope_tree_make(struct scope_tree *t) {
  scratch_path(t->dir, sizeof(t->dir), "scope");
  snprintf(t->inner, sizeof(t->inner), "%s/inner", t->dir);
  snprintf(t->in, sizeof(t->in), "%s/in", t->inner);
  snprintf(t->out, sizeof(t->out), "%s/out", t->dir);
  REQUIRE_POSIX(mkdir(t->dir, 0755));
  REQUIRE_POSIX(mkdir(t->inner, 0755));
  REQUIRE(write_file(t->in, "in", 2));
  REQUIRE(write_file(t->out, "out", 3));
}

static void scope_tree_remove(struct scope_tree *t) {
  CHECK_POSIX(unlink(t->in));
  CHECK_POSIX(unlink(t->out));
  CHECK_POSIX(rmdir(t->inner));
  CHECK_POSIX(rmdir(t->dir));
}

TEST(directory_connection_contains_its_paths) {
  struct scope_tree t;
  scope_tree_make(&t);
  int scope = REQUIRE_POSIX(open(t.inner, O_RDONLY));
  CHECK(allowed(open_beneath(scope, "in", O_RDONLY)));

  const char *escapes[] = {"../out",  "../../../../out", "./../out",
                           "..//out", ".//..//out",      t.out};
  for (size_t i = 0; i < sizeof(escapes) / sizeof(escapes[0]); i++) {
    CHECK_MSG(refused(open_beneath(scope, escapes[i], O_RDONLY)),
              "\"%s\" beneath the scope reached outside it", escapes[i]);
  }
  int nested = open_beneath(scope, ".", O_RDONLY);
  CHECK_NE(nested, -1);
  if (-1 != nested) {
    CHECK(refused(open_beneath(nested, "../out", O_RDONLY)));
    close(nested);
  }
  close(scope);
  scope_tree_remove(&t);
}

TEST(read_only_connection_does_not_widen_to_write) {
  struct scope_tree t;
  scope_tree_make(&t);
  int ro = REQUIRE_POSIX(open(t.inner, O_RDONLY));
  int w = open_beneath(ro, "in", O_RDWR);
  if (-1 != w) {
    CHECK_LE(write(w, "x", 1), 0);
    close(w);
  }
  close(ro);
  size_t length = 0;
  char *data = read_file(t.in, &length);
  CHECK(data && 2 == length && 0 == memcmp(data, "in", 2));
  free(data);
  scope_tree_remove(&t);
}

// sandbox_enter() cannot be undone, so each of these runs in its own child.
static void enter_keeping_reports(struct sandbox *sb, const char *source) {
  REQUIRE_POSIX(sandbox_keep_od(sb, 1));
  REQUIRE_POSIX(sandbox_keep_od(sb, TEST_REPORT_OD));
  REQUIRE_POSIX(sandbox_bind(sb, source, "/", O_RDONLY));
  REQUIRE_POSIX(sandbox_enter(sb));
}

static int enter_drops_names(void *arg) {
  const struct scope_tree *t = arg;
  CHECK(allowed(open("/dev/", O_RDWR)));

  struct sandbox sb;
  sandbox_init_base(&sb);
  enter_keeping_reports(&sb, t->inner);
  CHECK(refused(open("/dev/", O_RDWR)));
  CHECK(allowed(open("/in", O_RDONLY)));
  CHECK(refused(open("/../out", O_RDONLY)));

  // An identity bind: "/" is the scoped root now, not the original one.
  sandbox_clear(&sb);
  REQUIRE_POSIX(sandbox_keep_allocator(&sb));
  enter_keeping_reports(&sb, "/");
  CHECK(refused(open("/../out", O_RDONLY)));
  CHECK(allowed(open("/in", O_RDONLY)));

  CHECK_EQ(mkdir("/escape", 0755), -1);
  int w = open("/in", O_RDWR);
  if (-1 != w) {
    CHECK_LE(write(w, "x", 1), 0);
    close(w);
  }
  sandbox_free(&sb);
  return 0;
}

TEST(sandbox_enter_drops_names_and_ods) {
  struct scope_tree t;
  scope_tree_make(&t);
  CHECK_EQ(test_wait(test_spawn(enter_drops_names, &t), 10000), 0);
  size_t length = 0;
  char *data = read_file(t.in, &length);
  CHECK(data && 2 == length && 0 == memcmp(data, "in", 2));
  free(data);
  scope_tree_remove(&t);
}

#define REVOKE_PARKED_OD 200

static int revoke_names(void *arg) {
  const struct scope_tree *t = arg;
  struct sandbox sb;
  sandbox_init_base(&sb);
  enter_keeping_reports(&sb, t->inner);
  int d = REQUIRE_POSIX(open("/", O_RDONLY));

  sandbox_clear(&sb);
  errno = 0;
  CHECK_EQ(sandbox_revoke(&sb, "/nothing/"), -1);
  CHECK_EQ(errno, ENOENT);
  errno = 0;
  CHECK_EQ(sandbox_revoke_od(&sb, d), -1);
  CHECK_EQ(errno, ENOENT);
  REQUIRE_POSIX(sandbox_add_mount(&sb, "/w/", d, O_RDONLY));
  CHECK_EQ(sandbox_revoke(&sb, "/w"), 0);
  REQUIRE_POSIX(sandbox_add_mount(&sb, "/z/", d, O_RDONLY));
  REQUIRE_POSIX(sandbox_revoke_od(&sb, d));
  CHECK_EQ(sandbox_revoke_od(&sb, d), -1);

  // One od under two names survives losing one of them.
  sandbox_clear(&sb);
  REQUIRE_POSIX(sandbox_keep_allocator(&sb));
  REQUIRE_POSIX(sandbox_add_mount(&sb, "/x/", d, O_RDONLY));
  REQUIRE_POSIX(sandbox_add_mount(&sb, "/y/", d, O_RDONLY));
  REQUIRE_POSIX(sandbox_revoke(&sb, "/x/"));
  enter_keeping_reports(&sb, "/");
  CHECK(refused(open("/x/in", O_RDONLY)));
  CHECK(allowed(open("/y/in", O_RDONLY)));

  // Not `d` itself: once closed, its number goes to libc's next reply channel.
  REQUIRE_POSIX(dup2(d, REVOKE_PARKED_OD));

  // The last name goes, so the od falls out of the keep list.
  sandbox_clear(&sb);
  REQUIRE_POSIX(sandbox_keep_allocator(&sb));
  enter_keeping_reports(&sb, "/");
  CHECK(refused(open("/y/in", O_RDONLY)));
  CHECK(refused(open_beneath(REVOKE_PARKED_OD, "in", O_RDONLY)));
  CHECK(allowed(open("/in", O_RDONLY)));
  sandbox_free(&sb);
  return 0;
}

TEST(sandbox_revoke_drops_one_name_at_a_time) {
  struct scope_tree t;
  scope_tree_make(&t);
  CHECK_EQ(test_wait(test_spawn(revoke_names, &t), 10000), 0);
  scope_tree_remove(&t);
}
