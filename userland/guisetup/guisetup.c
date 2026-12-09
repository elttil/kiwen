// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <async_fs.h>
#include <mount_table.h>
#include <sys/gfxproto.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"

#define LOG(fmt, ...) logmsg("guisetup", fmt, ##__VA_ARGS__)

// Serves wmx's "/graphics/self/": "claim"/"frame"/"ctl" from the display
// host, "keyboard"/"mouse" from ps2d, so the display never holds input.
static int display = -1, keyboard_fd = -1, mouse_fd = -1;
static int seat_conn = -1;
static int claim_conn = -1;  // our end of the claim channel wmx holds
static int display_claim = -1; // the display host's claim connection
static bool keyboard_given = false, mouse_given = false;

static err_t open_on(int od, const char *path, int flags, int *out_od) {
  u64 request_id;
  if (-1 == open_async_on(od, path, flags, &request_id)) {
    return ERROR_NO_FILE;
  }
  return open_result_status(request_id, out_od);
}

// Replied here rather than returned: this process would keep a reference
// to a returned od, and holding "ctl" would hide wmx going away.
static err_t hand_over(int od, u64 request_id, int reply) {
  fs_server_reply(request_id, reply, ERROR_SUCCESS, NULL, 0, od);
  close(od);
  return ERROR_OPEN_WOULD_BLOCK;
}

static err_t seat_open(int connection, const char *path, int flags,
                       int *out_client, int *out_server, u64 request_id,
                       int reply) {
  if (connection == seat_conn) {
    if (0 != strcmp(path, "claim")) {
      return ERROR_NO_FILE;
    }
    if (-1 != claim_conn) {
      return ERROR_FILE_ALREADY_EXISTS;
    }
    err_t e;
    if (ERROR_SUCCESS !=
        (e = open_on(display, "claim", flags, &display_claim))) {
      return e;
    }
    int reader, writer;
    if (ERROR_SUCCESS != (e = sa_channel(&reader, &writer))) {
      close(display_claim);
      display_claim = -1;
      return e;
    }
    claim_conn = reader;
    *out_client = writer;
    *out_server = reader;
    return ERROR_SUCCESS;
  }
  if (connection != claim_conn) {
    return ERROR_NO_FILE;
  }
  if (0 == strcmp(path, "frame") || 0 == strcmp(path, "ctl")) {
    int od;
    err_t e;
    if (ERROR_SUCCESS != (e = open_on(display_claim, path, flags, &od))) {
      return e;
    }
    return hand_over(od, request_id, reply);
  }
  if (0 == strcmp(path, "keyboard") && !keyboard_given) {
    keyboard_given = true;
    *out_client = keyboard_fd;
    *out_server = -1;
    return ERROR_SUCCESS;
  }
  if (0 == strcmp(path, "mouse") && !mouse_given) {
    mouse_given = true;
    *out_client = mouse_fd;
    *out_server = -1;
    return ERROR_SUCCESS;
  }
  return ERROR_NO_FILE;
}

static void seat_close(int connection) {
  if (connection != claim_conn) {
    return;
  }
  close(display_claim);
  display_claim = -1;
  claim_conn = -1;
  keyboard_given = false;
  mouse_given = false;
  LOG("wmx let go of the screen\n");
}

// Out of the mount table, so wmx inherits neither the screen nor the input
// devices except through its seat.
static bool take_mount(const char *path, int *out_od) {
  const char *remainder;
  if (-1 == mount_table_resolve(path, out_od, &remainder) ||
      '\0' != *remainder) {
    LOG("no \"%s\" in our mount table\n", path);
    return false;
  }
  mount_table_remove(path);
  return true;
}

static const struct fs_server_ops seat_ops = {
    .open = seat_open,
    .close = seat_close,
};

int main(int argc, char **argv) {
  (void)argc;
  (void)argv;

  LOG("started\n");

  if (!take_mount("/ipc/display", &display)) {
    return 1;
  }
  if (!take_mount("/ipc/keyboard", &keyboard_fd)) {
    return 1;
  }
  if (!take_mount("/ipc/mouse", &mouse_fd)) {
    return 1;
  }

  int seat_reader, seat_writer;
  if (-1 == channel(&seat_reader, &seat_writer)) {
    LOG("seat channel() failed: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  seat_conn = seat_reader;

  // Plain execv(), not execv_sandboxed(): wmx is the root of the whole GUI
  // tree and inherits the rest of our mount table.
  pid_t pid = fork();
  if (-1 == pid) {
    LOG("wmx fork() failed: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }

  if (0 == pid) {
    close(seat_reader);
    close(display);
    close(keyboard_fd);
    close(mouse_fd);
    mount_table_add("/graphics/self/", seat_writer);

    char *args[] = {"wmx", "--root", NULL};
    execv("/bin/wmx", args);
    LOG("execv(wmx) failed: %s (errno %d)\n", strerror(errno), errno);
    exit(1);
  }
  close(seat_writer);

  LOG("spawned wmx, pid=%d\n", pid);

  int channels[] = {seat_reader};
  fs_server_run(channels, 1, &seat_ops, NULL);
}
