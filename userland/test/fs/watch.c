// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// fs_watch(): a channel that gets an empty message for every change to a
// name.
#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/fsproto.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harness.h"
#include "util.h"

// Long enough for the server to notice a close, which reaches it after
// close() has returned.
#define WATCH_WAIT_MS 5000
// How long to wait before deciding no message is coming.
#define WATCH_QUIET_MS 100

static int watch_open(const char *path) {
  int w = -1;
  REQUIRE_OK(fs_watch(path, &w));
  return w;
}

// Whether a message came within `timeout_ms`.
static bool watch_message(int w, u64 timeout_ms);

// make_file() returns before the server sees its close, which a watch made
// after it can still report.
static int watch_open_settled(const char *path) {
  int w = watch_open(path);
  for (; watch_message(w, WATCH_QUIET_MS);) {
  }
  return w;
}

static bool watch_message(int w, u64 timeout_ms) {
  u8 buf[8];
  u64 length = UINT64_MAX;
  err_t e =
      sa_ipc_recv(w, buf, sizeof(buf), &length, NULL, 0, NULL, timeout_ms);
  if (ERROR_READ_WOULD_BLOCK == e) {
    return false;
  }
  if (ERROR_TIMEOUT == e) {
    return false;
  }
  REQUIRE_OK(e);
  CHECK_EQ(length, 0);
  return true;
}

// The messages that come before none has for WATCH_WAIT_MS, stopping at
// `want`.
static int watch_count(int w, int want) {
  int got = 0;
  for (; got < want;) {
    if (!watch_message(w, WATCH_WAIT_MS)) {
      break;
    }
    got++;
  }
  return got;
}

TEST(watch_reports_a_write_once_its_connection_closes) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "watch-write");
  path_join(path, sizeof(path), dir, "theme");
  REQUIRE(make_file(path, "old", 3));
  int w = watch_open_settled(path);
  CHECK(!watch_message(w, 0));

  int fd = open(path, O_WRONLY | O_TRUNC);
  REQUIRE_POSIX(fd);
  REQUIRE(write_all(fd, "new", 3));
  CHECK(!watch_message(w, WATCH_QUIET_MS));
  REQUIRE_POSIX(close(fd));
  CHECK_EQ(watch_count(w, 1), 1);
  CHECK(!watch_message(w, WATCH_QUIET_MS));
  check_text(path, "new");

  // Opened and closed without a write: nothing changed.
  fd = open(path, O_RDWR);
  REQUIRE_POSIX(fd);
  REQUIRE_POSIX(close(fd));
  CHECK(!watch_message(w, WATCH_QUIET_MS));

  sa_close(w);
  scratch_done(dir);
}

TEST(watch_follows_the_name_through_a_rename_over_it) {
  char dir[FS_PATH], path[FS_PATH], next[FS_PATH];
  scratch_make(dir, sizeof(dir), "watch-rename");
  path_join(path, sizeof(path), dir, "theme");
  path_join(next, sizeof(next), dir, "theme.new");
  REQUIRE(make_file(path, "old", 3));
  REQUIRE(make_file(next, "new", 3));
  int w = watch_open_settled(path);

  // Sent before the rename is answered.
  REQUIRE_POSIX(rename(next, path));
  CHECK(watch_message(w, 0));
  CHECK(!watch_message(w, 0));

  // The name now links to what was theme.new; a write to it counts.
  int fd = open(path, O_WRONLY | O_APPEND);
  REQUIRE_POSIX(fd);
  REQUIRE(write_all(fd, "er", 2));
  REQUIRE_POSIX(close(fd));
  CHECK_EQ(watch_count(w, 1), 1);
  check_text(path, "newer");

  sa_close(w);
  scratch_done(dir);
}

TEST(watch_on_a_missing_name_sees_it_created_and_removed) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "watch-missing");
  path_join(path, sizeof(path), dir, "theme");
  int w = watch_open(path);
  CHECK(!watch_message(w, 0));

  // Once, when make_file() closes: not while the file is still empty.
  REQUIRE(make_file(path, "x", 1));
  CHECK_EQ(watch_count(w, 1), 1);
  CHECK(!watch_message(w, WATCH_QUIET_MS));

  REQUIRE_POSIX(unlink(path));
  CHECK(watch_message(w, 0));

  sa_close(w);
  scratch_done(dir);
}

TEST(watch_reports_a_new_file_when_its_creator_closes) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "watch-create");
  path_join(path, sizeof(path), dir, "theme");
  int w = watch_open(path);
  int fd = open(path, O_WRONLY | O_CREAT, 0644);
  REQUIRE_POSIX(fd);
  CHECK(!watch_message(w, WATCH_QUIET_MS));
  REQUIRE(write_all(fd, "x", 1));
  CHECK(!watch_message(w, WATCH_QUIET_MS));
  REQUIRE_POSIX(close(fd));
  CHECK_EQ(watch_count(w, 1), 1);
  sa_close(w);
  scratch_done(dir);
}

static int touch_later(void *arg) {
  sleep_ms(100);
  return make_file(arg, "y", 1) ? 0 : 1;
}

TEST(watch_wakes_a_waiting_receive) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "watch-wait");
  path_join(path, sizeof(path), dir, "theme");
  int w = watch_open(path);
  int child = test_spawn(touch_later, path);
  CHECK_EQ(watch_count(w, 1), 1);
  CHECK_EQ(test_wait(child, WATCH_WAIT_MS), 0);
  sa_close(w);
  scratch_done(dir);
}

TEST(watch_ends_with_its_directory) {
  char dir[FS_PATH], sub[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "watch-rmdir");
  path_join(sub, sizeof(sub), dir, "d");
  path_join(path, sizeof(path), sub, "theme");
  REQUIRE_POSIX(mkdir(sub, 0755));
  int w = watch_open(path);

  REQUIRE_POSIX(rmdir(sub));
  u8 buf[8];
  u64 length;
  CHECK_ERR(sa_ipc_recv(w, buf, sizeof(buf), &length, NULL, 0, NULL, 0),
            ERROR_IPC_CHANNEL_CLOSED);

  sa_close(w);
  scratch_done(dir);
}

TEST(watch_drops_messages_a_full_queue_has_no_room_for) {
  enum { RENAMES = 4000 };
  char dir[FS_PATH], path[FS_PATH], other[FS_PATH];
  scratch_make(dir, sizeof(dir), "watch-full");
  path_join(path, sizeof(path), dir, "theme");
  path_join(other, sizeof(other), dir, "other");
  REQUIRE(make_file(other, "x", 1));
  int w = watch_open(path);
  for (int i = 0; i < RENAMES / 2; i++) {
    REQUIRE_POSIX(rename(other, path));
    REQUIRE_POSIX(rename(path, other));
  }
  int got = 0;
  for (; watch_message(w, 0);) {
    got++;
  }
  CHECK_GT(got, 0);
  CHECK_LT(got, RENAMES);
  test_note("%d of %d messages queued", got, RENAMES);
  sa_close(w);
  scratch_done(dir);
}

TEST(watch_closed_by_the_client_is_forgotten) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "watch-close");
  path_join(path, sizeof(path), dir, "theme");
  for (int i = 0; i < 100; i++) {
    sa_close(watch_open(path));
  }
  REQUIRE(make_file(path, "x", 1));
  int w = watch_open(path);
  REQUIRE_POSIX(unlink(path));
  CHECK(watch_message(w, 0));
  sa_close(w);
  scratch_done(dir);
}

// fs_watch() on a connection the caller holds.
static err_t watch_on(int connection, const char *path, int *out_od) {
  static struct fs_request req;
  static struct fs_reply reply;
  memset(&req, 0, FS_REQUEST_HEADER_SIZE);
  req.op = FS_OP_WATCH;
  strlcpy(req.path, path, sizeof(req.path));
  int reply_od;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_ipc_call(connection, &req,
                       FS_REQUEST_HEADER_SIZE + strlen(path) + 1, NULL, 0,
                       &reply_od, TIMEOUT_IPC_DEFAULT))) {
    return e;
  }
  u64 length;
  if (ERROR_SUCCESS !=
      (e = sa_ipc_recv(reply_od, &reply, sizeof(reply), &length, NULL, 0, NULL,
                       WATCH_WAIT_MS))) {
    goto err_watch_on;
  }
  if (ERROR_SUCCESS != (e = reply.status)) {
    goto err_watch_on;
  }
  *out_od = reply_od;
  return ERROR_SUCCESS;
err_watch_on:
  sa_close(reply_od);
  return e;
}

TEST(watch_refuses_a_removed_directory_still_open) {
  char dir[FS_PATH], sub[FS_PATH];
  int w;
  scratch_make(dir, sizeof(dir), "watch-removed");
  path_join(sub, sizeof(sub), dir, "d");
  REQUIRE_POSIX(mkdir(sub, 0755));
  int fd = open(sub, O_RDONLY | O_DIRECTORY);
  REQUIRE_POSIX(fd);
  REQUIRE_OK(watch_on(fd, "theme", &w));
  sa_close(w);

  REQUIRE_POSIX(rmdir(sub));
  w = -1;
  CHECK_ERR(watch_on(fd, "theme", &w), ERROR_NO_FILE);
  CHECK_EQ(w, -1);
  REQUIRE_POSIX(close(fd));
  scratch_done(dir);
}

TEST(watch_refuses_a_file_named_as_a_directory) {
  char dir[FS_PATH], path[FS_PATH], slashed[FS_PATH];
  int w = -1;
  scratch_make(dir, sizeof(dir), "watch-slash");
  path_join(path, sizeof(path), dir, "theme");
  REQUIRE(make_file(path, "x", 1));
  snprintf(slashed, sizeof(slashed), "%s/", path);
  CHECK_ERR(fs_watch(slashed, &w), ERROR_NOT_A_DIRECTORY);
  CHECK_EQ(w, -1);
  scratch_done(dir);
}

TEST(watch_refuses_a_missing_directory) {
  char dir[FS_PATH], missing[FS_PATH];
  int w = -1;
  scratch_make(dir, sizeof(dir), "watch-refuse");
  path_join(missing, sizeof(missing), dir, "no/theme");
  CHECK_ERR(fs_watch(missing, &w), ERROR_NO_FILE);
  CHECK_EQ(w, -1);
  scratch_done(dir);
}
