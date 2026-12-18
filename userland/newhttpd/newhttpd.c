// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#include <assert.h>
#include <async_fs.h>
#include <dirent.h>
#include <errno.h>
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
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uptime.h>
#include <syscalls.h>
#include <tb/sb.h>
#include <tb/sv.h>
#include <unistd.h>

#include "../libzap/libzap.h"

#define LOG(fmt, ...) logmsg("newhttpd", fmt, ##__VA_ARGS__)

// 128 (~33KB of struct dirent) does not fit this process's stack.
#define HTTPD_DIRENT_BATCH 16
#define HTTPD_FILE_CHUNK 8192
#define HTTPD_MAX_EVENTS 128
#define HTTPD_BODY_BUFFER_BYTES ((size_t)8 << 20)
// The region a file's server relays the body through.
#define HTTPD_REGION_BYTES 262144
// A smaller file fits one zap_pread() reply and is not worth an attach.
#define HTTPD_ATTACH_MIN 8192

// Shared with netd through the listening socket; NULL when netd gave none
// and file bodies go out with write().
static struct zap_buffer *body_buffer;
static int root_fd = -1;
static struct zap_buffer *root_buffer;

struct http_request {
  struct zap_ctx *zap;
  int socket;

  // One per outstanding zap_* op, plus a baseline "still open" hold that
  // only request_close() drops.
  int refcount;
  bool closing;

  struct sb client_buffer;
  // A view into `client_buffer`: valid only until request_reinit().
  struct sv path;

  char outgoing_header[128];
  int outgoing_header_length;
  bool outgoing_header_sent;

  struct stat statbuf;

  int file_fd;
  // body_buffer as file_fd's server knows it, NULL if it is not attached.
  struct zap_buffer *file_buffer;
  size_t file_offset;
  int is_directory;
  int status_code;
};

static bool set_fd_nonblocking(int fd) {
  int flags = ipc_control(fd, IPC_CONTROL_GETFL, 0);
  if (-1 == flags) {
    LOG("ipc_control(%d, GETFL) failed\n", fd);
    return false;
  }
  flags |= O_NONBLOCK;
  if (0 != ipc_control(fd, IPC_CONTROL_SETFL, flags)) {
    LOG("ipc_control(%d, SETFL) failed: %s (errno %d)\n", fd, strerror(errno),
        errno);
    return false;
  }
  return true;
}

static int readdir_multi(DIR *dir, struct dirent *entries, int max) {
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

static void request_ref(struct http_request *r) {
  r->refcount++;
}

static void request_close_file(struct http_request *r) {
  if (r->file_buffer) {
    if (r->file_buffer != root_buffer) {
      zap_buffer_close(r->file_buffer);
    }
    r->file_buffer = NULL;
  }
  close(r->file_fd);
  r->file_fd = -1;
}

static void request_unref(struct http_request *r) {
  r->refcount--;
  if (0 == r->refcount) {
    request_close_file(r);
    close(r->socket);
    sb_free(&r->client_buffer);
    free(r);
  }
}

// Drops the completing op's reference. False once closing: `r` may then
// already be freed and must not be touched.
static bool request_op_begin(struct http_request *r) {
  bool was_closing = r->closing;
  request_unref(r);
  return !was_closing;
}

// Idempotent. Outstanding ops keep `r` alive until their completions run.
static void request_close(struct http_request *r) {
  if (r->closing) {
    return;
  }
  r->closing = true;
  request_unref(r);
}

static void on_header_data(err_t status, struct zap_request *request);
static void begin_response(struct http_request *r);
static void open_error_page(struct http_request *r);

static void request_reinit(struct http_request *r) {
  sb_reset(&r->client_buffer);
  r->path = (struct sv){0};
  r->is_directory = 0;
  r->status_code = 0;

  request_ref(r);
  err_t err = zap_read(r->zap, r->socket, 4096, on_header_data, r);
  if (ERROR_SUCCESS != err) {
    request_unref(r);
    request_close(r);
  }
}

static void on_fstat_error_page(err_t status, struct zap_request *request) {
  struct http_request *r = request->ctx;
  if (!request_op_begin(r)) {
    return;
  }
  if (ERROR_SUCCESS == status) {
    r->statbuf = request->req.fstat.statbuf;
  } else {
    request_close_file(r);
  }
  begin_response(r);
}

static void on_open_error_page(err_t status, struct zap_request *request) {
  struct http_request *r = request->ctx;
  if (!request_op_begin(r)) {
    return;
  }
  r->file_fd = (ERROR_SUCCESS == status) ? request->req.open.fd : -1;
  if (-1 != r->file_fd) {
    if (0 != request->req.open.statbuf.st_mode) {
      r->statbuf = request->req.open.statbuf;
      begin_response(r);
      return;
    }
    request_ref(r);
    if (ERROR_SUCCESS ==
        zap_fstat(r->zap, r->file_fd, on_fstat_error_page, r)) {
      return;
    }
    request_unref(r);
    request_close_file(r);
  }
  begin_response(r);
}

static err_t open_root_path(struct zap_ctx *zap, const char *path,
                            void (*callback)(err_t status,
                                             struct zap_request *request),
                            void *user_ctx) {
  if (-1 != root_fd) {
    return zap_open_on_buf(zap, root_fd, path, O_RDONLY, root_buffer, callback,
                           user_ctx);
  }
  return zap_open(zap, path, O_RDONLY, callback, user_ctx);
}

static void open_error_page(struct http_request *r) {
  char path_buffer[16];
  snprintf(path_buffer, sizeof(path_buffer), "/%3d.html", r->status_code);

  request_ref(r);
  err_t err = open_root_path(r->zap, path_buffer, on_open_error_page, r);
  if (ERROR_SUCCESS != err) {
    request_unref(r);
    r->file_fd = -1;
    begin_response(r);
  }
}

static void on_fstat_index(err_t status, struct zap_request *request) {
  struct http_request *r = request->ctx;
  if (!request_op_begin(r)) {
    return;
  }
  if (ERROR_SUCCESS != status) {
    r->status_code = 500;
    request_close_file(r);
    open_error_page(r);
    return;
  }
  r->statbuf = request->req.fstat.statbuf;
  r->is_directory = 0;
  r->status_code = 200;
  begin_response(r);
}

static void on_open_index(err_t status, struct zap_request *request) {
  struct http_request *r = request->ctx;
  if (!request_op_begin(r)) {
    return;
  }

  if (ERROR_SUCCESS != status) {
    // No index.html: list the directory on_open_main left in r->file_fd.
    r->status_code = 200;
    begin_response(r);
    return;
  }

  close(r->file_fd);
  r->file_fd = request->req.open.fd;
  if (0 != request->req.open.statbuf.st_mode) {
    r->statbuf = request->req.open.statbuf;
    r->is_directory = 0;
    r->status_code = 200;
    begin_response(r);
    return;
  }
  request_ref(r);
  if (ERROR_SUCCESS != zap_fstat(r->zap, r->file_fd, on_fstat_index, r)) {
    request_unref(r);
    r->status_code = 500;
    request_close_file(r);
    open_error_page(r);
  }
}

static void handle_main_stat(struct http_request *r, struct stat statbuf) {
  r->statbuf = statbuf;
  r->is_directory = S_ISDIR(r->statbuf.st_mode);

  if (r->is_directory) {
    // The difference in buffer size is intentional to be able to
    // append "/index.html".
    char path_buffer[256 + 11];
    sv_to_cstring_buffer(r->path, path_buffer, 256);
    strcat(path_buffer, "/index.html");

    request_ref(r);
    err_t err = open_root_path(r->zap, path_buffer, on_open_index, r);
    if (ERROR_SUCCESS != err) {
      request_unref(r);
      r->status_code = 404;
      open_error_page(r);
    }
    return;
  }

  r->status_code = 200;
  begin_response(r);
}

static void on_fstat_main(err_t status, struct zap_request *request) {
  struct http_request *r = request->ctx;
  if (!request_op_begin(r)) {
    return;
  }
  if (ERROR_SUCCESS != status) {
    r->status_code = 500;
    request_close_file(r);
    open_error_page(r);
    return;
  }
  handle_main_stat(r, request->req.fstat.statbuf);
}

static void on_open_main(err_t status, struct zap_request *request) {
  struct http_request *r = request->ctx;
  if (!request_op_begin(r)) {
    return;
  }

  if (ERROR_SUCCESS != status) {
    r->status_code = 404;
    r->file_fd = -1;
    open_error_page(r);
    return;
  }

  r->file_fd = request->req.open.fd;
  if (0 != request->req.open.statbuf.st_mode) {
    handle_main_stat(r, request->req.open.statbuf);
    return;
  }
  request_ref(r);
  if (ERROR_SUCCESS != zap_fstat(r->zap, r->file_fd, on_fstat_main, r)) {
    request_unref(r);
    r->status_code = 500;
    request_close_file(r);
    open_error_page(r);
  }
}

static void parse_incoming_request(struct http_request *r) {
  struct sv l = SB_TO_SV(r->client_buffer);
  struct sv method = sv_split_delim(l, &l, ' ');
  struct sv path = sv_split_space(l, &l);
  r->path = path;
  r->file_fd = -1;
  r->is_directory = 0;

  if (!sv_eq(method, C_TO_SV("GET"))) {
    r->status_code = 400;
    open_error_page(r);
    return;
  }

  char path_buffer[256];
  sv_to_cstring_buffer(path, path_buffer, sizeof(path_buffer));

  request_ref(r);
  err_t err = open_root_path(r->zap, path_buffer, on_open_main, r);
  if (ERROR_SUCCESS != err) {
    request_unref(r);
    r->status_code = 404;
    open_error_page(r);
  }
}

static void on_header_data(err_t status, struct zap_request *request) {
  struct http_request *r = request->ctx;
  if (!request_op_begin(r)) {
    return;
  }

  if (ERROR_SUCCESS != status || 0 == request->req.read.buffer_length) {
    request_close(r);
    return;
  }

  if (!sb_append_buffer(&r->client_buffer, request->req.read.buffer,
                        request->req.read.buffer_length)) {
    request_close(r);
    return;
  }

  struct sv string_view = SB_TO_SV(r->client_buffer);
  if (!sv_eq(C_TO_SV("\r\n\r\n"), sv_take_end(string_view, NULL, 4))) {
    // Headers not complete yet - go around again.
    request_ref(r);
    err_t err = zap_read(r->zap, r->socket, 4096, on_header_data, r);
    if (ERROR_SUCCESS != err) {
      request_unref(r);
      request_close(r);
    }
    return;
  }

  parse_incoming_request(r);
}

static void read_file_chunk(struct http_request *r);
static void send_file_body(struct http_request *r);
static void on_body_written(err_t status, struct zap_request *request);

static void on_file_chunk(err_t status, struct zap_request *request) {
  struct http_request *r = request->ctx;
  if (!request_op_begin(r)) {
    return;
  }

  if (ERROR_SUCCESS != status || 0 == request->req.read.buffer_length) {
    request_close_file(r);
    request_reinit(r);
    return;
  }

  size_t buffer_length = request->req.read.buffer_length;
  if (!r->outgoing_header_sent) {
    buffer_length += r->outgoing_header_length;
  }

  void *region =
      body_buffer ? zap_buffer_alloc(body_buffer, buffer_length) : NULL;
  if (region) {
    char *p = region;
    if (!r->outgoing_header_sent) {
      memcpy(p, r->outgoing_header, r->outgoing_header_length);
      p += r->outgoing_header_length;
    }

    memcpy(p, request->req.read.buffer, request->req.read.buffer_length);
    request_ref(r);
    if (ERROR_SUCCESS == zap_submit_write(r->zap, r->socket, body_buffer,
                                          region, buffer_length,
                                          on_body_written, r)) {
      return;
    }
    request_unref(r);
    zap_buffer_free(body_buffer, region);
  }

  char *tmp = NULL;
  char *buffer = request->req.read.buffer;
  buffer_length = request->req.read.buffer_length;

  size_t header_sent = 0;
  if (!r->outgoing_header_sent) {
    r->outgoing_header_sent = true;

    tmp = malloc(buffer_length + r->outgoing_header_length);
    if (tmp) {
      buffer_length += r->outgoing_header_length;
      memcpy(tmp, r->outgoing_header, r->outgoing_header_length);
      memcpy(tmp + r->outgoing_header_length, request->req.read.buffer,
             request->req.read.buffer_length);
      buffer = tmp;
      header_sent = r->outgoing_header_length;
    } else {
      if (-1 ==
          write(r->socket, r->outgoing_header, r->outgoing_header_length)) {
        request_close_file(r);
        request_close(r);
        return;
      }
    }
  }

  int w = write(r->socket, buffer, buffer_length);
  if (tmp) {
    free(tmp);
  }
  if (-1 == w || w < header_sent) {
    request_close_file(r);
    request_close(r);
    return;
  }
  w -= header_sent;
  // write() can be short; advance by only what was sent.
  r->file_offset += (size_t)w;
  read_file_chunk(r);
}

static void on_body_written(err_t status, struct zap_request *request) {
  struct http_request *r = request->ctx;
  if (!request_op_begin(r)) {
    return;
  }
  if (ERROR_SUCCESS != status) {
    request_close_file(r);
    request_close(r);
    return;
  }
  size_t hl = 0;
  if (!r->outgoing_header_sent) {
    if (request->req.submit.length < r->outgoing_header_length) {
      request_close_file(r);
      request_close(r);
      return;
    }
    r->outgoing_header_sent = true;
    hl = r->outgoing_header_length;
  }
  r->file_offset += request->req.submit.length - hl;
  read_file_chunk(r);
}

static void read_file_chunk(struct http_request *r) {
  if (r->file_offset >= (size_t)r->statbuf.st_size) {
    request_close_file(r);
    request_reinit(r);
    return;
  }

  request_ref(r);
  err_t e = zap_pread(r->zap, r->file_fd, HTTPD_FILE_CHUNK, r->file_offset,
                      on_file_chunk, r);
  if (ERROR_SUCCESS != e) {
    request_unref(r);
    request_close_file(r);
    request_close(r);
  }
}

static void on_file_attached(err_t status, struct zap_request *request) {
  (void)status;
  struct http_request *r = request->ctx;
  struct zap_buffer *attached = request->req.attach.buffer;
  if (!request_op_begin(r)) {
    if (attached) {
      zap_buffer_close(attached);
    }
    return;
  }
  r->file_buffer = attached;
  send_file_body(r);
}

static void relay_file(struct http_request *r);

static void on_file_relayed(err_t status, struct zap_request *request) {
  struct http_request *r = request->ctx;
  size_t n = request->req.relay.length;
  zap_buffer_free(body_buffer, request->req.relay.region);
  if (!request_op_begin(r)) {
    return;
  }
  // No byte has moved: the body goes through us instead.
  if (ERROR_OPERATION_NOT_SUPPORTED == status) {
    read_file_chunk(r);
    return;
  }
  if (ERROR_SUCCESS != status) {
    request_close_file(r);
    request_close(r);
    return;
  }
  // The end of the file.
  if (0 == n) {
    request_close_file(r);
    request_reinit(r);
    return;
  }
  r->file_offset += n;
  relay_file(r);
}

// The header is out by now: the file's server writes only the file's bytes.
static void relay_file(struct http_request *r) {
  size_t total = (size_t)r->statbuf.st_size;
  if (r->file_offset >= total) {
    request_close_file(r);
    request_reinit(r);
    return;
  }
  size_t want = total - r->file_offset;
  if (want > HTTPD_REGION_BYTES) {
    want = HTTPD_REGION_BYTES;
  }
  void *region = zap_buffer_alloc(body_buffer, want);
  if (!region) {
    read_file_chunk(r);
    return;
  }
  request_ref(r);
  err_t e = zap_submit_relay(r->zap, r->file_fd, r->file_buffer, region,
                             total - r->file_offset, r->file_offset, r->socket,
                             body_buffer, on_file_relayed, r);
  if (ERROR_SUCCESS != e) {
    request_unref(r);
    zap_buffer_free(body_buffer, region);
    request_close_file(r);
    request_close(r);
  }
}

static void on_file_head_written(err_t status, struct zap_request *request) {
  struct http_request *r = request->ctx;
  if (!request_op_begin(r)) {
    return;
  }
  if (ERROR_SUCCESS != status) {
    request_close_file(r);
    request_close(r);
    return;
  }
  size_t hdr_len = 0;
  if (!r->outgoing_header_sent) {
    r->outgoing_header_sent = true;
    hdr_len = (size_t)r->outgoing_header_length;
  }
  r->file_offset = request->req.submit.length - hdr_len;
  relay_file(r);
}

static void on_file_head_read(err_t status, struct zap_request *request) {
  struct http_request *r = request->ctx;
  void *region = request->req.submit.data;
  size_t hdr_len = request->req.submit.region_offset;
  size_t n = request->req.submit.length;
  if (!request_op_begin(r)) {
    zap_buffer_free(body_buffer, region);
    return;
  }
  if (ERROR_SUCCESS != status || 0 == n) {
    zap_buffer_free(body_buffer, region);
    request_close_file(r);
    request_reinit(r);
    return;
  }
  request_ref(r);
  err_t e = zap_submit_write(r->zap, r->socket, body_buffer, region,
                             hdr_len + n, on_file_head_written, r);
  if (ERROR_SUCCESS != e) {
    request_unref(r);
    zap_buffer_free(body_buffer, region);
    request_close_file(r);
    request_close(r);
  }
}

// The header and the file's start leave in one write. Only a file larger
// than the region is worth a relay.
static void send_file_head(struct http_request *r) {
  size_t hdr_len =
      r->outgoing_header_sent ? 0 : (size_t)r->outgoing_header_length;
  size_t want = (size_t)r->statbuf.st_size;
  if (want > HTTPD_REGION_BYTES - hdr_len) {
    want = (HTTPD_REGION_BYTES - hdr_len) & ~(size_t)4095;
  }
  void *region = zap_buffer_alloc(body_buffer, hdr_len + want);
  if (!region) {
    read_file_chunk(r);
    return;
  }
  if (hdr_len > 0) {
    memcpy(region, r->outgoing_header, hdr_len);
  }
  request_ref(r);
  err_t e = zap_submit_pread_at(r->zap, r->file_fd, r->file_buffer, region,
                                hdr_len, want, 0, on_file_head_read, r);
  if (ERROR_SUCCESS != e) {
    request_unref(r);
    zap_buffer_free(body_buffer, region);
    request_close_file(r);
    request_close(r);
  }
}

static void send_file_body(struct http_request *r) {
  r->file_offset = 0;
  if (r->file_buffer) {
    send_file_head(r);
    return;
  }
  read_file_chunk(r);
}

// Every branch of the open chain ends here once status_code, is_directory
// and file_fd are settled.
static void begin_response(struct http_request *r) {
  if (r->is_directory) {
    struct sb body;
    sb_init(&body);
    sb_append_sv(&body, C_TO_SV("<!DOCTYPE html><html>List of "));
    sb_append_sv(&body, r->path);

    DIR *directory = fdopendir(r->file_fd);
    for (;;) {
      struct dirent entries[HTTPD_DIRENT_BATCH];
      int n = readdir_multi(directory, entries, HTTPD_DIRENT_BATCH);
      if (n <= 0) {
        break;
      }
      for (int i = 0; i < n; i++) {
        sb_append_sv(&body, C_TO_SV("<br><a href=\""));
        sb_append_sv(&body, r->path);
        sb_append(&body, entries[i].d_name);
        sb_append_sv(&body, C_TO_SV("\">"));
        sb_append(&body, entries[i].d_name);
        sb_append_sv(&body, C_TO_SV("</a>"));
      }
    }
    closedir(directory); // closes r->file_fd too.
    r->file_fd = -1;
    sb_append_sv(&body, C_TO_SV("</html>"));

    char header[512];
    int header_len = snprintf(header, sizeof(header),
                              "HTTP/1.1 %d\r\nKeep-Alive: timeout=5, "
                              "max=1000\r\nContent-Length: %ld\r\n\r\n",
                              r->status_code, (long)body.length);
    sa_assert_check(header_len < sizeof(header));

    if (sb_prepend_buffer(&body, header, header_len)) {
      write(r->socket, body.string, body.length);
    } else {
      write(r->socket, header, header_len);
      write(r->socket, body.string, body.length);
    }
    sb_free(&body);
    request_reinit(r);
    return;
  }

  if (-1 == r->file_fd) {
    char error_message[4096];
    int rc = sprintf(error_message, "<!DOCTYPE html><html>Error %3d<br>\
The server administrator was too lazy to create a custom error page for this.</html>",
                     r->status_code);
    char header[512];
    int header_len = sprintf(header,
                             "HTTP/1.1 %d\r\nKeep-Alive: timeout=5, "
                             "max=1000\r\nContent-Length: %d\r\n\r\n%s",
                             r->status_code, rc, error_message);
    write(r->socket, header, header_len);
    request_reinit(r);
    return;
  }

  r->outgoing_header_length = sprintf(r->outgoing_header,
                                      "HTTP/1.1 %d\r\nKeep-Alive: timeout=5, "
                                      "max=1000\r\nContent-Length: %ld\r\n\r\n",
                                      r->status_code, (long)r->statbuf.st_size);
  r->outgoing_header_sent = false;

  if (0 == r->statbuf.st_size) {
    write(r->socket, r->outgoing_header, r->outgoing_header_length);
    request_close_file(r);
    request_reinit(r);
    return;
  }

  if (root_buffer) {
    r->file_buffer = root_buffer;
    send_file_body(r);
    return;
  }

  if (body_buffer && r->statbuf.st_size >= HTTPD_ATTACH_MIN) {
    request_ref(r);
    if (ERROR_SUCCESS == zap_buffer_attach(r->zap, body_buffer, r->file_fd,
                                           on_file_attached, r)) {
      write(r->socket, r->outgoing_header, r->outgoing_header_length);
      r->outgoing_header_sent = true;
      return;
    }
    request_unref(r);
  }
  send_file_body(r);
}

static void on_accept(int fd, struct sockaddr_in *addr, void *user_ctx) {
  (void)addr;
  struct zap_ctx *zap = user_ctx;

  struct http_request *r = malloc(sizeof(struct http_request));
  if (!r) {
    close(fd);
    return;
  }
  memset(r, 0, sizeof(*r));
  r->zap = zap;
  r->socket = fd;
  r->file_fd = -1;
  r->refcount = 1; // this connection's own baseline "still open" hold.
  sb_init_capacity(&r->client_buffer, 512);
  sb_set_max_capacity(&r->client_buffer, 8192);

  set_fd_nonblocking(fd);

  request_reinit(r);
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
    LOG("socket() failed: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  struct sockaddr_in addr = {.sin_family = AF_INET,
                             .sin_port = htons((u16)port),
                             .sin_addr.s_addr = htonl(INADDR_ANY)};
  if (-1 == bind(sockfd, (struct sockaddr *)&addr, sizeof(addr))) {
    LOG("bind(port %d) failed: %s (errno %d)\n", port, strerror(errno), errno);
    return 1;
  }
  if (-1 == listen(sockfd, SOMAXCONN)) {
    LOG("listen() failed: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }

  // bind(root, "/") here would root the already-rooted "/" a second time.
  // sandbox_clear() drops the allocator too, so it is restated like fd 1.
  sandbox_clear(&sandbox);
  assert_errno(sandbox_keep_allocator(&sandbox));
  assert_errno(sandbox_keep_od(&sandbox, 1));
  assert_errno(sandbox_keep_od(&sandbox, sockfd));
  assert_errno(sandbox_bind(&sandbox, "/", "/", O_RDONLY));
  assert_errno(sandbox_enter(&sandbox));
  sandbox_free(&sandbox);

  // After the last sandbox_enter(): a kpoll od created before it would
  // have to be in the keep list.
  err_t e;
  struct zap_ctx *zap;
  if (ERROR_SUCCESS != (e = zap_init(HTTPD_MAX_EVENTS, &zap))) {
    LOG("zap_init failed: %s (%d)\n", error_name(e), e);
    return 1;
  }

  int allocator;
  if (ERROR_SUCCESS !=
      (e = sa_alloc_mint(sa_default_allocator(), ALLOC_TIER_BEST_EFFORT,
                         HTTPD_BODY_BUFFER_BYTES / 4096 + 16, &allocator))) {
    LOG("minting the body buffer's allocator failed: %s (%d)\n", error_name(e),
        e);
  } else {
    if (ERROR_SUCCESS !=
        (e = zap_buffer_establish(sockfd, allocator, HTTPD_BODY_BUFFER_BYTES,
                                  &body_buffer))) {
      LOG("no body buffer: %s (%d)\n", error_name(e), e);
    }
    close(allocator);
  }

  root_fd = open("/", O_RDONLY);
  if (-1 != root_fd && body_buffer) {
    if (ERROR_SUCCESS !=
        (e = zap_buffer_attach_once(body_buffer, root_fd, &root_buffer))) {
      LOG("attaching body buffer to root failed: %s (%d)\n", error_name(e), e);
    }
  }

  if (ERROR_SUCCESS != (e = zap_accept(zap, sockfd, on_accept, zap))) {
    LOG("zap_accept failed: %s (%d)\n", error_name(e), e);
    return 1;
  }

  e = zap_run(zap, 50);
  LOG("zap_run failed: %s (%d)\n", error_name(e), e);

  close(sockfd);
  return 0;
}
