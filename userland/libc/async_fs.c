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

// A request holds its slot from submission until its *_result() call.
#define PENDING_MAX_ENTRIES 1024

struct pending_entry {
  bool in_use;
  u64 request_id;
  int reply_fd; // private one-shot reply channel, not the connection

  // An open's own end of the connection it offered, or -1.
  int kept_writer;
};

static struct pending_entry pending[PENDING_MAX_ENTRIES];
static volatile int pending_lock;
static u64 next_request_id = 1;

static u64 new_request_id(void) {
  return __atomic_fetch_add(&next_request_id, 1, __ATOMIC_RELAXED);
}

void __async_fs_fork_lock(void) {
  __lock(&pending_lock);
}

void __async_fs_fork_unlock(void) {
  __unlock(&pending_lock);
}

static bool pending_remember(u64 request_id, int reply_fd, int kept_writer) {
  bool remembered = false;
  __lock(&pending_lock);
  for (int i = 0; i < PENDING_MAX_ENTRIES; i++) {
    if (!pending[i].in_use) {
      pending[i].in_use = true;
      pending[i].request_id = request_id;
      pending[i].reply_fd = reply_fd;
      pending[i].kept_writer = kept_writer;
      remembered = true;
      break;
    }
  }
  __unlock(&pending_lock);
  return remembered;
}

// Taken, not just read, so a request_id is collected at most once. A
// kept writer nobody asks for is closed.
static bool pending_take_ex(u64 request_id, int *out_reply_fd,
                            int *out_kept_writer) {
  int kept_writer = -1;
  bool taken = false;
  __lock(&pending_lock);
  for (int i = 0; i < PENDING_MAX_ENTRIES; i++) {
    if (pending[i].in_use && pending[i].request_id == request_id) {
      *out_reply_fd = pending[i].reply_fd;
      kept_writer = pending[i].kept_writer;
      pending[i].in_use = false;
      taken = true;
      break;
    }
  }
  __unlock(&pending_lock);
  if (out_kept_writer) {
    if (taken) {
      *out_kept_writer = kept_writer;
    }
  } else if (-1 != kept_writer) {
    close(kept_writer);
  }
  return taken;
}

int async_fs_pending_od(u64 request_id) {
  int od = -1;
  __lock(&pending_lock);
  for (int i = 0; i < PENDING_MAX_ENTRIES; i++) {
    if (pending[i].in_use && pending[i].request_id == request_id) {
      od = pending[i].reply_fd;
      break;
    }
  }
  __unlock(&pending_lock);
  return od;
}

static int pending_peek_fd(u64 request_id) {
  int od = async_fs_pending_od(request_id);
  if (-1 == od) {
    errno = EINVAL;
  }
  return od;
}

static bool pending_take(u64 request_id, int *out_reply_fd) {
  return pending_take_ex(request_id, out_reply_fd, NULL);
}

#define FS_REPLY_TIMEOUT_MS 5000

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

static err_t recv_reply_within(int fd, struct fs_reply *reply,
                               int *attached_fd, u64 timeout) {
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
    if (-1 != got_fd) {
      close(got_fd);
    }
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
  case FS_OP_WRITEV_BUF:
  case FS_OP_READV_BUF:
    return FS_REQUEST_HEADER_SIZE +
           (size_t)req->arg * sizeof(struct fs_buf_entry);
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
// it: each request carries a private one-shot reply channel.
// `supplied` (-1 for none) travels after the reply channel and stays the
// caller's to close. `kept_writer` (-1 for none) passes to the pending
// entry on success only.
static err_t send_request_status_ex(int fd, struct fs_request *req,
                                    u64 *out_request_id, int supplied,
                                    int kept_writer) {
  req->request_id = new_request_id();

  int reply_reader;
  TRY(sa_ipc_call(fd, req, fs_request_wire_size(req), &supplied,
                  (-1 == supplied) ? 0 : 1, &reply_reader,
                  TIMEOUT_IPC_DEFAULT));

  if (!pending_remember(req->request_id, reply_reader, kept_writer)) {
    close(reply_reader);
    return ERROR_NO_MEMORY;
  }
  *out_request_id = req->request_id;
  return ERROR_SUCCESS;
}

static int send_request(int fd, struct fs_request *req, u64 *out_request_id) {
  err_t e = send_request_status_ex(fd, req, out_request_id, -1, -1);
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
int open_result_poll(u64 request_id, int *out_fd) {
  int reply_fd = pending_peek_fd(request_id);
  if (-1 == reply_fd) {
    errno = EINVAL;
    return -1;
  }

  // Zero: an empty channel returns ERROR_READ_WOULD_BLOCK instead of parking.
  u64 recv_len = 0, recv_count = 0;
  int recv_fd;
  err_t err = sa_ipc_recv(reply_fd, &g_reply, sizeof(g_reply), &recv_len,
                          &recv_fd, 1, &recv_count, 0);
  if (ERROR_READ_WOULD_BLOCK == err) {
    return 0; // still in flight, pending entry untouched
  }
  int got_fd = (ERROR_SUCCESS == err && recv_count > 0) ? (int)recv_fd : -1;

  // Anything else is final: retire the request whatever the answer.
  int taken_fd;
  int kept = -1;
  if (pending_take_ex(request_id, &taken_fd, &kept)) {
    close(taken_fd);
  }

  *out_fd = -1;
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
  } else if (recv_len < FS_REPLY_HEADER_SIZE ||
             g_reply.request_id != request_id) {
    errno = EIO;
  } else if (ERROR_SUCCESS != g_reply.status) {
    errno = error_to_errno(g_reply.status);
  } else if (-1 == (*out_fd = connection_from_reply(got_fd, &kept))) {
    errno = EIO;
  }
  if (-1 != kept) {
    close(kept);
  }
  if (-1 == *out_fd && -1 != got_fd) {
    close(got_fd);
  }
  return 1;
}

static err_t recv_reply(u64 request_id, struct fs_reply *reply,
                        int *attached_fd) {
  int reply_fd;
  if (!pending_take(request_id, &reply_fd)) {
    return ERROR_INVALID_ARGUMENT;
  }
  err_t err = recv_reply_with_timeout(reply_fd, reply, attached_fd);
  close(reply_fd); // one-shot - discard either way
  if (ERROR_SUCCESS != err) {
    return err;
  }
  sa_assert_check(reply->request_id == request_id);
  return reply->status;
}

static err_t send_open(int fd, const char *path, int flags, int offered_reader,
                       int kept_writer, u64 *out_request_id) {
  if (strlen(path) >= FS_PATH_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  memset(&g_req, 0, sizeof(g_req));
  g_req.op = FS_OP_OPEN;
  g_req.arg = (u64)flags;
  strlcpy(g_req.path, path, sizeof(g_req.path));
  return send_request_status_ex(fd, &g_req, out_request_id, offered_reader, kept_writer);
}

// The connection is created here, on our own allocator, and offered to the
// server; a server that answers with an od of its own makes it unused.
err_t open_async_on_status(int fd, const char *path, int flags,
                           u64 *out_request_id) {
  int reader, writer;
  TRY(request_channel(fd, &reader, &writer));
  err_t e = send_open(fd, path, flags, reader, writer, out_request_id);
  close(reader);
  if (ERROR_SUCCESS != e) {
    close(writer);
  }
  return e;
}

err_t open_async_on_offering(int fd, const char *path, int flags,
                             int connection_reader, u64 *out_request_id) {
  return send_open(fd, path, flags, connection_reader, -1, out_request_id);
}

int open_async_on(int fd, const char *path, int flags, u64 *out_request_id) {
  err_t e = open_async_on_status(fd, path, flags, out_request_id);
  if (ERROR_SUCCESS != e) {
    errno = error_to_errno(e);
    return -1;
  }
  return 0;
}

err_t open_async_status(const char *path, int flags, u64 *out_request_id) {
  char absolute[PATH_MAX];
  int conn_fd;
  const char *remainder;
  if (0 != path_resolve_for_fs(path, absolute, sizeof(absolute), &conn_fd,
                               &remainder)) {
    return ENAMETOOLONG == errno ? ERROR_INVALID_ARGUMENT : ERROR_NO_FILE;
  }
  return open_async_on_status(conn_fd, remainder, flags, out_request_id);
}

int open_async(const char *path, int flags, u64 *out_request_id) {
  char absolute[PATH_MAX];
  int conn_fd;
  const char *remainder;
  if (0 != path_resolve_for_fs(path, absolute, sizeof(absolute), &conn_fd,
                               &remainder)) {
    return -1;
  }
  return open_async_on(conn_fd, remainder, flags, out_request_id);
}

err_t open_result_status(u64 request_id, int *out_fd) {
  int reply_fd;
  int kept = -1;
  if (!pending_take_ex(request_id, &reply_fd, &kept)) {
    return ERROR_INVALID_ARGUMENT;
  }
  int attached_fd = -1;
  err_t status = recv_reply_with_timeout(reply_fd, &g_reply, &attached_fd);
  close(reply_fd);
  if (ERROR_SUCCESS == status) {
    sa_assert_check(g_reply.request_id == request_id);
    status = g_reply.status;
  }
  if (ERROR_SUCCESS == status) {
    *out_fd = connection_from_reply(attached_fd, &kept);
  } else if (-1 != attached_fd) {
    close(attached_fd);
  }
  if (-1 != kept) {
    close(kept);
  }
  return status;
}

int open_result(u64 request_id) {
  int fd;
  err_t status = open_result_status(request_id, &fd);
  if (ERROR_SUCCESS != status) {
    errno = error_to_errno(status);
    return -1;
  }
  return fd;
}

int pread_async(int fd, size_t count, size_t offset, u64 *out_request_id) {
  memset(&g_req, 0, sizeof(g_req));
  g_req.op = FS_OP_READ;
  g_req.arg = count;
  g_req.offset = offset;

  return send_request(fd, &g_req, out_request_id);
}

err_t pread_result_status(u64 request_id, void *buf, size_t count,
                         size_t *out_n) {
  err_t status = recv_reply(request_id, &g_reply, NULL);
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

ssize_t pread_result(u64 request_id, void *buf, size_t count) {
  size_t n;
  err_t status = pread_result_status(request_id, buf, count, &n);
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

int pread_result_poll(u64 request_id, void *buf, size_t count,
                      size_t *out_n) {
  int reply_fd = pending_peek_fd(request_id);
  if (-1 == reply_fd) {
    errno = EINVAL;
    return -1;
  }
  u64 recv_len = 0;
  err_t err = sa_ipc_recv(reply_fd, &g_reply, sizeof(g_reply), &recv_len, NULL,
                          0, NULL, 0);
  if (ERROR_READ_WOULD_BLOCK == err) {
    return 0;
  }
  int taken_fd;
  if (pending_take(request_id, &taken_fd)) {
    close(taken_fd);
  }
  *out_n = 0;
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
    return 1;
  }
  if (recv_len < FS_REPLY_HEADER_SIZE || g_reply.request_id != request_id) {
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

void async_fs_cancel(u64 request_id) {
  int reply_fd;
  if (pending_take(request_id, &reply_fd)) {
    close(reply_fd);
  }
}

int read_async(int fd, size_t count, u64 *out_request_id) {
  return pread_async(fd, count, FS_OFFSET_CURSOR, out_request_id);
}

err_t read_result_status(u64 request_id, void *buf, size_t count,
                        size_t *out_n) {
  return pread_result_status(request_id, buf, count, out_n);
}

ssize_t read_result(u64 request_id, void *buf, size_t count) {
  size_t n;
  err_t status = read_result_status(request_id, buf, count, &n);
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

err_t read_into_async(int fd, int shm, size_t count, size_t offset,
                      u64 *out_request_id) {
  memset(&g_req, 0, sizeof(g_req));
  g_req.op = FS_OP_READ_INTO;
  g_req.arg = count; // 0 = whole file
  g_req.offset = offset;
  return send_request_status_ex(fd, &g_req, out_request_id, shm,
                                -1);
}

err_t read_into_result(u64 request_id, u64 *out_length) {
  err_t status = recv_reply(request_id, &g_reply, NULL);
  if (ERROR_SUCCESS == status) {
    *out_length = g_reply.length;
  }
  return status;
}

err_t fs_attach_async(int connection, int shm, size_t length,
                      u64 *out_request_id) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_ATTACH;
  g_req.arg = length;
  return send_request_status_ex(connection, &g_req, out_request_id, shm, -1);
}

err_t fs_attach_result(u64 request_id, u64 *out_buffer) {
  TRY(recv_reply(request_id, &g_reply, NULL));
  *out_buffer = g_reply.handle;
  return ERROR_SUCCESS;
}

err_t fs_attach_once(int connection, int shm, size_t length,
                     u64 *out_buffer) {
  u64 request_id;
  TRY(fs_attach_async(connection, shm, length, &request_id));
  return fs_attach_result(request_id, out_buffer);
}

err_t fs_get_buf_once(int connection, int allocator, size_t length,
                      u64 *out_buffer, int *out_od) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_GET_BUF;
  g_req.arg = length;
  u64 request_id;
  TRY(send_request_status_ex(connection, &g_req, &request_id, allocator, -1));
  int od = -1;
  TRY(recv_reply(request_id, &g_reply, &od));
  if (-1 == od) {
    return ERROR_GENERIC_TODO;
  }
  *out_buffer = g_reply.handle;
  *out_od = od;
  return ERROR_SUCCESS;
}

err_t fs_detach_async(int connection, u64 buffer, u64 *out_request_id) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = FS_OP_DETACH;
  g_req.handle = buffer;
  return send_request_status_ex(connection, &g_req, out_request_id, -1, -1);
}

err_t fs_detach_once(int connection, u64 buffer) {
  u64 request_id;
  TRY(fs_detach_async(connection, buffer, &request_id));
  return recv_reply(request_id, &g_reply, NULL);
}

static err_t buffer_request(int connection, int op, u64 buffer,
                            size_t buffer_offset, size_t count, size_t offset,
                            u64 *out_request_id) {
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = op;
  g_req.handle = buffer;
  g_req.arg = count;
  g_req.offset = offset;
  g_req.buffer_offset = buffer_offset;
  return send_request_status_ex(connection, &g_req, out_request_id, -1, -1);
}

static err_t buffer_result(u64 request_id, size_t *out_n) {
  TRY(recv_reply(request_id, &g_reply, NULL));
  *out_n = g_reply.length;
  return ERROR_SUCCESS;
}

err_t pread_buf_async(int connection, u64 buffer, size_t buffer_offset,
                      size_t count, size_t offset, u64 *out_request_id) {
  return buffer_request(connection, FS_OP_READ_BUF, buffer, buffer_offset,
                        count, offset, out_request_id);
}

err_t pread_buf_result(u64 request_id, size_t *out_n) {
  return buffer_result(request_id, out_n);
}

err_t pwrite_buf_async(int connection, u64 buffer, size_t buffer_offset,
                       size_t count, size_t offset, u64 *out_request_id) {
  return buffer_request(connection, FS_OP_WRITE_BUF, buffer, buffer_offset,
                        count, offset, out_request_id);
}

static err_t buffer_vector_request(int connection, int op,
                                   const struct fs_buf_entry *entries,
                                   size_t count, size_t offset,
                                   u64 *out_request_id) {
  if (0 == count || count > FS_DATA_MAX / sizeof(*entries)) {
    return ERROR_INVALID_ARGUMENT;
  }
  memset(&g_req, 0, FS_REQUEST_HEADER_SIZE);
  g_req.op = op;
  g_req.arg = count;
  g_req.offset = offset;
  memcpy(g_req.data, entries, count * sizeof(*entries));
  return send_request_status_ex(connection, &g_req, out_request_id, -1, -1);
}

err_t pwritev_buf_async(int connection, const struct fs_buf_entry *entries,
                        size_t count, size_t offset, u64 *out_request_id) {
  return buffer_vector_request(connection, FS_OP_WRITEV_BUF, entries, count,
                               offset, out_request_id);
}

err_t preadv_buf_async(int connection, const struct fs_buf_entry *entries,
                       size_t count, size_t offset, u64 *out_request_id) {
  return buffer_vector_request(connection, FS_OP_READV_BUF, entries, count,
                               offset, out_request_id);
}

err_t preadv_buf_result(u64 request_id, u32 *lengths, size_t max,
                        size_t *out_count) {
  TRY(recv_reply(request_id, &g_reply, NULL));
  size_t count = g_reply.length < max ? g_reply.length : max;
  memcpy(lengths, g_reply.data, count * sizeof(*lengths));
  *out_count = count;
  return ERROR_SUCCESS;
}

err_t pwrite_buf_result(u64 request_id, size_t *out_n) {
  return buffer_result(request_id, out_n);
}

int pwrite_async(int fd, const void *buf, size_t count, size_t offset,
                 u64 *out_request_id) {
  if (count > FS_DATA_MAX) {
    count = FS_DATA_MAX;
  }

  memset(&g_req, 0, sizeof(g_req));
  g_req.op = FS_OP_WRITE;
  g_req.arg = count;
  g_req.offset = offset;
  memcpy(g_req.data, buf, count);

  return send_request(fd, &g_req, out_request_id);
}

err_t pwrite_result_status(u64 request_id, size_t *out_n) {
  err_t status = recv_reply(request_id, &g_reply, NULL);
  if (ERROR_SUCCESS != status) {
    return status;
  }
  *out_n = g_reply.length;
  return ERROR_SUCCESS;
}

ssize_t pwrite_result(u64 request_id) {
  size_t n;
  err_t status = pwrite_result_status(request_id, &n);
  if (ERROR_SUCCESS != status) {
    errno = error_to_errno(status);
    return -1;
  }
  return (ssize_t)n;
}

int write_async(int fd, const void *buf, size_t count, u64 *out_request_id) {
  return pwrite_async(fd, buf, count, FS_OFFSET_CURSOR, out_request_id);
}

err_t write_result_status(u64 request_id, size_t *out_n) {
  return pwrite_result_status(request_id, out_n);
}

ssize_t write_result(u64 request_id) {
  size_t n;
  err_t status = write_result_status(request_id, &n);
  if (ERROR_SUCCESS != status) {
    errno = error_to_errno(status);
    return -1;
  }
  return (ssize_t)n;
}

// Sends g_req and receives into g_reply, waiting up to `timeout` for it.
static err_t fs_call(int fd, u64 timeout, u64 *out_reply_len) {
  int reply_reader;
  TRY(sa_ipc_call(fd, &g_req, fs_request_wire_size(&g_req), NULL, 0,
                  &reply_reader, TIMEOUT_IPC_DEFAULT));

  err_t err = sa_ipc_recv(reply_reader, &g_reply, sizeof(g_reply),
                          out_reply_len, NULL, 0, NULL, timeout);
  close(reply_reader);
  return err;
}

static err_t fs_write_once_impl(int fd, const void *buf, size_t count,
                                size_t offset, size_t *out_written) {
  if (count > FS_DATA_MAX) {
    count = FS_DATA_MAX;
  }

  memset(&g_req, 0, sizeof(g_req));
  g_req.request_id = new_request_id();
  g_req.op = FS_OP_WRITE;
  g_req.arg = count;
  g_req.offset = offset;
  memcpy(g_req.data, buf, count);

  u64 reply_len;
  TRY(fs_call(fd, TIMEOUT_IPC_FOREVER, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  if (g_reply.request_id != g_req.request_id) {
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

  memset(&g_req, 0, sizeof(g_req));
  g_req.request_id = new_request_id();
  g_req.op = FS_OP_READ;
  g_req.arg = count;
  g_req.offset = offset;

  u64 reply_len;
  TRY(fs_call(fd, TIMEOUT_IPC_FOREVER, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  if (g_reply.request_id != g_req.request_id) {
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

err_t fs_control_once(int fd, const void *in, size_t in_len, void *out,
                      size_t out_max, size_t *out_len) {
  if (in_len > FS_DATA_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }

  memset(&g_req, 0, sizeof(g_req));
  g_req.request_id = new_request_id();
  g_req.op = FS_OP_CTL;
  g_req.arg = in_len;
  if (in_len) {
    memcpy(g_req.data, in, in_len);
  }

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE || g_reply.request_id != g_req.request_id) {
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
static err_t control_answer(err_t err, u64 request_id, int attached, void *out,
                            size_t out_max, size_t *out_len, int *out_fd) {
  if (ERROR_SUCCESS == err && g_reply.request_id != request_id) {
    err = ERROR_GENERIC_TODO;
  }
  if (ERROR_SUCCESS == err) {
    err = g_reply.status;
  }
  if (ERROR_SUCCESS != err) {
    if (-1 != attached) {
      close(attached);
    }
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
  g_req.request_id = new_request_id();

  int reply_reader;
  TRY(sa_ipc_call(fd, &g_req, fs_request_wire_size(&g_req), NULL, 0,
                  &reply_reader, TIMEOUT_IPC_DEFAULT));

  int attached = -1;
  err_t err = recv_reply_within(reply_reader, &g_reply, &attached, timeout);
  close(reply_reader);
  return control_answer(err, g_req.request_id, attached, out, out_max, out_len,
                        out_fd);
}

err_t fs_control_once_with_fd(int fd, const void *in, size_t in_len,
                              void *out, size_t out_max, size_t *out_len,
                              int *out_fd) {
  return control_call(fd, in, in_len, out, out_max, out_len, out_fd,
                      FS_REPLY_TIMEOUT_MS);
}

err_t fs_control_parked(int fd, const void *in, size_t in_len, void *out,
                        size_t out_max, size_t *out_len, int *out_fd) {
  return control_call(fd, in, in_len, out, out_max, out_len, out_fd,
                      TIMEOUT_IPC_FOREVER);
}

err_t fs_control_async(int fd, const void *in, size_t in_len,
                       u64 *out_request_id) {
  if (in_len > FS_DATA_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  control_request(in, in_len);
  return send_request_status_ex(fd, &g_req, out_request_id, -1, -1);
}

err_t fs_control_result(u64 request_id, void *out, size_t out_max,
                        size_t *out_len, int *out_fd) {
  *out_fd = -1;
  int reply_fd;
  if (!pending_take(request_id, &reply_fd)) {
    return ERROR_INVALID_ARGUMENT;
  }
  int attached = -1;
  err_t err =
      recv_reply_within(reply_fd, &g_reply, &attached, TIMEOUT_IPC_FOREVER);
  close(reply_fd);
  return control_answer(err, request_id, attached, out, out_max, out_len,
                        out_fd);
}

err_t fs_setfl_once(int fd, int flags) {
  memset(&g_req, 0, sizeof(g_req));
  g_req.request_id = new_request_id();
  g_req.op = FS_OP_SETFL;
  g_req.arg = (u64)(flags & O_NONBLOCK);

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  if (g_reply.request_id != g_req.request_id) {
    return ERROR_GENERIC_TODO;
  }
  return g_reply.status;
}

err_t fs_getdents_once(int fd, u64 cookie, void *buf, size_t size,
                       size_t *out_len) {
  memset(&g_req, 0, sizeof(g_req));
  g_req.request_id = new_request_id();
  g_req.op = FS_OP_GETDENT;
  g_req.arg = size;
  g_req.offset = cookie;

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE ||
      g_reply.request_id != g_req.request_id) {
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
  memset(&g_req, 0, sizeof(g_req));
  g_req.request_id = new_request_id();
  g_req.op = op;
  g_req.arg = arg;
  strlcpy(g_req.path, path, FS_PATH_MAX);

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  if (g_reply.request_id != g_req.request_id) {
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
  memset(&g_req, 0, sizeof(g_req));
  g_req.request_id = new_request_id();
  g_req.op = FS_OP_RENAME;
  strlcpy(g_req.path, from, FS_PATH_MAX);
  strlcpy((char *)g_req.data + FS_PATH_MAX, to, FS_PATH_MAX);

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE ||
      g_reply.request_id != g_req.request_id) {
    return ERROR_GENERIC_TODO;
  }
  return g_reply.status;
}

err_t fs_truncate_once(int fd, u64 length) {
  memset(&g_req, 0, sizeof(g_req));
  g_req.request_id = new_request_id();
  g_req.op = FS_OP_TRUNCATE;
  g_req.offset = length;

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE ||
      g_reply.request_id != g_req.request_id) {
    return ERROR_GENERIC_TODO;
  }
  return g_reply.status;
}

err_t fs_sync_once(int fd) {
  memset(&g_req, 0, sizeof(g_req));
  g_req.request_id = new_request_id();
  g_req.op = FS_OP_SYNC;

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  if (g_reply.request_id != g_req.request_id) {
    return ERROR_GENERIC_TODO;
  }
  return g_reply.status;
}

err_t fs_stat_once(int fd, struct stat *out) {
  memset(&g_req, 0, sizeof(g_req));
  g_req.request_id = new_request_id();
  g_req.op = FS_OP_STAT;

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE) {
    return ERROR_GENERIC_TODO;
  }
  if (g_reply.request_id != g_req.request_id) {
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
  memset(&g_req, 0, sizeof(g_req));
  g_req.request_id = new_request_id();
  g_req.op = FS_OP_SEEK;
  g_req.arg = (u64)whence;
  g_req.offset = (u64)offset;

  u64 reply_len;
  TRY(fs_call(fd, FS_REPLY_TIMEOUT_MS, &reply_len));
  if (reply_len < FS_REPLY_HEADER_SIZE ||
      g_reply.request_id != g_req.request_id) {
    return ERROR_GENERIC_TODO;
  }
  TRY(g_reply.status);
  *out_position = g_reply.length;
  return ERROR_SUCCESS;
}
