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
// The ctl connection's read, waiting for a presented frame; NULL for none.
static struct fs_server_request *parked;

// Answers `r` with the `n` bytes at `data`, copied into r->buf when the
// client named a buffer of its own.
static bool answer(struct fs_server_request *r, const void *data, size_t n) {
  if (r->buf) {
    memcpy(r->buf, data, n);
  } else {
    r->buf = (void *)data;
  }
  r->length = n;
  return fs_server_complete(r, ERROR_SUCCESS);
}

static void answer_parked(void) {
  if (!parked) {
    return;
  }
  if (!event_pending) {
    return;
  }
  struct wm_event ev = {WM_EVENT_PRESENTED, event_seq, 0};
  answer(parked, &ev, sizeof(ev));
  parked = NULL;
  event_pending = false;
}

void gfx_screen_presented(u32 seq) {
  event_seq = seq;
  event_pending = true;
  answer_parked();
}

static err_t mint(struct fs_server_request *r, int *slot) {
  int reader, writer;
  TRY(sa_channel(&reader, &writer));
  *slot = reader;
  r->handoff = writer;
  r->server = reader;
  return ERROR_SUCCESS;
}

static err_t screen_open(struct fs_server_request *r) {
  if (r->connection == top_conn) {
    if (0 != strcmp(r->path, "claim")) {
      return ERROR_NO_FILE;
    }
    if (-1 != claim_conn) {
      return ERROR_FILE_ALREADY_EXISTS;
    }
    return mint(r, &claim_conn);
  }
  if (r->connection != claim_conn) {
    return ERROR_NO_FILE;
  }
  if (0 == strcmp(r->path, "frame")) {
    // The frame stays ours; the client gets a dup.
    return sa_dup(screen->frame_od, 0, &r->handoff);
  }
  if (0 == strcmp(r->path, "ctl")) {
    if (-1 != ctl_conn) {
      return ERROR_FILE_ALREADY_EXISTS;
    }
    return mint(r, &ctl_conn);
  }
  return ERROR_NO_FILE;
}

static err_t screen_read(struct fs_server_request *r) {
  if (r->connection == top_conn && screen->read) {
    // Answered during the call, so one buffer serves every such read.
    static u8 bytes[FS_DATA_MAX];
    if (!r->buf) {
      r->buf = bytes;
    }
    return screen->read(r->buf, r->count, r->offset, &r->length);
  }
  if (r->connection != ctl_conn) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (r->count < sizeof(struct wm_event)) {
    return ERROR_SUCCESS;
  }
  if (parked) {
    fs_server_complete(parked, ERROR_SUCCESS);
  }
  parked = r;
  answer_parked();
  return ERROR_COMPLETES_LATER;
}

static err_t screen_write(struct fs_server_request *r) {
  if (r->connection != ctl_conn) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (r->count < sizeof(struct wm_request)) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct wm_request req;
  memcpy(&req, r->buf, sizeof(req));
  r->length = r->count;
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
    if (req.a != screen->frame->width || req.b != screen->frame->height) {
      return ERROR_INVALID_ARGUMENT;
    }
    return ERROR_SUCCESS;
  default:
    return ERROR_SUCCESS;
  }
}

static void screen_close(int connection) {
  if (connection == ctl_conn) {
    if (parked) {
      fs_server_complete(parked, ERROR_IPC_CHANNEL_CLOSED);
      parked = NULL;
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
  fs_server_set_own_output(FS_OP_READ);
  fs_server_run(channels, 1, &screen_ops, poll);
}
