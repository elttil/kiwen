// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <error.h>
#include <fcntl.h>
#include <limits.h>
#include <lock.h>
#include <log.h>
#include <mount_table.h>
#include <path_resolve.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc_control.h>
#include <sys/kpoll.h>
#include <sys/stat.h>
#include <sys/tsc.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

#define LOG(fmt, ...) logmsg("ipc-perf", fmt, ##__VA_ARGS__)

// rdtsc, not uptime_ms(): the deltas are microseconds, and uptime_ms() is
// itself a syscall.
#define PERF_LOG_WINDOW 256

// Off: every polling process would flood the shared stdout channel.
#define IPC_PERF_LOGGING 0

struct perf_counter {
  const char *label;
  u64 calls;
  u64 window_total_cycles;
};

static void perf_record(struct perf_counter *c, u64 elapsed_cycles) {
  c->calls++;
  c->window_total_cycles += elapsed_cycles;
  if (0 == c->calls % PERF_LOG_WINDOW) {
#if IPC_PERF_LOGGING
    u64 avg_cycles = c->window_total_cycles / PERF_LOG_WINDOW;
    u64 mhz = tsc_mhz_cached();
    u64 avg_ns = mhz ? (avg_cycles * 1000) / mhz : 0;
    LOG("%s: last %d calls, avg %llu cycles/call (%llu ns/call)\n", c->label,
        PERF_LOG_WINDOW, avg_cycles, avg_ns);
#endif
    c->window_total_cycles = 0;
  }
}

static struct perf_counter fs_read_once_perf = {.label = "fs_read_once"};
static struct perf_counter fs_write_once_perf = {.label = "fs_write_once"};

// One pair per thread (~32KB each). Each live range is one call, and no
// function using them calls another that does.
struct fs_buffers {
  struct fs_request req;
  struct fs_reply reply;
};

static struct fs_buffers first_buffers;
static volatile int first_buffers_taken;
static __thread struct fs_buffers *thread_buffers;

static struct fs_buffers *buffers(void) {
  if (thread_buffers) {
    return thread_buffers;
  }
  if (0 == a_cas(&first_buffers_taken, 0, 1)) {
    thread_buffers = &first_buffers;
  } else {
    thread_buffers = malloc(sizeof(*thread_buffers));
    sa_assert_todo(thread_buffers);
  }
  return thread_buffers;
}

void __async_fs_thread_exit(void) {
  if (&first_buffers == thread_buffers) {
    a_store(&first_buffers_taken, 0);
  } else {
    free(thread_buffers);
  }
  thread_buffers = NULL;
}

#define g_req (buffers()->req)
#define g_reply (buffers()->reply)

static err_t recv_reply_within(int fd, struct fs_reply *reply, int *attached_fd,
                               u64 timeout) {
  u64 recv_len, recv_count = 0;
  int recv_fd;
  err_t err = sa_ipc_recv(fd, reply, sizeof(*reply), &recv_len, &recv_fd,
                          attached_fd ? 1 : 0, &recv_count, timeout);
  if (ERROR_SUCCESS != err) {
    return err;
  }
  int got_fd = (attached_fd && recv_count > 0) ? (int)recv_fd : -1;
  // Bytes past reply->length are left over from an earlier reply.
  if (recv_len < FS_REPLY_HEADER_SIZE) {
    sa_close(got_fd);
    return ERROR_GENERIC_TODO;
  }
  if (attached_fd) {
    *attached_fd = got_fd;
  }
  return ERROR_SUCCESS;
}

static err_t recv_reply_with_timeout(int fd, struct fs_reply *reply,
                                     int *attached_fd) {
  return recv_reply_within(fd, reply, attached_fd, FS_REPLY_TIMEOUT_MS);
}

// WRITE and CTL callers clamp req->arg to FS_DATA_MAX before this.
static size_t fs_request_wire_size(const struct fs_request *req) {
  switch (req->op) {
  // Every path-addressed op must send path[], or the server sees a stale one.
  case FS_OP_OPEN:
  case FS_OP_MKDIR:
  case FS_OP_UNLINK:
  case FS_OP_RMDIR:
  case FS_OP_WATCH:
    return FS_REQUEST_HEADER_SIZE + strnlen(req->path, FS_PATH_MAX - 1) + 1;
  case FS_OP_RENAME:
    return FS_REQUEST_HEADER_SIZE + FS_PATH_MAX +
           strnlen((const char *)req->data + FS_PATH_MAX, FS_PATH_MAX - 1) + 1;
  case FS_OP_WRITE:
  case FS_OP_CTL:
    return FS_REQUEST_HEADER_SIZE + (size_t)req->arg;
  case FS_OP_READ_BUF:
  case FS_OP_WRITE_BUF:
    return FS_REQUEST_HEADER_SIZE + sizeof(req->buffer_offset);
  case FS_OP_READ_BUFV:
  case FS_OP_WRITE_BUFV:
    return FS_REQUEST_HEADER_SIZE + (size_t)req->arg * sizeof(req->ranges[0]);
  case FS_OP_RELAY:
    return FS_REQUEST_HEADER_SIZE + sizeof(req->relay);
  default:
    return FS_REQUEST_HEADER_SIZE;
  }
}

static err_t request_channel(int connection, int *reader, int *writer) {
  TRY(sa_channel(reader, writer));
  // A new od numbered `connection` means `connection` was not open.
  if (connection == *reader || connection == *writer) {
    close(*reader);
    close(*writer);
    return ERROR_INVALID_OD;
  }
  return ERROR_SUCCESS;
}

// A connection may be shared by other clients, so a reply never comes back on
// it: each request carries a private one-shot reply channel, and the reader
// of that channel is how the caller names the request from then on.
// `supplied` (-1 for none) travels after the reply channel and stays the
// caller's to close.
static err_t send_request_status_ex(int fd, struct fs_request *req,
                                    int *out_reply_od, int supplied) {
  return sa_ipc_call(fd, req, fs_request_wire_size(req), &supplied,
                     (-1 == supplied) ? 0 : 1, out_reply_od,
                     TIMEOUT_IPC_DEFAULT);
}

static int send_request(int fd, struct fs_request *req, int *out_reply_od) {
  err_t e = send_request_status_ex(fd, req, out_reply_od, -1);
  if (ERROR_SUCCESS != e) {
    errno = error_to_errno(e);
    return -1;
  }
  return 0;
}

// The od a successful open hands back: the server's own if it attached
// one, else the connection we offered. Takes *kept when it returns it.
static int connection_from_reply(int attached, int *kept) {
  if (-1 != attached) {
    return attached;
  }
  int connection = *kept;
  *kept = -1;
  return connection;
}

// Test and collect are one call: acting on a separate, stale "ready" would
// block in the collect.
int open_result_poll(int reply_od, int connection, int *out_fd) {
  // Zero: an empty channel returns ERROR_READ_WOULD_BLOCK instead of parking.
  u64 recv_len = 0, recv_count = 0;
  int recv_fd;
  err_t err = sa_ipc_recv(reply_od, &g_reply, sizeof(g_reply), &recv_len,
                          &recv_fd, 1, &recv_count, 0);
  if (ERROR_READ_WOULD_BLOCK == err) {
    return 0; // still in flight, both ods stay the caller's
  }
  int got_fd = (ERROR_SUCCESS == err && recv_count > 0) ? (int)recv_fd : -1;

  // Anything else is final: retire the request whatever the answer.
  close(reply_od);
  int kept = connection;

  *out_fd = -1;
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
  } else if (recv_len < FS_REPLY_HEADER_SIZE) {
    errno = EIO;
  } else if (ERROR_SUCCESS != g_reply.status) {
    errno = error_to_errno(g_reply.status);
  } else if (-1 == (*out_fd = connection_from_reply(got_fd, &kept))) {
    errno = EIO;
  }
  sa_close(kept);
  if (-1 == *out_fd) {
    sa_close(got_fd);
  }
  return 1;
}

static err_t recv_reply(int reply_od, struct fs_reply *reply,
                        int *attached_fd) {
  err_t err = recv_reply_with_timeout(reply_od, reply, attached_fd);
  close(reply_od); // one-shot - discard either way
  if (ERROR_SUCCESS != err) {
    return err;
  }
  return reply->status;
}

static err_t send_open(int fd, const char *path, int flags, u64 buffer_handle,
                       int offered_reader, int *out_reply_od) {
  if (strlen(path) >= FS_PATH_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_OPEN;
  g_req.handle = buffer_handle;
  g_req.arg = (u64)flags;
  strlcpy(g_req.path, path, sizeof(g_req.path));
  return send_request_status_ex(fd, &g_req, out_reply_od, offered_reader);
}

// The connection is created here, on our own allocator, and offered to the
// server; a server that answers with an od of its own makes it unused.
err_t open_async_on_buf_status(int fd, const char *path, int flags,
                               u64 buffer_handle, int *out_reply_od,
                               int *out_connection) {
  int reader, writer;
  TRY(request_channel(fd, &reader, &writer));
  err_t e = send_open(fd, path, flags, buffer_handle, reader, out_reply_od);
  close(reader);
  if (ERROR_SUCCESS != e) {
    close(writer);
    return e;
  }
  *out_connection = writer;
  return ERROR_SUCCESS;
}

err_t open_async_on_status(int fd, const char *path, int flags,
                           int *out_reply_od, int *out_connection) {
  return open_async_on_buf_status(fd, path, flags, 0, out_reply_od,
                                  out_connection);
}

err_t open_async_on_offering(int fd, const char *path, int flags,
                             int connection_reader, int *out_reply_od) {
  return send_open(fd, path, flags, 0, connection_reader, out_reply_od);
}

int open_async_on_buf(int fd, const char *path, int flags, u64 buffer_handle,
                      int *out_reply_od, int *out_connection) {
  err_t e = open_async_on_buf_status(fd, path, flags, buffer_handle,
                                     out_reply_od, out_connection);
  if (ERROR_SUCCESS != e) {
    errno = error_to_errno(e);
    return -1;
  }
  return 0;
}

int open_async_on(int fd, const char *path, int flags, int *out_reply_od,
                  int *out_connection) {
  return open_async_on_buf(fd, path, flags, 0, out_reply_od, out_connection);
}

err_t open_async_status(const char *path, int flags, int *out_reply_od,
                        int *out_connection) {
  char absolute[PATH_MAX];
  int conn_fd;
  const char *remainder;
  if (0 != path_resolve_for_fs(path, absolute, sizeof(absolute), &conn_fd,
                               &remainder)) {
    return ENAMETOOLONG == errno ? ERROR_INVALID_ARGUMENT : ERROR_NO_FILE;
  }
  return open_async_on_status(conn_fd, remainder, flags, out_reply_od,
                              out_connection);
}

int open_async(const char *path, int flags, int *out_reply_od,
               int *out_connection) {
  char absolute[PATH_MAX];
  int conn_fd;
  const char *remainder;
  if (0 != path_resolve_for_fs(path, absolute, sizeof(absolute), &conn_fd,
                               &remainder)) {
    return -1;
  }
  return open_async_on(conn_fd, remainder, flags, out_reply_od, out_connection);
}

static err_t open_result_within(int reply_od, int connection, u64 timeout_ms,
                                int *out_fd, struct stat *out_stat) {
  int kept = connection;
  int attached_fd = -1;
  err_t status =
      recv_reply_within(reply_od, &g_reply, &attached_fd, timeout_ms);
  close(reply_od);
  if (ERROR_SUCCESS == status) {
    status = g_reply.status;
  }
  if (ERROR_SUCCESS == status) {
    *out_fd = connection_from_reply(attached_fd, &kept);
    if (out_stat) {
      memset(out_stat, 0, sizeof(*out_stat));
      if (g_reply.length >= sizeof(*out_stat)) {
        memcpy(out_stat, g_reply.data, sizeof(*out_stat));
      }
    }
  } else {
    sa_close(attached_fd);
  }
  sa_close(kept);
  return status;
}

err_t open_result_stat_status(int reply_od, int connection, int *out_fd,
                              struct stat *out_stat) {
  return open_result_within(reply_od, connection, FS_REPLY_TIMEOUT_MS, out_fd,
                            out_stat);
}

err_t open_result_status(int reply_od, int connection, int *out_fd,
                         u64 timeout) {
  return open_result_within(reply_od, connection, timeout, out_fd, NULL);
}

int open_result(int reply_od, int connection) {
  int fd;
  err_t status =
      open_result_status(reply_od, connection, &fd, FS_REPLY_TIMEOUT_MS);
  if (ERROR_SUCCESS != status) {
    errno = error_to_errno(status);
    return -1;
  }
  return fd;
}

int pread_async(int fd, size_t count, size_t offset, int *out_reply_od) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_READ;
  g_req.arg = count;
  g_req.offset = offset;

  return send_request(fd, &g_req, out_reply_od);
}

err_t pread_result_status(int reply_od, void *buf, size_t count,
                          size_t *out_n) {
  err_t status = recv_reply(reply_od, &g_reply, NULL);
  if (ERROR_SUCCESS != status) {
    return status;
  }

  size_t n = g_reply.length;
  if (n > count) {
    n = count;
  }
  if (n > FS_DATA_MAX) {
    n = FS_DATA_MAX;
  }
  memcpy(buf, g_reply.data, n);
  *out_n = n;
  return ERROR_SUCCESS;
}

ssize_t pread_result(int reply_od, void *buf, size_t count) {
  size_t n;
  err_t status = pread_result_status(reply_od, buf, count, &n);
  // POSIX read() reports EOF as 0, not -1.
  if (ERROR_IPC_CHANNEL_CLOSED == status) {
    return 0;
  }
  if (ERROR_SUCCESS != status) {
    errno = error_to_errno(status);
    return -1;
  }
  return (ssize_t)n;
}

int pread_result_poll(int reply_od, void *buf, size_t count, size_t *out_n) {
  u64 recv_len = 0;
  err_t err = sa_ipc_recv(reply_od, &g_reply, sizeof(g_reply), &recv_len, NULL,
                          0, NULL, 0);
  if (ERROR_READ_WOULD_BLOCK == err) {
    return 0;
  }
  close(reply_od);
  *out_n = 0;
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
    return 1;
  }
  if (recv_len < FS_REPLY_HEADER_SIZE) {
    errno = EIO;
    return 1;
  }
  if (ERROR_SUCCESS != g_reply.status) {
    errno = error_to_errno(g_reply.status);
    return 1;
  }
  size_t n = g_reply.length;
  n = n > count ? count : n;
  n = n > FS_DATA_MAX ? FS_DATA_MAX : n;
  memcpy(buf, g_reply.data, n);
  *out_n = n;
  return 1;
}

int read_async(int fd, size_t count, int *out_reply_od) {
  return pread_async(fd, count, FS_OFFSET_CURSOR, out_reply_od);
}

err_t read_result_status(int reply_od, void *buf, size_t count, size_t *out_n) {
  return pread_result_status(reply_od, buf, count, out_n);
}

ssize_t read_result(int reply_od, void *buf, size_t count) {
  size_t n;
  err_t status = read_result_status(reply_od, buf, count, &n);
  // POSIX read() reports EOF as 0, not -1.
  if (ERROR_IPC_CHANNEL_CLOSED == status) {
    return 0;
  }
  if (ERROR_SUCCESS != status) {
    errno = error_to_errno(status);
    return -1;
  }
  return (ssize_t)n;
}

err_t fs_attach_async(int connection, int shm, size_t length,
                      int *out_reply_od) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_ATTACH;
  g_req.arg = length;
  return send_request_status_ex(connection, &g_req, out_reply_od, shm);
}

err_t fs_attach_result(int reply_od, u64 *out_buffer) {
  TRY(recv_reply(reply_od, &g_reply, NULL));
  *out_buffer = g_reply.handle;
  return ERROR_SUCCESS;
}

err_t fs_attach_once(int connection, int shm, size_t length, u64 *out_buffer) {
  int reply_od;
  TRY(fs_attach_async(connection, shm, length, &reply_od));
  return fs_attach_result(reply_od, out_buffer);
}

err_t fs_watch(const char *path, int *out_od) {
  char absolute[PATH_MAX];
  int conn_fd;
  const char *remainder;
  if (0 != path_resolve_for_fs(path, absolute, sizeof(absolute), &conn_fd,
                               &remainder)) {
    return ENAMETOOLONG == errno ? ERROR_INVALID_ARGUMENT : ERROR_NO_FILE;
  }
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_WATCH;
  strlcpy(g_req.path, remainder, sizeof(g_req.path));
  int reply_od;
  // The reply channel, made on our allocator, is the watch's from here on.
  TRY(send_request_status_ex(conn_fd, &g_req, &reply_od, -1));
  err_t e;
  if (ERROR_SUCCESS !=
      (e = recv_reply_with_timeout(reply_od, &g_reply, NULL))) {
    goto err_fs_watch;
  }
  if (ERROR_SUCCESS != g_reply.status) {
    e = g_reply.status;
    goto err_fs_watch;
  }
  *out_od = reply_od;
  return ERROR_SUCCESS;
err_fs_watch:
  sa_close(reply_od);
  return e;
}

err_t fs_get_buf_once(int connection, int allocator, size_t length,
                      u64 *out_buffer, int *out_od) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_GET_BUF;
  g_req.arg = length;
  int reply_od;
  TRY(send_request_status_ex(connection, &g_req, &reply_od, allocator));
  int od = -1;
  TRY(recv_reply(reply_od, &g_reply, &od));
  if (-1 == od) {
    return ERROR_GENERIC_TODO;
  }
  *out_buffer = g_reply.handle;
  *out_od = od;
  return ERROR_SUCCESS;
}

err_t fs_detach_async(int connection, u64 buffer, int *out_reply_od) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_DETACH;
  g_req.handle = buffer;
  return send_request_status_ex(connection, &g_req, out_reply_od, -1);
}

err_t fs_detach_once(int connection, u64 buffer) {
  int reply_od;
  TRY(fs_detach_async(connection, buffer, &reply_od));
  return recv_reply(reply_od, &g_reply, NULL);
}

static void buffer_request_fill(int op, u64 buffer, size_t buffer_offset,
                                size_t count, size_t offset) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = op;
  g_req.handle = buffer;
  g_req.arg = count;
  g_req.offset = offset;
  g_req.buffer_offset = buffer_offset;
}

static err_t buffer_request(int connection, int op, u64 buffer,
                            size_t buffer_offset, size_t count, size_t offset,
                            int *out_reply_od) {
  buffer_request_fill(op, buffer, buffer_offset, count, offset);
  return send_request_status_ex(connection, &g_req, out_reply_od, -1);
}

err_t fs_read_buf_async(int connection, u64 buffer, size_t buffer_offset,
                        size_t count, size_t offset, int *out_reply_od) {
  return buffer_request(connection, FS_OP_READ_BUF, buffer, buffer_offset,
                        count, offset, out_reply_od);
}

err_t fs_write_buf_async(int connection, u64 buffer, size_t buffer_offset,
                         size_t count, size_t offset, int *out_reply_od) {
  return buffer_request(connection, FS_OP_WRITE_BUF, buffer, buffer_offset,
                        count, offset, out_reply_od);
}

static err_t bufv_request(int connection, int op, u64 buffer,
                          const struct fs_buf_range *ranges, size_t count,
                          size_t offset, int *out_reply_od) {
  if (0 == count || count > FS_BUFV_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = op;
  g_req.handle = buffer;
  g_req.arg = count;
  g_req.offset = offset;
  memcpy(g_req.ranges, ranges, count * sizeof(ranges[0]));
  return send_request_status_ex(connection, &g_req, out_reply_od, -1);
}

err_t fs_read_bufv_async(int connection, u64 buffer,
                         const struct fs_buf_range *ranges, size_t count,
                         size_t offset, int *out_reply_od) {
  return bufv_request(connection, FS_OP_READ_BUFV, buffer, ranges, count,
                      offset, out_reply_od);
}

err_t fs_write_bufv_async(int connection, u64 buffer,
                          const struct fs_buf_range *ranges, size_t count,
                          size_t offset, int *out_reply_od) {
  return bufv_request(connection, FS_OP_WRITE_BUFV, buffer, ranges, count,
                      offset, out_reply_od);
}

err_t fs_relay_async(int connection, u64 buffer, size_t buffer_offset,
                     size_t buffer_length, size_t count, size_t offset,
                     int sink, u64 sink_buffer, size_t sink_offset,
                     int *out_reply_od) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_RELAY;
  g_req.handle = buffer;
  g_req.arg = count;
  g_req.offset = offset;
  g_req.relay.buffer_offset = buffer_offset;
  g_req.relay.buffer_length = buffer_length;
  g_req.relay.sink_handle = sink_buffer;
  g_req.relay.sink_offset = sink_offset;
  // The channel the sink answers on is ours, so it is charged to us.
  int reader;
  int writer;
  TRY(sa_channel(&reader, &writer));
  int ods[3] = {sink, reader, writer};
  err_t e = sa_ipc_call(connection, &g_req, fs_request_wire_size(&g_req), ods,
                        3, out_reply_od, TIMEOUT_IPC_DEFAULT);
  // The server holds its own copies, or the request never left.
  sa_close(reader);
  sa_close(writer);
  return e;
}

err_t fs_write_buf_send(int connection, int reply_writer, u64 buffer,
                        size_t buffer_offset, size_t count, size_t offset) {
  buffer_request_fill(FS_OP_WRITE_BUF, buffer, buffer_offset, count, offset);
  return sa_ipc_send(connection, &g_req, fs_request_wire_size(&g_req),
                     &reply_writer, 1, NULL, 0);
}

err_t fs_buf_result_on(int reply_reader, size_t *out_n) {
  TRY(recv_reply_with_timeout(reply_reader, &g_reply, NULL));
  if (ERROR_SUCCESS != g_reply.status) {
    return g_reply.status;
  }
  *out_n = g_reply.length;
  return ERROR_SUCCESS;
}

err_t fs_buf_result(int reply_od, size_t *out_n) {
  err_t e = recv_reply(reply_od, &g_reply, NULL);
  if (ERROR_PARTIAL_PROGRESS == e) {
    *out_n = g_reply.length;
    return e;
  }
  if (ERROR_SUCCESS != e) {
    return e;
  }
  *out_n = g_reply.length;
  return ERROR_SUCCESS;
}

int pwrite_async(int fd, const void *buf, size_t count, size_t offset,
                 int *out_reply_od) {
  if (count > FS_DATA_MAX) {
    count = FS_DATA_MAX;
  }

  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_WRITE;
  g_req.arg = count;
  g_req.offset = offset;
  memcpy(g_req.data, buf, count);

  return send_request(fd, &g_req, out_reply_od);
}

err_t pwrite_result_status(int reply_od, size_t *out_n) {
  err_t status = recv_reply(reply_od, &g_reply, NULL);
  if (ERROR_SUCCESS != status) {
    return status;
  }
  *out_n = g_reply.length;
  return ERROR_SUCCESS;
}

ssize_t pwrite_result(int reply_od) {
  size_t n;
  err_t status = pwrite_result_status(reply_od, &n);
  if (ERROR_SUCCESS != status) {
    errno = error_to_errno(status);
    return -1;
  }
  return (ssize_t)n;
}

int write_async(int fd, const void *buf, size_t count, int *out_reply_od) {
  return pwrite_async(fd, buf, count, FS_OFFSET_CURSOR, out_reply_od);
}

err_t write_result_status(int reply_od, size_t *out_n) {
  return pwrite_result_status(reply_od, out_n);
}

ssize_t write_result(int reply_od) {
  size_t n;
  err_t status = write_result_status(reply_od, &n);
  if (ERROR_SUCCESS != status) {
    errno = error_to_errno(status);
    return -1;
  }
  return (ssize_t)n;
}

static err_t reply_waits_for_room(int fd, u64 reply_len, bool *out_waits) {
  *out_waits = false;
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_SUCCESS;
  }
  if (ERROR_BACKEND_QUEUE_FULL != g_reply.status) {
    return ERROR_SUCCESS;
  }
  int flags;
  TRY((err_t)syscall(SYS_IPC_CONTROL, fd, IPC_CONTROL_GETFL, (u64)&flags, 0,
                     0));
  *out_waits = 0 == (flags & O_NONBLOCK);
  return ERROR_SUCCESS;
}

// Sends g_req and receives into g_reply, waiting up to `timeout` for it.
static err_t fs_call(int fd, u64 timeout, u64 *out_reply_len) {
  int reply_reader;
  err_t err;
  for (;;) {
    TRY(sa_ipc_call(fd, &g_req, fs_request_wire_size(&g_req), NULL, 0,
                    &reply_reader, TIMEOUT_IPC_DEFAULT));

    err = sa_ipc_recv(reply_reader, &g_reply, sizeof(g_reply), out_reply_len,
                      NULL, 0, NULL, timeout);
    if (ERROR_SUCCESS != err) {
      goto err_fs_call;
    }
    bool waits;
    err = reply_waits_for_room(fd, *out_reply_len, &waits);
    if (ERROR_SUCCESS != err) {
      goto err_fs_call;
    }
    if (!waits) {
      close(reply_reader);
      return ERROR_SUCCESS;
    }
    // The next message, or the channel closing, says to send g_req again.
    u64 length;
    err = sa_ipc_recv(reply_reader, &g_reply, sizeof(g_reply), &length, NULL, 0,
                      NULL, TIMEOUT_IPC_FOREVER);
    if (ERROR_IPC_CHANNEL_CLOSED == err) {
      err = ERROR_SUCCESS;
    }
    if (ERROR_SUCCESS != err) {
      goto err_fs_call;
    }
    close(reply_reader);
  }
err_fs_call:
  close(reply_reader);
  return err;
}

static err_t fs_write_once_impl(int fd, const void *buf, size_t count,
                                size_t offset, size_t *out_written) {
  if (count > FS_DATA_MAX) {
    count = FS_DATA_MAX;
  }

  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_WRITE;
  g_req.arg = count;
  g_req.offset = offset;
  memcpy(g_req.data, buf, count);

  u64 reply_len;
  TRY(fs_call(fd, TIMEOUT_IPC_FOREVER, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  TRY(g_reply.status);

  *out_written = g_reply.length;
  return ERROR_SUCCESS;
}

static err_t fs_read_once_impl(int fd, void *buf, size_t count, size_t offset,
                               size_t *out_read) {
  if (count > FS_DATA_MAX) {
    count = FS_DATA_MAX;
  }

  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_READ;
  g_req.arg = count;
  g_req.offset = offset;

  u64 reply_len;
  TRY(fs_call(fd, TIMEOUT_IPC_FOREVER, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  TRY(g_reply.status);

  size_t n = g_reply.length;
  if (n > count) {
    n = count;
  }
  if (n > FS_DATA_MAX) {
    n = FS_DATA_MAX;
  }
  memcpy(buf, g_reply.data, n);
  *out_read = n;
  return ERROR_SUCCESS;
}

err_t fs_write_once(int fd, const void *buf, size_t count, size_t offset,
                    size_t *out_written) {
  u64 t0 = rdtsc_cycles();
  err_t result = fs_write_once_impl(fd, buf, count, offset, out_written);
  perf_record(&fs_write_once_perf, rdtsc_cycles() - t0);
  return result;
}

err_t fs_read_once(int fd, void *buf, size_t count, size_t offset,
                   size_t *out_read) {
  u64 t0 = rdtsc_cycles();
  err_t result = fs_read_once_impl(fd, buf, count, offset, out_read);
  perf_record(&fs_read_once_perf, rdtsc_cycles() - t0);
  return result;
}

static err_t buffer_once(int connection, int op, u64 buffer,
                         size_t buffer_offset, size_t count, size_t offset,
                         size_t *out_n) {
  buffer_request_fill(op, buffer, buffer_offset, count, offset);
  u64 reply_len;
  TRY(fs_call(connection, TIMEOUT_IPC_FOREVER, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  TRY(g_reply.status);
  // More than was asked for: nothing this server says can be relied on.
  if (g_reply.length > count) {
    return ERROR_GENERIC_TODO;
  }
  *out_n = g_reply.length;
  return ERROR_SUCCESS;
}

err_t fs_read_buf_once(int connection, u64 buffer, size_t buffer_offset,
                       size_t count, size_t offset, size_t *out_n) {
  return buffer_once(connection, FS_OP_READ_BUF, buffer, buffer_offset, count,
                     offset, out_n);
}

err_t fs_write_buf_once(int connection, u64 buffer, size_t buffer_offset,
                        size_t count, size_t offset, size_t *out_n) {
  return buffer_once(connection, FS_OP_WRITE_BUF, buffer, buffer_offset, count,
                     offset, out_n);
}

err_t fs_control_once(int fd, const void *in, size_t in_len, void *out,
                      size_t out_max, size_t *out_len) {
  if (in_len > FS_DATA_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }

  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_CTL;
  g_req.arg = in_len;
  if (in_len) {
    memcpy(g_req.data, in, in_len);
  }

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  TRY(g_reply.status);

  size_t n = g_reply.length;
  if (n > out_max) {
    n = out_max;
  }
  if (n && out) {
    memcpy(out, g_reply.data, n);
  }
  if (out_len) {
    *out_len = n;
  }
  return ERROR_SUCCESS;
}

static void control_request(const void *in, size_t in_len) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_CTL;
  g_req.arg = in_len;
  if (in_len) {
    memcpy(g_req.data, in, in_len);
  }
}

// Unpacks g_reply; takes `attached`.
static err_t control_answer(err_t err, int attached, void *out, size_t out_max,
                            size_t *out_len, int *out_fd) {
  if (ERROR_SUCCESS == err) {
    err = g_reply.status;
  }
  if (ERROR_SUCCESS != err) {
    sa_close(attached);
    return err;
  }

  size_t n = g_reply.length;
  if (n > out_max) {
    n = out_max;
  }
  if (n > FS_DATA_MAX) {
    n = FS_DATA_MAX;
  }
  if (n && out) {
    memcpy(out, g_reply.data, n);
  }
  ASSIGN_PTR(out_len, n);
  *out_fd = attached;
  return ERROR_SUCCESS;
}

static err_t control_call(int fd, const void *in, size_t in_len, void *out,
                          size_t out_max, size_t *out_len, int *out_fd,
                          u64 timeout) {
  *out_fd = -1;
  if (in_len > FS_DATA_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  control_request(in, in_len);

  int reply_reader;
  TRY(sa_ipc_call(fd, &g_req, fs_request_wire_size(&g_req), NULL, 0,
                  &reply_reader, TIMEOUT_IPC_DEFAULT));

  int attached = -1;
  err_t err = recv_reply_within(reply_reader, &g_reply, &attached, timeout);
  close(reply_reader);
  return control_answer(err, attached, out, out_max, out_len, out_fd);
}

err_t fs_control_once_with_fd(int fd, const void *in, size_t in_len, void *out,
                              size_t out_max, size_t *out_len, int *out_fd) {
  return control_call(fd, in, in_len, out, out_max, out_len, out_fd,
                      FS_REPLY_TIMEOUT_MS);
}

err_t fs_control_parked(int fd, const void *in, size_t in_len, void *out,
                        size_t out_max, size_t *out_len, int *out_fd,
                        u64 timeout) {
  return control_call(fd, in, in_len, out, out_max, out_len, out_fd, timeout);
}

err_t fs_control_async(int fd, const void *in, size_t in_len,
                       int *out_reply_od) {
  if (in_len > FS_DATA_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  control_request(in, in_len);
  return send_request_status_ex(fd, &g_req, out_reply_od, -1);
}

err_t fs_control_result(int reply_od, void *out, size_t out_max,
                        size_t *out_len, int *out_fd) {
  *out_fd = -1;
  int attached = -1;
  err_t err =
      recv_reply_within(reply_od, &g_reply, &attached, TIMEOUT_IPC_FOREVER);
  close(reply_od);
  return control_answer(err, attached, out, out_max, out_len, out_fd);
}

err_t fs_setfl_once(int fd, int flags) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_SETFL;
  g_req.arg = (u64)(flags & O_NONBLOCK);

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  return g_reply.status;
}

err_t fs_getdents_once(int fd, u64 cookie, void *buf, size_t size,
                       size_t *out_len) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_GETDENT;
  g_req.arg = size;
  g_req.offset = cookie;

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  TRY(g_reply.status);
  size_t n = g_reply.length;
  if (n > reply_len - FS_REPLY_HEADER_SIZE) {
    n = reply_len - FS_REPLY_HEADER_SIZE;
  }
  if (n > size) {
    n = size;
  }
  memcpy(buf, g_reply.data, n);
  *out_len = n;
  return ERROR_SUCCESS;
}

err_t fs_getdent_once(int fd, u64 cookie, struct dirent *out) {
  _Static_assert(sizeof(struct dirent) >= FS_DIRENT_SIZE(255),
                 "one record of the longest name fits");
  size_t n;
  return fs_getdents_once(fd, cookie, out, sizeof(*out), &n);
}

static err_t fs_path_op_once(int fd, int op, const char *path, u64 arg) {
  if (strlen(path) >= FS_PATH_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = op;
  g_req.arg = arg;
  strlcpy(g_req.path, path, FS_PATH_MAX);

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  return g_reply.status;
}

err_t fs_mkdir_once(int fd, const char *path, int mode) {
  return fs_path_op_once(fd, FS_OP_MKDIR, path, (u64)mode);
}

err_t fs_unlink_once(int fd, const char *path) {
  return fs_path_op_once(fd, FS_OP_UNLINK, path, 0);
}

err_t fs_rmdir_once(int fd, const char *path) {
  return fs_path_op_once(fd, FS_OP_RMDIR, path, 0);
}

err_t fs_rename_once(int fd, const char *from, const char *to) {
  if (strlen(from) >= FS_PATH_MAX || strlen(to) >= FS_PATH_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE + FS_PATH_MAX);
  g_req.op = FS_OP_RENAME;
  strlcpy(g_req.path, from, FS_PATH_MAX);
  strlcpy((char *)g_req.data + FS_PATH_MAX, to, FS_PATH_MAX);

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  return g_reply.status;
}

err_t fs_truncate_once(int fd, u64 length) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_TRUNCATE;
  g_req.offset = length;

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  return g_reply.status;
}

err_t fs_chmod_once(int fd, int mode) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_CHMOD;
  g_req.arg = (u64)mode;

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  return g_reply.status;
}

err_t fs_sync_once(int fd) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_SYNC;

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  return g_reply.status;
}

err_t fs_stat_async(int fd, int *out_reply_od) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_STAT;
  return send_request_status_ex(fd, &g_req, out_reply_od, -1);
}

err_t fs_stat_result(int reply_od, struct stat *out) {
  TRY(recv_reply(reply_od, &g_reply, NULL));
  size_t n = g_reply.length;
  if (n > sizeof(*out)) {
    n = sizeof(*out);
  }
  memcpy(out, g_reply.data, n);
  return ERROR_SUCCESS;
}

err_t fs_stat_once(int fd, struct stat *out) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_STAT;

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  TRY(g_reply.status);

  size_t n = g_reply.length;
  if (n > sizeof(*out)) {
    n = sizeof(*out);
  }
  memcpy(out, g_reply.data, n);
  return ERROR_SUCCESS;
}

err_t fs_seek_once(int fd, i64 offset, int whence, u64 *out_position) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_SEEK;
  g_req.arg = (u64)whence;
  g_req.offset = (u64)offset;

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  TRY(g_reply.status);
  *out_position = g_reply.length;
  return ERROR_SUCCESS;
}
