// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// The POSIX faces of process control: waitpid() by pid, and what a pipeline
// does when its reader leaves first.
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "harness.h"
#include "proc.h"

static int waitpid_stranger(void *arg) {
  (void)arg;
  pid_t sleeper = fork();
  if (0 == sleeper) {
    msleep(3000);
    _exit(0);
  }
  if (-1 == sleeper) {
    return 4;
  }
  // No child of ours has this pid, whatever else is still running.
  int status = 0;
  errno = 0;
  u64 start = test_now_ns();
  pid_t r = waitpid(sleeper + 100000, &status, 0);
  int saved = errno;
  u64 ms = (test_now_ns() - start) / 1000000;
  CHECK_EQ(r, -1);
  CHECK_EQ(saved, ECHILD);
  CHECK_MSG(ms < 1000, "waitpid() for a pid that is no child took %llu ms",
            (unsigned long long)ms);
  // And the real child is still there to be waited for.
  CHECK_EQ(waitpid(sleeper, &status, 0), sleeper);
  CHECK(WIFEXITED(status) && 0 == WEXITSTATUS(status));
  return 0;
}

TEST_CASE(waitpid_for_a_stranger_fails_without_waiting, 20000, 0) {
  CHECK_EQ(test_wait(test_spawn(waitpid_stranger, NULL), 15000), 0);
}

static int waitpid_statuses(void *arg) {
  (void)arg;
  pid_t a = fork();
  if (0 == a) {
    _exit(7);
  }
  pid_t b = fork();
  if (0 == b) {
    _exit(9);
  }
  int status = 0;
  // b first, though a may well have exited first.
  CHECK_EQ(waitpid(b, &status, 0), b);
  CHECK(WIFEXITED(status));
  CHECK_EQ(WEXITSTATUS(status), 9);
  CHECK_EQ(waitpid(a, &status, 0), a);
  CHECK_EQ(WEXITSTATUS(status), 7);
  errno = 0;
  CHECK_EQ(waitpid(a, &status, 0), -1);
  CHECK_EQ(errno, ECHILD);
  errno = 0;
  CHECK_EQ(waitpid(-1, &status, WNOHANG), -1);
  CHECK_EQ(errno, ECHILD);
  errno = 0;
  CHECK_EQ(wait(NULL), -1);
  CHECK_EQ(errno, ECHILD);
  errno = 0;
  CHECK_EQ(waitpid(-1, &status, 0x40000000), -1);
  CHECK_EQ(errno, EINVAL);

  pid_t slow = fork();
  if (0 == slow) {
    msleep(300);
    _exit(1);
  }
  CHECK_EQ(waitpid(slow, &status, WNOHANG), 0);
  CHECK_EQ(waitpid(-1, &status, 0), slow);
  CHECK_EQ(WEXITSTATUS(status), 1);
  return 0;
}

TEST(waitpid_by_pid_in_any_order) {
  CHECK_EQ(test_wait(test_spawn(waitpid_statuses, NULL), 8000), 0);
}

// A writer that never checks write() has to be stopped by something once
// its reader is gone. Explicit: where nothing stops it, `yes` spins for the
// rest of the run.
TEST_CASE(shell_writer_stops_when_its_reader_exits, 20000, TEST_EXPLICIT) {
  struct capture c;
  REQUIRE(capture_script("yes | head -n 3\necho done\n", &c));
  CHECK_STR_EQ(c.data, "y\ny\ny\ndone\n");
  capture_free(&c);
}

TEST_CASE(shell_long_pipeline_and_quoting, 30000, 0) {
  struct capture c;
  REQUIRE(capture_script(
      "echo deep | cat | cat | cat | cat | cat | cat | cat\n", &c));
  CHECK_STR_EQ(c.data, "deep\n");
  capture_free(&c);
  REQUIRE(capture_script("echo \"two  spaces\" | wc -c\n", &c));
  CHECK_STR_EQ(c.data, "12\n");
  capture_free(&c);
  REQUIRE(capture_script("echo a # comment\necho b\n", &c));
  CHECK_STR_EQ(c.data, "a\nb\n");
  capture_free(&c);
  // A reader that stops early while its writer has far more than a pipe
  // holds.
  REQUIRE(capture_script("cat /bin/minibox | head -c 5 | wc -c\necho end\n",
                         &c));
  CHECK_STR_EQ(c.data, "5\nend\n");
  capture_free(&c);
}
