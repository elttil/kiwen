// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harness.h"
#include "proc.h"

static void expect_output(const char *script, const char *want) {
  struct capture c;
  REQUIRE(capture_script(script, &c));
  CHECK_EQ(c.code, 0);
  CHECK_STR_EQ(c.data, want);
  capture_free(&c);
}

static void expect_status(const char *script, int want) {
  struct capture c;
  REQUIRE(capture_script(script, &c));
  CHECK_MSG(want == c.code, "\"%s\": exit %d, want %d", script, c.code, want);
  capture_free(&c);
}

TEST(shell_echo_in_order) {
  expect_output("echo hello\n", "hello\n");
  expect_output("echo one\necho two\necho three\n", "one\ntwo\nthree\n");
}

TEST(shell_pipelines) {
  expect_output("echo hello pipes | cat\n", "hello pipes\n");
  expect_output("echo abc | cat | cat\n", "abc\n");
  expect_output("echo one two three four | wc -w\n", "4\n");
}

TEST(shell_bounded_reader_in_a_pipeline) {
  char path[96], script[256];
  scratch_path(path, sizeof(path), "lines");
  REQUIRE(write_file(path, "l1\nl2\nl3\nl4\nl5\n", 15));
  snprintf(script, sizeof(script), "cat %s | head -n 2\n", path);
  expect_output(script, "l1\nl2\n");
  CHECK_POSIX(unlink(path));
}

TEST_CASE(shell_bulk_through_a_pipe, 30000, 0) {
  struct stat st;
  REQUIRE_POSIX(stat("/bin/minibox", &st));
  char want[32];
  snprintf(want, sizeof(want), "%lld\n", (long long)st.st_size);
  expect_output("cat /bin/minibox | wc -c\n", want);
}

TEST(shell_redirect_then_read_back) {
  char path[96], script[512];
  scratch_path(path, sizeof(path), "redir");
  snprintf(script, sizeof(script),
           "echo redirected > %s\ncat %s\necho appended >> %s\ncat %s\n", path,
           path, path, path);
  expect_output(script, "redirected\nredirected\nappended\n");
  size_t length = 0;
  char *content = read_file(path, &length);
  if (content) {
    CHECK_STR_EQ(content, "redirected\nappended\n");
    free(content);
  }
  CHECK_POSIX(unlink(path));
}

TEST(shell_exit_status) {
  expect_status("true\n", 0);
  expect_status("false || exit 7\n", 7);
  expect_status("true && exit 5\n", 5);
  expect_status("false && exit 5\n", 0);
  expect_status("true || exit 9\n", 0);
  expect_status("exit 300\n", 2);
  expect_status("exit 42\necho unreachable\n", 42);
}

TEST(shell_cd_is_seen_by_its_children) {
  expect_output("cd /bin\npwd\n", "/bin\n");
}

TEST(shell_missing_command_does_not_stop_the_script) {
  expect_output("no-such-command-here\necho after\n", "after\n");
}
