// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "harness.h"
#include "proc.h"

static int mark(int od) {
  return fcntl(od, F_SETFD, FD_CLOEXEC);
}

TEST(cloexec_flag_follows_the_od_not_the_object) {
  int ends[2];
  REQUIRE_POSIX(pipe(ends));
  CHECK_EQ(fcntl(ends[0], F_GETFD), 0);
  CHECK_POSIX(mark(ends[0]));
  CHECK_EQ(fcntl(ends[0], F_GETFD), FD_CLOEXEC);
  CHECK_EQ(fcntl(ends[1], F_GETFD), 0);

  int copy = dup(ends[0]);
  REQUIRE_GE(copy, 0);
  CHECK_EQ(fcntl(copy, F_GETFD), 0);

  CHECK_POSIX(mark(copy));
  CHECK_EQ(dup2(ends[1], copy), copy);
  CHECK_EQ(fcntl(copy, F_GETFD), 0);

  CHECK_POSIX(mark(copy));
  CHECK_EQ(dup2(copy, copy), copy);
  CHECK_EQ(fcntl(copy, F_GETFD), FD_CLOEXEC);

  CHECK_POSIX(fcntl(copy, F_SETFD, 0));
  CHECK_EQ(fcntl(copy, F_GETFD), 0);

  CHECK_POSIX(mark(copy));
  close(copy);
  int reused = dup(ends[1]);
  REQUIRE_EQ(reused, copy);
  CHECK_EQ(fcntl(reused, F_GETFD), 0);

  close(reused);
  close(ends[0]);
  close(ends[1]);
}

TEST(cloexec_closed_od_is_ebadf) {
  int ends[2];
  REQUIRE_POSIX(pipe(ends));
  close(ends[0]);
  close(ends[1]);
  errno = 0;
  CHECK_EQ(fcntl(ends[0], F_GETFD), -1);
  CHECK_EQ(errno, EBADF);
  errno = 0;
  CHECK_EQ(fcntl(ends[0], F_SETFD, FD_CLOEXEC), -1);
  CHECK_EQ(errno, EBADF);
}

TEST(cloexec_fork_inherits_the_mark) {
  int ends[2];
  REQUIRE_POSIX(pipe(ends));
  REQUIRE_POSIX(mark(ends[0]));
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    _exit(FD_CLOEXEC == fcntl(ends[0], F_GETFD) && 0 == fcntl(ends[1], F_GETFD)
              ? CHILD_OK
              : CHILD_RESULT_LOST);
  }
  CHECK_EQ(reap_within(child, 10000), CHILD_OK);
  close(ends[0]);
  close(ends[1]);
}

static int env_od(const char *name) {
  const char *value = getenv(name);
  return value ? atoi(value) : -1;
}

TEST_CASE(helper_cloexec_probe, 0, TEST_EXPLICIT) {
  int marked = env_od("CLOEXEC_MARKED");
  int plain = env_od("CLOEXEC_PLAIN");
  int moved = env_od("CLOEXEC_MOVED");
  REQUIRE(marked >= 0 && plain >= 0 && moved >= 0);
  CHECK(!od_is_open(marked));
  CHECK(od_is_open(plain));
  CHECK(od_is_open(moved));
  CHECK_EQ(fcntl(moved, F_GETFD), 0);
}

static void set_env_od(const char *name, int od) {
  char text[16];
  snprintf(text, sizeof(text), "%d", od);
  setenv(name, text, 1);
}

static void exec_cloexec_probe(void *arg) {
  (void)arg;
  int a[2];
  int b[2];
  if (-1 == pipe(a) || -1 == pipe(b) || -1 == mark(a[0]) || -1 == mark(a[1])) {
    _exit(CHILD_RESULT_LOST);
  }
  int moved = dup(b[1]);
  if (-1 == moved || -1 == mark(moved) || moved != dup2(a[1], moved)) {
    _exit(CHILD_RESULT_LOST);
  }
  set_env_od("CLOEXEC_MARKED", a[0]);
  set_env_od("CLOEXEC_PLAIN", b[0]);
  set_env_od("CLOEXEC_MOVED", moved);
  char *argv[] = {"/test/proc", "proc.helper_cloexec_probe", NULL};
  execv(argv[0], argv);
}

TEST(cloexec_exec_closes_marked_ods_only) {
  struct capture c;
  REQUIRE(capture_run(exec_cloexec_probe, NULL, &c));
  CHECK_EQ(c.code, 0);
  if (0 != c.code) {
    test_note("helper said: %.400s", c.data);
  }
  CHECK(NULL != strstr(c.data, "PASS"));
  capture_free(&c);
}

TEST(cloexec_failed_exec_closes_nothing) {
  int ends[2];
  REQUIRE_POSIX(pipe(ends));
  REQUIRE_POSIX(mark(ends[0]));
  char *argv[] = {"/no/such/program", NULL};
  CHECK_EQ(execv(argv[0], argv), -1);
  CHECK(od_is_open(ends[0]));
  CHECK_EQ(fcntl(ends[0], F_GETFD), FD_CLOEXEC);
  close(ends[0]);
  close(ends[1]);
}
