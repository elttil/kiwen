// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <string.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"
#include "gfx_screen.h"

static struct gfx_screen *screen;
static int top_conn = -1;
static int claim_conn = -1;
static int ctl_conn = -1;

static bool event_pending = false;
static u32 event_seq = 0;
static bool read_parked = false;
static u64 parked_request_id;
static int parked_reply;

static void answer_parked(void) {
  if (!read_parked || !event_pending) {
    return;
  }
  struct wm_event ev = {WM_EVENT_PRESENTED, event_seq, 0};
  fs_server_reply(parked_request_id, parked_reply, ERROR_SUCCESS, &ev,
                  sizeof(ev), -1);
  read_parked = false;
  event_pending = false;
}

void gfx_screen_presented(u32 seq) {
  event_seq = seq;
  event_pending = true;
  answer_parked();
}

static err_t mint(int *slot, int *out_client, int *out_server) {
  int reader, writer;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_channel(&reader, &writer))) {
    return e;
  }
  *slot = reader;
  *out_client = writer;
  *out_server = reader;
  return ERROR_SUCCESS;
}

static err_t screen_open(int connection, const char *path, int flags,
                         int *out_client, int *out_server, u64 request_id,
                         int reply) {
  (void)flags;
  (void)request_id;
  (void)reply;
  if (connection == top_conn) {
    if (0 != strcmp(path, "claim")) {
      return ERROR_NO_FILE;
    }
    if (-1 != claim_conn) {
      return ERROR_FILE_ALREADY_EXISTS;
    }
    return mint(&claim_conn, out_client, out_server);
  }
  if (connection != claim_conn) {
    return ERROR_NO_FILE;
  }
  if (0 == strcmp(path, "frame")) {
    *out_client = screen->frame_od;
    *out_server = -1;
    return ERROR_SUCCESS;
  }
  if (0 == strcmp(path, "ctl")) {
    if (-1 != ctl_conn) {
      return ERROR_FILE_ALREADY_EXISTS;
    }
    return mint(&ctl_conn, out_client, out_server);
  }
  return ERROR_NO_FILE;
}

static err_t screen_read(int connection, void *buf, size_t count, size_t offset,
                         size_t *out_len, u64 request_id, int reply) {
  if (connection == top_conn && screen->read) {
    return screen->read(buf, count, offset, out_len);
  }
  if (connection != ctl_conn) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (count < sizeof(struct wm_event)) {
    *out_len = 0;
    return ERROR_SUCCESS;
  }
  if (read_parked) {
    fs_server_reply(parked_request_id, parked_reply, ERROR_SUCCESS, NULL, 0,
                    -1);
  }
  read_parked = true;
  parked_request_id = request_id;
  parked_reply = reply;
  if (event_pending) {
    answer_parked();
  }
  return ERROR_READ_WOULD_BLOCK;
}

static err_t screen_write(int connection, const void *buf, size_t count,
                          size_t offset, size_t *out_len, u64 request_id,
                          int reply) {
  (void)offset;
  (void)request_id;
  (void)reply;
  if (connection != ctl_conn || count < sizeof(struct wm_request)) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct wm_request req;
  memcpy(&req, buf, sizeof(req));
  *out_len = count;
  switch (req.type) {
  case WM_REQ_PRESENT: {
    struct gfx_damage damage;
    memcpy(&damage, req.data, sizeof(damage));
    screen->present(screen->frame->front_index & 1, &damage, req.a);
    return ERROR_SUCCESS;
  }
  case WM_REQ_CURSOR: {
    if (screen->cursor) {
      struct gfx_cursor cursor;
      memcpy(&cursor, req.data, sizeof(cursor));
      screen->cursor((i32)req.a, (i32)req.b, &cursor);
    }
    return ERROR_SUCCESS;
  }
  case WM_REQ_RESIZE:
    return (req.a == screen->frame->width && req.b == screen->frame->height)
               ? ERROR_SUCCESS
               : ERROR_INVALID_ARGUMENT;
  default:
    return ERROR_SUCCESS;
  }
}

static void screen_close(int connection) {
  if (connection == ctl_conn) {
    if (read_parked) {
      fs_server_reply(parked_request_id, parked_reply, ERROR_IPC_CHANNEL_CLOSED,
                      NULL, 0, -1);
      read_parked = false;
    }
    event_pending = false;
    ctl_conn = -1;
  } else if (connection == claim_conn) {
    claim_conn = -1;
  }
}

static const struct fs_server_ops screen_ops = {
    .open = screen_open,
    .read = screen_read,
    .write = screen_write,
    .close = screen_close,
};

void gfx_screen_run(int serve_reader, struct gfx_screen *s,
                    void (*poll)(void)) {
  screen = s;
  top_conn = serve_reader;
  int channels[] = {serve_reader};
  fs_server_run(channels, 1, &screen_ops, poll);
}
