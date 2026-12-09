// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#include <assert.h>
#include <async_fs.h>
#include <dirent.h>
#include <errno.h>
#include <error.h>
#include <fcntl.h>
#include <log.h>
#include <netinet/in.h>
#include <sandbox.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc_control.h>
#include <sys/kpoll.h>
#include <sys/netproto.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uptime.h>
#include <tb/sb.h>
#include <tb/sv.h>
#include <unistd.h>

// Temporary diagnostic
#define HTTPD_DIAG_LOGGING 0
#define DIAG_LOG(fmt, ...)                                                     \
  do {                                                                         \
    if (HTTPD_DIAG_LOGGING) {                                                  \
      logmsg("httpd", fmt, ##__VA_ARGS__);                                     \
    }                                                                          \
  } while (0)

#define TYPE_LISTEN_SOCKET 1
#define TYPE_LISTEN_CLIENT 2

#define REQUEST_GET_DATA 0
#define REQUEST_SEND_HEADER 1
#define REQUEST_SEND_DATA 2

// 128 (~33KB of struct dirent) does not fit this process's stack.
#define HTTPD_DIRENT_BATCH 16

struct sb response;

struct http_request {
  int socket;
  char buffer[8192];
  struct sb client_buffer;
  struct sv path;
  int state;

  int file_fd;
  int is_directory;
  int status_code;
  int header_sent;

  // Each read is answered on its own one-shot reply od, so kpoll watches
  // pending_reply, never `socket`.
  bool read_pending;
  u64 pending_request_id;
  int pending_reply;

  // Temporary diagnostic
  u64 diag_read_armed_at_ms;
};

bool set_fd_nonblocking(int fd) {
  int flags = ipc_control(fd, IPC_CONTROL_GETFL, 0);
  if (-1 == flags) {
    printf("ipc_control(%d, GETFL) failed\n", fd);
    return false;
  }
  flags |= O_NONBLOCK;
  if (0 != ipc_control(fd, IPC_CONTROL_SETFL, flags)) {
    printf("ipc_control(%d, SETFL) failed: %s (errno %d)\n", fd,
           strerror(errno), errno);
    return false;
  }
  return true;
}

int readdir_multi(DIR *dir, struct dirent *entries, int max) {
  int n = 0;
  while (n < max) {
    struct dirent *d = readdir(dir);
    if (!d) {
      break;
    }
    entries[n] = *d;
    n++;
  }
  return n;
}

static bool send_file_chunk(int out_fd, int in_fd, size_t count,
                            int *out_sent) {
  char buf[8192];
  if (count > sizeof(buf)) {
    count = sizeof(buf);
  }

  u64 diag_rt0 = uptime_ms();
  int n = read(in_fd, buf, count);
  u64 diag_rt1 = uptime_ms();
  if (diag_rt1 - diag_rt0 > 3) {
    DIAG_LOG("TIMING sendfile read(in_fd=%d, count=%lu) took %lums -> n=%d\n",
             in_fd, (unsigned long)count,
             (unsigned long)(diag_rt1 - diag_rt0), n);
  }
  if (-1 == n) {
    printf("read(%d) failed: %s (errno %d)\n", in_fd, strerror(errno), errno);
    return false;
  }
  if (0 == n) {
    *out_sent = 0;
    return true; // EOF
  }

  u64 diag_wt0 = uptime_ms();
  int w = write(out_fd, buf, n);
  u64 diag_wt1 = uptime_ms();
  if (diag_wt1 - diag_wt0 > 3) {
    DIAG_LOG("TIMING sendfile write(out_fd=%d, n=%d) took %lums -> w=%d\n",
             out_fd, n, (unsigned long)(diag_wt1 - diag_wt0), w);
  }
  if (-1 == w) {
    printf("write(%d) failed: %s (errno %d)\n", out_fd, strerror(errno), errno);
    return false;
  }
  if (w < n) {
    lseek(in_fd, -(n - w), SEEK_CUR);
  }

  *out_sent = w;
  return true;
}

// False: treat the connection as closed.
bool request_arm_read(struct http_request *request, int kpoll_od) {
  u64 diag_t0 = uptime_ms();
  u64 request_id;
  int rc = read_async(request->socket, 4096, &request_id);
  u64 diag_t1 = uptime_ms();
  if (diag_t1 - diag_t0 > 3) {
    DIAG_LOG("TIMING read_async(socket=%d) submit took %lums -> rc=%d\n",
             request->socket, (unsigned long)(diag_t1 - diag_t0), rc);
  }
  if (-1 == rc) {
    request->read_pending = false;
    return false;
  }
  int reply = async_fs_pending_od(request_id);
  if (-1 == reply) {
    request->read_pending = false;
    return false;
  }
  request->read_pending = true;
  request->pending_request_id = request_id;
  request->pending_reply = reply;
  request->diag_read_armed_at_ms = diag_t1;

  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = reply;
  ev.object_type = TYPE_LISTEN_CLIENT;
  ev.object = request;
  ev.mod = KEVENT_ADD_OD;
  ev.flags = KEVENT_CAN_READ;
  u64 diag_kt0 = uptime_ms();
  err_t e;
  if (ERROR_SUCCESS != (e = kpoll(kpoll_od, &ev, 1, NULL, 0))) {
    printf("kpoll(ADD_OD, reply=%d) failed: %s (%d)\n", reply, error_name(e),
           e);
  }
  u64 diag_kt1 = uptime_ms();
  if (diag_kt1 - diag_kt0 > 3) {
    DIAG_LOG("TIMING kpoll(ADD_OD, reply=%d) took %lums\n", reply,
             (unsigned long)(diag_kt1 - diag_kt0));
  }
  return true;
}

bool request_reinit(struct http_request *request, int kpoll_od) {
  request->state = REQUEST_GET_DATA;

  sb_reset(&request->client_buffer);

  return request_arm_read(request, kpoll_od);
}

// False: accepting has stopped.
static bool listener_arm_accept(int listener, int kpoll_od,
                                u64 *out_request_id) {
  err_t e;
  struct net_ctl ctl = {.op = NET_CTL_ACCEPT};
  u64 request_id;
  if (ERROR_SUCCESS !=
      (e = fs_control_async(listener, &ctl, sizeof(ctl), &request_id))) {
    printf("accept on od %d failed: %s (%d)\n", listener, error_name(e), e);
    return false;
  }

  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = async_fs_pending_od(request_id);
  ev.object_type = TYPE_LISTEN_SOCKET;
  ev.mod = KEVENT_ADD_ONESHOT_OD;
  ev.flags = KEVENT_CAN_READ;
  if (ERROR_SUCCESS != (e = kpoll(kpoll_od, &ev, 1, NULL, 0))) {
    printf("kpoll(ADD_ONESHOT_OD, accept reply=%d) failed: %s (%d)\n", ev.od,
           error_name(e), e);
    async_fs_cancel(request_id);
    return false;
  }
  *out_request_id = request_id;
  return true;
}

void httpd_handle_incoming(int listener, int kpoll_od, u64 *accept_request_id) {
  struct net_addr peer;
  size_t peer_len = 0;
  int connfd = -1;
  err_t status = fs_control_result(*accept_request_id, &peer, sizeof(peer),
                                   &peer_len, &connfd);
  bool keep = ERROR_SUCCESS == status || ERROR_CONNECTION_ABORTED == status ||
              ERROR_CONNECTION_RESET == status;
  if (ERROR_SUCCESS != status) {
    printf("accept on od %d failed: %s (%d)\n", listener, error_name(status),
           status);
  }
  if (keep && !listener_arm_accept(listener, kpoll_od, accept_request_id)) {
    keep = false;
  }
  if (!keep) {
    printf("no longer accepting on od %d\n", listener);
  }
  if (-1 == connfd) {
    return;
  }

  struct http_request *request = malloc(sizeof(struct http_request));
  if (!request) {
    printf("dropping od %d: %s (errno %d)\n", connfd, strerror(errno), errno);
    close(connfd);
    return;
  }
  memset(request, 0, sizeof(*request));
  request->state = REQUEST_GET_DATA;

  set_fd_nonblocking(connfd);
  request->socket = connfd;

  sb_init_buffer(&request->client_buffer, request->buffer,
                 sizeof(request->buffer));

  if (!request_arm_read(request, kpoll_od)) {
    free(request);
    close(connfd);
  }
}

void request_try_file(struct http_request *request, const char *path) {
  u64 diag_t0 = uptime_ms();
  int fd = open(path, O_RDONLY);
  u64 diag_t1 = uptime_ms();
  if (diag_t1 - diag_t0 > 3) {
    DIAG_LOG("TIMING open('%s') took %lums -> fd=%d\n", path,
             (unsigned long)(diag_t1 - diag_t0), fd);
  }
  if (-1 == fd) {
    request->status_code = 404;
    return;
  }
  if (-1 != request->file_fd) {
    close(request->file_fd);
  }
  request->file_fd = fd;
  struct stat statbuf;
  u64 diag_t2 = uptime_ms();
  int fstat_rc = fstat(request->file_fd, &statbuf);
  u64 diag_t3 = uptime_ms();
  if (diag_t3 - diag_t2 > 3) {
    DIAG_LOG("TIMING fstat(fd=%d) took %lums -> rc=%d\n", request->file_fd,
             (unsigned long)(diag_t3 - diag_t2), fstat_rc);
  }
  if (-1 == fstat_rc) {
    // Any fs server error can land here under load: a 500, never an assert.
    printf("fstat('%s') failed: %s (errno %d)\n", path, strerror(errno), errno);
    close(request->file_fd);
    request->file_fd = -1;
    request->status_code = 500;
    return;
  }
  request->is_directory = S_ISDIR(statbuf.st_mode);
  request->status_code = 200;
}

void parse_incoming_request(struct http_request *request) {
  struct sv l = SB_TO_SV(request->client_buffer);
  struct sv method = sv_split_delim(l, &l, ' ');
  struct sv path = sv_split_space(l, &l);
  request->path = path;

  request->file_fd = -1;
  request->is_directory = 0;

  char path_buffer[256 + 11];
  if (sv_eq(method, C_TO_SV("GET"))) {
    // The difference in buffer size is intentional to be able to append
    // '/index.html' later
    sv_to_cstring_buffer(path, path_buffer, 256);
    request_try_file(request, path_buffer);

    if (request->is_directory) {
      strcat(path_buffer, "/index.html");
      request_try_file(request, path_buffer);
      request->status_code = 200;
      return;
    }
  } else {
    request->status_code = 400;
  }

  if (200 != request->status_code) {
    const int tmp = request->status_code;
    sprintf(path_buffer, "/%3d.html", request->status_code);
    request_try_file(request, path_buffer);
    request->status_code = tmp;
  }
  return;
}

void httpd_handle_client(int kpoll_od, int od, void *data,
                         struct kevent *remaining_events,
                         size_t num_remaining_events) {
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));

  struct http_request *request = data;

  if (REQUEST_GET_DATA == request->state) {
    if (!request->read_pending) {
      if (!request_arm_read(request, kpoll_od)) {
        goto end_connection;
      }
      return;
    }

    // Must precede pread_result(): it closes the reply od, freeing its number.
    ev.od = request->pending_reply;
    ev.mod = KEVENT_DEL_OD;
    {
      u64 diag_kt0 = uptime_ms();
      kpoll(kpoll_od, &ev, 1, NULL, 0);
      u64 diag_kt1 = uptime_ms();
      if (diag_kt1 - diag_kt0 > 3) {
        DIAG_LOG("TIMING kpoll(DEL_OD, reply=%d) took %lums\n",
                 request->pending_reply, (unsigned long)(diag_kt1 - diag_kt0));
      }
    }
    request->read_pending = false;

    char buffer[4096];
    u64 diag_t0 = uptime_ms();
    ssize_t rc = pread_result(request->pending_request_id, buffer,
                             sizeof(buffer));
    u64 diag_t1 = uptime_ms();
    if (diag_t1 - diag_t0 > 3 ||
        diag_t1 - request->diag_read_armed_at_ms > 10) {
      DIAG_LOG("TIMING pread_result(socket=%d) call took %lums, full "
               "round-trip since arm %lums -> rc=%ld\n",
               request->socket, (unsigned long)(diag_t1 - diag_t0),
               (unsigned long)(diag_t1 - request->diag_read_armed_at_ms),
               (long)rc);
    }
    if (rc <= 0) {
      goto end_connection;
    }
    sb_append_buffer(&request->client_buffer, buffer, (size_t)rc);
    struct sv string_view = SB_TO_SV(request->client_buffer);
    if (!sv_eq(C_TO_SV("\r\n\r\n"), sv_take_end(string_view, NULL, 4))) {
      // Headers not complete yet - go around again.
      if (!request_arm_read(request, kpoll_od)) {
        goto end_connection;
      }
      return;
    }

    parse_incoming_request(request);

    request->header_sent = 0;
    request->state = REQUEST_SEND_HEADER;
  }
  if (REQUEST_SEND_HEADER == request->state) {
    char buffer[4096];
    if (request->is_directory) {
      sprintf(buffer, "HTTP/1.1 %d\r\nKeep-Alive: timeout=5, max=1000\r\n",
              request->status_code);
    } else if (-1 == request->file_fd) {
      // This sends more than the header...
      char error_message[4096];
      int rc = sprintf(error_message, "<!DOCTYPE html><html>Error %3d<br>\
The server administrator was too lazy to create a custom error page for this.</html>",
                       request->status_code);
      sprintf(buffer,
              "HTTP/1.1 %d\r\nKeep-Alive: timeout=5, "
              "max=1000\r\nContent-Length: %d\r\n\r\n%s",
              request->status_code, rc, error_message);
      if (!request_reinit(request, kpoll_od)) {
        goto end_connection;
      }
    } else {
      struct stat statbuf;
      u64 diag_fstat_t0 = uptime_ms();
      int diag_fstat_rc = fstat(request->file_fd, &statbuf);
      u64 diag_fstat_t1 = uptime_ms();
      if (diag_fstat_t1 - diag_fstat_t0 > 3) {
        DIAG_LOG("TIMING fstat#2(fd=%d) took %lums -> rc=%d\n",
                 request->file_fd,
                 (unsigned long)(diag_fstat_t1 - diag_fstat_t0),
                 diag_fstat_rc);
      }
      if (-1 == diag_fstat_rc) { // TODO: Use the old fstat call
        printf("fstat(%d) failed: %s (errno %d)\n", request->file_fd,
               strerror(errno), errno);
        sa_assert_todo(0);
      }
      sprintf(buffer,
              "HTTP/1.1 %d\r\nKeep-Alive: timeout=5, "
              "max=1000\r\nContent-Length: %ld\r\n\r\n",
              request->status_code, (long)statbuf.st_size);
    }
    size_t left = strlen(buffer) - request->header_sent;
    if (left > 0) {
      int rc;
      u64 diag_t0 = uptime_ms();
      rc = write(request->socket, buffer + request->header_sent, left);
      u64 diag_t1 = uptime_ms();
      if (diag_t1 - diag_t0 > 3) {
        DIAG_LOG("TIMING write(socket=%d, header, len=%lu) took %lums -> "
                 "rc=%d\n",
                 request->socket, (unsigned long)left,
                 (unsigned long)(diag_t1 - diag_t0), rc);
      }
      if (-1 == rc) {
        if (EWOULDBLOCK != errno) {
          goto end_connection;
        }
        return;
      }
      request->header_sent += rc;
    }
    request->state = REQUEST_SEND_DATA;
  }
  if (REQUEST_SEND_DATA == request->state) {
    if (request->is_directory) {
      // No attempt at buffering directory listing
      // since that is annoying and not as if a
      // directory listing is super big or
      // important.
      // TODO: Do this when I am less lazy
      DIR *directory = fdopendir(request->file_fd);

      sb_reset(&response);
      sb_append_sv(&response, C_TO_SV("<!DOCTYPE html><html>List of "));
      sb_append_sv(&response, request->path);

      for (;;) {
        struct dirent entries[HTTPD_DIRENT_BATCH];
        int n = readdir_multi(directory, entries, HTTPD_DIRENT_BATCH);
        if (-1 == n) {
          goto end_connection;
        }
        if (0 == n) {
          break;
        }
        for (int i = 0; i < n; i++) {
          sb_append_sv(&response, C_TO_SV("<br><a href=\""));
          sb_append_sv(&response, request->path);
          sb_append(&response, entries[i].d_name);
          sb_append_sv(&response, C_TO_SV("\">"));
          sb_append(&response, entries[i].d_name);

          sb_append_sv(&response, C_TO_SV("</a>"));
        }
      }
      closedir(directory);
      request->file_fd = -1; // The fd gets closed by the closedir call.
      sb_append_sv(&response, C_TO_SV("</html>"));

      struct sv s = SB_TO_SV(response);
      char buffer[4096];
      int rc = sprintf(buffer, "Content-Length: %ld\r\n\r\n", (long)s.length);

      if (!request_reinit(request, kpoll_od)) {
        goto end_connection;
      }

      sb_prepend_buffer(&response, buffer, rc);
      s = SB_TO_SV(response);

      if (-1 == write(request->socket, s.s, s.length)) {
        if (EWOULDBLOCK != errno) {
          goto end_connection;
        }
        return;
      }
      return;
    }

    // Nothing would resume a partial send, so send the whole file now.
    for (;;) {
      int rc;
      if (!send_file_chunk(request->socket, request->file_fd, 8192, &rc)) {
        goto end_connection;
      }
      if (8192 == rc) {
        continue;
      }
      {
        u64 diag_ct0 = uptime_ms();
        close(request->file_fd);
        u64 diag_ct1 = uptime_ms();
        if (diag_ct1 - diag_ct0 > 3) {
          DIAG_LOG("TIMING close(file_fd=%d) took %lums\n",
                   request->file_fd, (unsigned long)(diag_ct1 - diag_ct0));
        }
      }
      request->file_fd = -1;
      if (!request_reinit(request, kpoll_od)) {
        goto end_connection;
      }
      break;
    }
  }
  return;
end_connection: {
  int sockfd = request->socket;
  if (request->read_pending) {
    ev.od = request->pending_reply;
    ev.mod = KEVENT_DEL_OD;
    kpoll(kpoll_od, &ev, 1, NULL, 0);
    // Only pread_result() closes a reply od, and it never runs for this one.
    close(request->pending_reply);
  }

  // Later events in httpd_loop()'s current batch can still point at it.
  for (size_t k = 0; k < num_remaining_events; k++) {
    if (remaining_events[k].object == request) {
      remaining_events[k].object_type = 0;
    }
  }

  free(request);
  close(sockfd);
}
}

#define HTTPD_MAX_EVENTS 32

void httpd_loop(int listener) {
  int kpoll_od = kpoll_create();
  if (-1 == kpoll_od) {
    printf("kpoll_create() failed: %s (errno %d)\n", strerror(errno), errno);
  }

  u64 accept_request_id;
  if (!listener_arm_accept(listener, kpoll_od, &accept_request_id)) {
    return;
  }

  static u64 diag_iterations = 0;
  static u64 diag_timeouts = 0;
  static u64 diag_last_report_ms = 0;
  static u64 diag_prev_iter_end_ms = 0;

  for (;;) {
    u64 diag_iter_start_ms = uptime_ms();
    if (0 != diag_prev_iter_end_ms) {
      u64 gap = diag_iter_start_ms - diag_prev_iter_end_ms;
      if (gap > 100) {
        DIAG_LOG("TIMING gap between loop iterations: %lums (outside "
                 "kpoll() itself)\n",
                 (unsigned long)gap);
      }
    }

    struct kevent events[HTTPD_MAX_EVENTS];
    memset(events, 0, sizeof(events));
    size_t nevents = 0;
    u64 diag_kpoll_t0 = uptime_ms();
    kpoll(kpoll_od, events, HTTPD_MAX_EVENTS, &nevents, 50);
    u64 diag_kpoll_t1 = uptime_ms();
    if (diag_kpoll_t1 - diag_kpoll_t0 > 100) {
      DIAG_LOG("TIMING kpoll() call itself took %lums (requested 50ms)\n",
               (unsigned long)(diag_kpoll_t1 - diag_kpoll_t0));
    }

    diag_iterations++;
    if (0 == nevents) {
      diag_timeouts++;
    } else if (HTTPD_DIAG_LOGGING) {
      DIAG_LOG("t=%lu kpoll returned %lu event(s): ", (unsigned long)uptime_ms(),
               (unsigned long)nevents);
      for (size_t d = 0; d < nevents; d++) {
        printf("[od=%d type=%d flags=%d mod=%d] ", events[d].od,
               events[d].object_type, events[d].flags, events[d].mod);
      }
      printf("\n");
    }
    u64 now_ms = uptime_ms();
    if (now_ms - diag_last_report_ms >= 2000) {
      diag_last_report_ms = now_ms;
      DIAG_LOG("t=%lu iterations=%lu timeouts=%lu (real=%lu)\n",
               (unsigned long)now_ms, (unsigned long)diag_iterations,
               (unsigned long)diag_timeouts,
               (unsigned long)(diag_iterations - diag_timeouts));
    }

    for (size_t i = 0; i < nevents; i++) {
      u64 diag_d0 = uptime_ms();
      switch (events[i].object_type) {
      case TYPE_LISTEN_SOCKET:
        httpd_handle_incoming(listener, kpoll_od, &accept_request_id);
        break;
      case TYPE_LISTEN_CLIENT:
        httpd_handle_client(kpoll_od, events[i].od, events[i].object,
                            &events[i + 1], nevents - i - 1);
        break;
      }
      u64 diag_d1 = uptime_ms();
      if (diag_d1 - diag_d0 > 50) {
        DIAG_LOG("TIMING dispatch(object_type=%d, od=%d) took %lums\n",
                 events[i].object_type, events[i].od,
                 (unsigned long)(diag_d1 - diag_d0));
      }
    }
    diag_prev_iter_end_ms = uptime_ms();
  }
}

int main(int argc, char **argv) {
  int port = 80;
  char *root = "/";

  int opt;
  for (; -1 != (opt = getopt(argc, argv, "d:p:"));) {
    switch (opt) {
    case 'p':
      port = atoi(optarg);
      break;
    case 'd':
      root = optarg;
      break;
    case '?':
      printf("Unknown option: %c\n", optopt);
      break;
    }
  }

  struct sandbox sandbox;
  sandbox_init_base(&sandbox);
  assert_errno(sandbox_keep_od(&sandbox, 1));
  assert_errno(sandbox_bind(&sandbox, root, "/", O_RDONLY));
  assert_errno(sandbox_bind(&sandbox, "/ipc/net", "/ipc/net", O_RDWR));
  assert_errno(sandbox_enter(&sandbox));

  // The bind already rooted "/" at `root`, so chdir(root) would compose
  // it twice.
  chdir("/");

  int sockfd = socket(AF_INET, SOCK_STREAM, 0);
  if (-1 == sockfd) {
    printf("socket() failed: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  struct sockaddr_in addr = {.sin_family = AF_INET,
                             .sin_port = htons((u16)port),
                             .sin_addr.s_addr = htonl(INADDR_ANY)};
  if (-1 == bind(sockfd, (struct sockaddr *)&addr, sizeof(addr))) {
    printf("bind(port %d) failed: %s (errno %d)\n", port, strerror(errno),
           errno);
    return 1;
  }
  if (-1 == listen(sockfd, SOMAXCONN)) {
    printf("listen() failed: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }

  // bind(root, "/") here would root the already-rooted "/" a second time.
  sandbox_clear(&sandbox);
  assert_errno(sandbox_keep_allocator(&sandbox));
  assert_errno(sandbox_keep_od(&sandbox, 1));
  assert_errno(sandbox_keep_od(&sandbox, sockfd));
  assert_errno(sandbox_bind(&sandbox, "/", "/", O_RDONLY));
  assert_errno(sandbox_enter(&sandbox));
  sandbox_free(&sandbox);

  sb_init(&response);

  httpd_loop(sockfd);

  close(sockfd);
  return 1;
}
