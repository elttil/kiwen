// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// TCP echo server on port 7000, multiplexing clients with raw kpoll().
// Each read and each accept is answered on its own one-shot reply od, so
// kpoll watches those, never the connection or listener fd.

#include <async_fs.h>
#include <errno.h>
#include <log.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <string.h>
#include <sys/kpoll.h>
#include <sys/netproto.h>
#include <sys/socket.h>
#include <unistd.h>

#define LOG(fmt, ...) logmsg("echoserver", fmt, ##__VA_ARGS__)

#define ECHO_PORT 7000
#define MAX_CLIENTS 16
#define CHUNK_MAX 1024

static int kpoll_od;
static int listener_fd;
static u64 accept_request_id;
static int accept_reply = -1;

struct client {
  bool in_use;
  int fd; // the accepted TCP connection

  bool read_pending;
  u64 pending_request_id;
  int pending_reply;
};
static struct client clients[MAX_CLIENTS];

static bool kpoll_add(int od, u32 flags) {
  err_t e;
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = od;
  ev.mod = KEVENT_ADD_OD;
  ev.flags = flags;
  if (ERROR_SUCCESS != (e = kpoll(kpoll_od, &ev, 1, NULL, 0))) {
    LOG("kpoll(ADD_OD, od=%d) failed: %s (%d)\n", od, error_name(e), e);
    return false;
  }
  return true;
}

static void kpoll_del(int od) {
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = od;
  ev.mod = KEVENT_DEL_OD;
  kpoll(kpoll_od, &ev, 1, NULL, 0);
}

static struct client *find_client_by_reply(int od) {
  for (int i = 0; i < MAX_CLIENTS; i++) {
    if (clients[i].in_use && clients[i].read_pending &&
        clients[i].pending_reply == od) {
      return &clients[i];
    }
  }
  return NULL;
}

static void close_client(struct client *c) {
  if (c->read_pending) {
    kpoll_del(c->pending_reply);
    c->read_pending = false;
  }
  LOG("client fd=%d disconnected\n", c->fd);
  close(c->fd);
  c->in_use = false;
}

static void arm_client_read(struct client *c) {
  u64 request_id;
  if (-1 == read_async(c->fd, CHUNK_MAX, &request_id)) {
    close_client(c);
    return;
  }
  int reply = async_fs_pending_od(request_id);
  if (-1 == reply) {
    close_client(c);
    return;
  }
  c->read_pending = true;
  c->pending_request_id = request_id;
  c->pending_reply = reply;
  kpoll_add(reply, KEVENT_CAN_READ);
}

static void on_client_readable(struct client *c) {
  kpoll_del(c->pending_reply);
  c->read_pending = false;

  static u8 buf[CHUNK_MAX];
  ssize_t n = pread_result(c->pending_request_id, buf, sizeof(buf));
  if (n <= 0) {
    close_client(c);
    return;
  }

  write(c->fd, buf, (size_t)n);

  arm_client_read(c); // keep reading from this client
}

static bool arm_accept(void) {
  err_t e;
  struct net_ctl ctl = {.op = NET_CTL_ACCEPT};
  if (ERROR_SUCCESS != (e = fs_control_async(listener_fd, &ctl, sizeof(ctl),
                                             &accept_request_id))) {
    LOG("accept failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  accept_reply = async_fs_pending_od(accept_request_id);
  if (!kpoll_add(accept_reply, KEVENT_CAN_READ)) {
    async_fs_cancel(accept_request_id);
    accept_reply = -1;
    return false;
  }
  return true;
}

static void accept_new_connection(void) {
  kpoll_del(accept_reply);
  accept_reply = -1;

  struct net_addr peer;
  size_t peer_len = 0;
  int fd = -1;
  err_t status =
      fs_control_result(accept_request_id, &peer, sizeof(peer), &peer_len, &fd);
  bool keep = ERROR_SUCCESS == status || ERROR_CONNECTION_ABORTED == status ||
              ERROR_CONNECTION_RESET == status;
  if (ERROR_SUCCESS != status) {
    LOG("accept failed: %s (%d)\n", error_name(status), status);
  }
  if (keep && !arm_accept()) {
    keep = false;
  }
  if (!keep) {
    LOG("no longer accepting\n");
  }
  if (-1 == fd) {
    return;
  }

  int slot = -1;
  for (int i = 0; i < MAX_CLIENTS; i++) {
    if (!clients[i].in_use) {
      slot = i;
      break;
    }
  }
  if (-1 == slot) {
    LOG("too many clients - dropping new connection\n");
    close(fd);
    return;
  }

  memset(&clients[slot], 0, sizeof(clients[slot]));
  clients[slot].in_use = true;
  clients[slot].fd = fd;
  LOG("client fd=%d connected\n", fd);
  arm_client_read(&clients[slot]);
}

int main(int argc, char **argv) {
  (void)argc;
  (void)argv;

  listener_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (-1 == listener_fd) {
    LOG("socket() failed: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  struct sockaddr_in addr = {.sin_family = AF_INET,
                             .sin_port = htons(ECHO_PORT),
                             .sin_addr.s_addr = htonl(INADDR_ANY)};
  if (-1 == bind(listener_fd, (struct sockaddr *)&addr, sizeof(addr))) {
    LOG("bind(port %d) failed: %s (errno %d)\n", ECHO_PORT, strerror(errno),
        errno);
    return 1;
  }
  if (-1 == listen(listener_fd, SOMAXCONN)) {
    LOG("listen() failed: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  LOG("listening on port %d\n", ECHO_PORT);

  err_t e;
  int created;
  if (ERROR_SUCCESS != (e = sa_kpoll_create(&created))) {
    LOG("sa_kpoll_create failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  kpoll_od = (int)created;
  if (!arm_accept()) {
    return 1;
  }

  for (;;) {
    struct kevent events[MAX_CLIENTS + 1];
    memset(events, 0, sizeof(events));
    size_t nevents = 0;
    kpoll(kpoll_od, events, MAX_CLIENTS + 1, &nevents, -1);

    for (size_t i = 0; i < nevents; i++) {
      int od = events[i].od;
      if (od == accept_reply) {
        accept_new_connection();
        continue;
      }
      struct client *c = find_client_by_reply(od);
      if (c) {
        on_client_readable(c);
      }
    }
  }

}
