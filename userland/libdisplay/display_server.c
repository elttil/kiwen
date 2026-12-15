// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <log.h>
#include <stdlib.h>
#include <string.h>
#include <syscalls.h>
#include <unistd.h>

#include "display_server.h"

#define LOG(fmt, ...) logmsg("display_server", fmt, ##__VA_ARGS__)

static struct display_server *screen;
// Indexed by display_reply.buffer.index.
struct slot {
  bool used;
  struct display_server_buffer buffer;
};
static struct slot *slots;
static u32 n_slots = 0;
// The index of the buffer the last present showed, -1 before the first.
static i64 shown = -1;
// While a present is unanswered, the buffer shown before it, which the
// device may still read; -1 otherwise.
static i64 shown_before = -1;
// The reply channel of the present not answered yet, -1 for none.
static int present_reply = -1;
// The reply channel of the last DISPLAY_REQ_LISTEN, -1 for none. No driver
// changes mode yet, so nothing is sent on it.
static int listener = -1;

// Sends `r` on `reply_od` and closes it. A compositor that stopped waiting
// is no concern of the driver's.
static void answer(int reply_od, const struct display_reply *r, const int *ods,
                   u64 od_count) {
  UNUSED(sa_ipc_send(reply_od, r, sizeof(*r), ods, od_count, NULL, 0));
  sa_close(reply_od);
}

static void answer_status(int reply_od, err_t status) {
  struct display_reply r;
  memset(&r, 0, sizeof(r));
  r.status = status;
  answer(reply_od, &r, NULL, 0);
}

void display_server_presented(void) {
  sa_assert_check(-1 != present_reply);
  answer_status(present_reply, ERROR_SUCCESS);
  present_reply = -1;
  shown_before = -1;
}

static bool buffer_exists(u32 index) {
  if (index >= n_slots) {
    return false;
  }
  return slots[index].used;
}

static bool damage_valid(struct display_damage d) {
  if (d.x0 >= d.x1) {
    return true;
  }
  if (d.y0 >= d.y1) {
    return true;
  }
  if (d.x0 < 0) {
    return false;
  }
  if (d.y0 < 0) {
    return false;
  }
  if (d.x1 > (i32)screen->info.width) {
    return false;
  }
  return d.y1 <= (i32)screen->info.height;
}

static void request_info(int reply_od) {
  struct display_reply r;
  memset(&r, 0, sizeof(r));
  r.status = ERROR_SUCCESS;
  r.info = screen->info;
  answer(reply_od, &r, NULL, 0);
}

static void request_listen(int reply_od) {
  sa_close(listener);
  listener = reply_od;
}

static void request_get_buffer(int reply_od) {
  u32 index = 0;
  for (; index < n_slots; index++) {
    if (!slots[index].used) {
      break;
    }
  }
  if (n_slots == index) {
    struct slot *grown = realloc(slots, (n_slots + 1) * sizeof(*slots));
    if (!grown) {
      answer_status(reply_od, ERROR_NO_MEMORY);
      return;
    }
    slots = grown;
    slots[n_slots].used = false;
    n_slots++;
  }
  struct display_server_buffer *b = &slots[index].buffer;
  if (!screen->create(index, b)) {
    answer_status(reply_od, ERROR_NO_MEMORY);
    return;
  }
  slots[index].used = true;
  struct display_reply r;
  memset(&r, 0, sizeof(r));
  r.status = ERROR_SUCCESS;
  r.buffer.index = index;
  r.buffer.pitch = b->pitch;
  r.buffer.size = b->size;
  answer(reply_od, &r, &b->od, 1);
}

static void request_destroy_buffer(const struct display_destroy *d,
                                   int reply_od) {
  if (!buffer_exists(d->index)) {
    answer_status(reply_od, ERROR_INVALID_ARGUMENT);
    return;
  }
  if (shown == d->index) {
    answer_status(reply_od, ERROR_INVALID_ARGUMENT);
    return;
  }
  if (shown_before == d->index) {
    answer_status(reply_od, ERROR_ALREADY_IN_PROGRESS);
    return;
  }
  screen->destroy(d->index);
  sa_close(slots[d->index].buffer.od);
  slots[d->index].used = false;
  answer_status(reply_od, ERROR_SUCCESS);
}

static void request_present(const struct display_present *p, int reply_od) {
  if (-1 != present_reply) {
    answer_status(reply_od, ERROR_ALREADY_IN_PROGRESS);
    return;
  }
  if (!buffer_exists(p->index)) {
    answer_status(reply_od, ERROR_INVALID_ARGUMENT);
    return;
  }
  if (!damage_valid(p->damage)) {
    answer_status(reply_od, ERROR_INVALID_ARGUMENT);
    return;
  }
  struct display_damage damage = p->damage;
  if (-1 == shown) {
    damage.x0 = 0;
    damage.y0 = 0;
    damage.x1 = (i32)screen->info.width;
    damage.y1 = (i32)screen->info.height;
  }
  shown_before = shown;
  shown = p->index;
  present_reply = reply_od;
  screen->present(p->index, damage);
}

static void request_cursor(const struct display_cursor *c, int reply_od) {
  if (!(screen->info.flags & DISPLAY_INFO_CURSOR)) {
    answer_status(reply_od, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  screen->cursor(c);
  answer_status(reply_od, ERROR_SUCCESS);
}

static void handle(const struct display_request *req, int reply_od) {
  switch (req->type) {
  case DISPLAY_REQ_INFO:
    request_info(reply_od);
    return;
  case DISPLAY_REQ_LISTEN:
    request_listen(reply_od);
    return;
  case DISPLAY_REQ_GET_BUFFER:
    request_get_buffer(reply_od);
    return;
  case DISPLAY_REQ_PRESENT:
    request_present(&req->present, reply_od);
    return;
  case DISPLAY_REQ_CURSOR:
    request_cursor(&req->cursor, reply_od);
    return;
  case DISPLAY_REQ_DESTROY_BUFFER:
    request_destroy_buffer(&req->destroy, reply_od);
    return;
  default:
    answer_status(reply_od, ERROR_INVALID_ARGUMENT);
    return;
  }
}

void display_server_run(int serve_reader, struct display_server *s,
                        void (*poll)(void)) {
  screen = s;
  u64 timeout = TIMEOUT_IPC_FOREVER;
  if (poll) {
    timeout = 10;
  }
  // Any message fits, so one that is not a request is read and refused
  // rather than left at the head of the queue.
  static u8 message[IPC_MAX_MSG_SIZE];
  for (;;) {
    int reply_od;
    u64 length = 0;
    u64 od_count = 0;
    err_t e = sa_ipc_recv(serve_reader, message, sizeof(message), &length,
                          &reply_od, 1, &od_count, timeout);
    if (ERROR_SUCCESS == e) {
      if (od_count > 0) {
        if (1 != od_count) {
          answer_status(reply_od, ERROR_INVALID_ARGUMENT);
        } else if (sizeof(struct display_request) != length) {
          answer_status(reply_od, ERROR_INVALID_ARGUMENT);
        } else {
          struct display_request req;
          memcpy(&req, message, sizeof(req));
          handle(&req, reply_od);
        }
      }
    } else if (ERROR_TIMEOUT != e) {
      LOG("receiving a request failed: %s (%d)\n", error_name(e), e);
      exit(1);
    }
    if (poll) {
      poll();
    }
  }
}
