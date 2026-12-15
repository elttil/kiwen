// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fsproto.h>
#include <sys/kpoll.h>
#include <sys/uptime.h>
#include <unistd.h>

// How long poll(..., 0) waits for servers to answer an unparked query.
#define POLL_QUERY_TIMEOUT_MS 1000

enum {
  WAIT_NONE,
  // `reply` carries the server's answer to FS_OP_POLL.
  WAIT_REPLY,
  // Not a connection: kpoll watches the od itself.
  WAIT_OD,
  // The connection's queue was full; the request goes out once it has room.
  WAIT_SEND,
};

struct slot {
  int wait;
  int reply;
};

struct poll_state {
  struct pollfd *fds;
  struct slot *slots;
  int kpoll_od;
  bool park;
  int ready;
  int unanswered;
  // A signal handler ran mid-wait: poll() fails with EINTR.
  bool interrupted;
};

static struct fs_request g_req;
static struct fs_reply g_reply;

static u32 fs_interest(short events) {
  u32 fs = 0;
  if (events & (POLLIN | POLLRDNORM)) {
    fs |= FS_POLL_IN;
  }
  if (events & (POLLOUT | POLLWRNORM)) {
    fs |= FS_POLL_OUT;
  }
  return fs;
}

static short poll_revents(u32 fs, short events) {
  short revents = 0;
  if (fs & FS_POLL_IN) {
    revents |= events & (POLLIN | POLLRDNORM);
  }
  if (fs & FS_POLL_OUT) {
    revents |= events & (POLLOUT | POLLWRNORM);
  }
  if (fs & FS_POLL_HUP) {
    revents |= POLLHUP;
  }
  if (fs & FS_POLL_ERR) {
    revents |= POLLERR;
  }
  return revents;
}

static void set_revents(struct poll_state *st, size_t i, short revents) {
  if (0 == st->fds[i].revents && 0 != revents) {
    st->ready++;
  }
  st->fds[i].revents |= revents;
}

static u8 od_flags(short events) {
  u8 flags = 0;
  if (events & (POLLIN | POLLRDNORM)) {
    flags |= KEVENT_CAN_READ;
  }
  if (events & (POLLOUT | POLLWRNORM)) {
    flags |= KEVENT_CAN_WRITE;
  }
  return flags;
}

static void watch(struct poll_state *st, size_t i, int od, u8 flags, u8 mod) {
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = od;
  ev.mod = mod;
  ev.flags = flags;
  ev.identifier = i;
  if (ERROR_SUCCESS != kpoll(st->kpoll_od, &ev, 1, NULL, 0) &&
      KEVENT_DEL_OD != mod) {
    set_revents(st, i,
                KEVENT_KERNEL_RETURN_INVALID_OD == ev.mod ? POLLNVAL : POLLERR);
  }
}

// Sends the FS_OP_POLL, or decides what else fds[i] is.
static void start(struct poll_state *st, size_t i) {
  struct pollfd *p = &st->fds[i];
  struct slot *s = &st->slots[i];
  s->wait = WAIT_NONE;
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_POLL;
  g_req.arg = fs_interest(p->events) | (st->park ? FS_POLL_WAIT : 0);
  int reader;
  err_t e =
      sa_ipc_call(p->fd, &g_req, FS_REQUEST_HEADER_SIZE, NULL, 0, &reader, 0);
  if (ERROR_SUCCESS == e) {
    s->wait = WAIT_REPLY;
    s->reply = reader;
    st->unanswered++;
    watch(st, i, reader, KEVENT_CAN_READ, KEVENT_ADD_OD);
    return;
  }
  switch (e) {
  case ERROR_OD_HAS_NO_IPC_SEND:
    s->wait = WAIT_OD;
    watch(st, i, p->fd, od_flags(p->events), KEVENT_ADD_OD);
    break;
  case ERROR_WRITE_WOULD_BLOCK:
    if (st->park) {
      s->wait = WAIT_SEND;
      watch(st, i, p->fd, KEVENT_CAN_WRITE, KEVENT_ADD_OD);
    }
    break;
  case ERROR_IPC_CHANNEL_CLOSED:
    set_revents(st, i, POLLHUP);
    break;
  case ERROR_INVALID_OD:
    set_revents(st, i, POLLNVAL);
    break;
  default:
    set_revents(st, i, POLLERR);
    break;
  }
}

static void answered(struct poll_state *st, size_t i) {
  struct slot *s = &st->slots[i];
  u64 length;
  err_t e = sa_ipc_recv(s->reply, &g_reply, sizeof(g_reply), &length, NULL, 0,
                        NULL, 0);
  if (ERROR_READ_WOULD_BLOCK == e) {
    return;
  }
  close(s->reply);
  s->reply = -1;
  s->wait = WAIT_NONE;
  st->unanswered--;
  short events = st->fds[i].events;
  if (ERROR_IPC_CHANNEL_CLOSED == e) {
    set_revents(st, i, POLLHUP);
  } else if (ERROR_SUCCESS != e || length < FS_REPLY_HEADER_SIZE) {
    set_revents(st, i, POLLERR);
  } else if (ERROR_OPERATION_NOT_SUPPORTED == g_reply.status) {
    set_revents(st, i, POLLNVAL);
  } else if (ERROR_SUCCESS != g_reply.status) {
    set_revents(st, i, POLLERR);
  } else {
    set_revents(st, i, poll_revents((u32)g_reply.length, events));
  }
}

static void harvest(struct poll_state *st, struct kevent *events, size_t cap,
                    i32 wait_ms) {
  size_t n = 0;
  err_t e = kpoll_once(st->kpoll_od, events, cap, &n, wait_ms);
  if (ERROR_RESTART == e) {
    st->interrupted = true;
    return;
  }
  if (ERROR_SUCCESS != e && ERROR_KPOLL_PARTIAL_FAILURE != e) {
    return;
  }
  for (size_t k = 0; k < n; k++) {
    size_t i = (size_t)events[k].identifier;
    struct slot *s = &st->slots[i];
    switch (s->wait) {
    case WAIT_REPLY:
      answered(st, i);
      break;
    case WAIT_OD: {
      short revents = 0;
      if (events[k].flags & KEVENT_CAN_READ) {
        revents |= st->fds[i].events & (POLLIN | POLLRDNORM);
      }
      if (events[k].flags & KEVENT_CAN_WRITE) {
        revents |= st->fds[i].events & (POLLOUT | POLLWRNORM);
      }
      set_revents(st, i, revents ? revents : POLLHUP);
      break;
    }
    case WAIT_SEND:
      watch(st, i, st->fds[i].fd, 0, KEVENT_DEL_OD);
      start(st, i);
      break;
    default:
      break;
    }
  }
}

int poll(struct pollfd *fds, nfds_t nfds, int timeout) {
  struct poll_state st = {.fds = fds, .park = 0 != timeout};
  size_t cap = nfds < KPOLL_MAX_EVENTS ? nfds : KPOLL_MAX_EVENTS;
  if (0 == cap) {
    cap = 1;
  }
  st.slots = calloc(nfds ? nfds : 1, sizeof(*st.slots));
  struct kevent *events = calloc(cap, sizeof(*events));
  err_t e;
  if (!st.slots || !events) {
    free(st.slots);
    free(events);
    errno = ENOMEM;
    return -1;
  }
  if (ERROR_SUCCESS != (e = sa_kpoll_create(&st.kpoll_od))) {
    free(st.slots);
    free(events);
    errno = error_to_errno(e);
    return -1;
  }

  for (size_t i = 0; i < nfds; i++) {
    fds[i].revents = 0;
    st.slots[i].reply = -1;
    if (0 <= fds[i].fd) {
      start(&st, i);
    }
  }

  if (0 == timeout) {
    // kpoll() only reports events when it may wait.
    u64 limit = uptime_ms() + POLL_QUERY_TIMEOUT_MS;
    harvest(&st, events, cap, 1);
    while (0 < st.unanswered && uptime_ms() < limit) {
      harvest(&st, events, cap, 1);
    }
  } else {
    u64 deadline = (0 > timeout) ? (u64)-1 : uptime_ms() + (u64)timeout;
    while (0 == st.ready) {
      if (st.interrupted) {
        break;
      }
      i32 wait_ms = -1;
      if ((u64)-1 != deadline) {
        u64 now = uptime_ms();
        if (now >= deadline) {
          break;
        }
        wait_ms = (i32)(deadline - now);
      }
      harvest(&st, events, cap, wait_ms);
    }
  }

  for (size_t i = 0; i < nfds; i++) {
    sa_close(st.slots[i].reply);
  }
  close(st.kpoll_od);
  free(st.slots);
  free(events);
  // POSIX: a handler that ran ends the wait, never restarted.
  if (0 == st.ready) {
    if (st.interrupted) {
      errno = EINTR;
      return -1;
    }
  }
  return st.ready;
}
