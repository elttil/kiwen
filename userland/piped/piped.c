// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <mount_table.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fsproto.h>
#include <sys/ipc_control.h>
#include <sys/mman.h>
#include <sys/pipeproto.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"

#define LOG(fmt, ...) logmsg("piped", fmt, ##__VA_ARGS__)

enum {
  PIPE_END_READ = 1,
  PIPE_END_WRITE = 2,
};

#define PIPE_MAPPING_SIZE (PIPE_BUFFER_SIZE + PIPE_PARKED_WRITE_SIZE)
#define PIPE_PARKED_READS 8

_Static_assert(FS_DATA_MAX <= PIPE_PARKED_WRITE_SIZE,
               "a parked write is copied whole");

struct parked_read {
  u64 request_id;
  int reply;
  size_t count;
};

// A connection is held only while its next request could not be parked.
struct pipe {
  int allocator;
  // PIPE_BUFFER_SIZE of ring, then the parked write's bytes.
  u8 *ring;
  size_t head;
  size_t length;

  // Our ends of the two connections, -1 once closed.
  int reader;
  int writer;

  struct parked_read reads[PIPE_PARKED_READS];
  size_t reads_head;
  size_t reads_count;

  bool write_parked;
  u64 write_request_id;
  int write_reply;
  size_t write_count;
};

static u64 live_pipes = 0;

static struct fs_reply g_reply;

static void ring_peek(const struct pipe *p, u8 *out, size_t n) {
  size_t first = PIPE_BUFFER_SIZE - p->head;
  if (first > n) {
    first = n;
  }
  memcpy(out, p->ring + p->head, first);
  memcpy(out + first, p->ring, n - first);
}

static void ring_drop(struct pipe *p, size_t n) {
  p->head = (p->head + n) % PIPE_BUFFER_SIZE;
  p->length -= n;
  if (0 == p->length) {
    p->head = 0;
  }
}

static void ring_put(struct pipe *p, const u8 *in, size_t n) {
  size_t tail = (p->head + p->length) % PIPE_BUFFER_SIZE;
  size_t first = PIPE_BUFFER_SIZE - tail;
  if (first > n) {
    first = n;
  }
  memcpy(p->ring + tail, in, first);
  memcpy(p->ring, in + first, n - first);
  p->length += n;
}

static size_t pipe_room(const struct pipe *p) {
  return PIPE_BUFFER_SIZE - p->length;
}

static u8 *parked_write_bytes(const struct pipe *p) {
  return p->ring + PIPE_BUFFER_SIZE;
}

static bool reply_send(int reply, u64 request_id, err_t status, size_t length,
                       size_t data_length) {
  g_reply.request_id = request_id;
  g_reply.status = status;
  g_reply.length = length;
  err_t e = sa_ipc_send(reply, &g_reply, FS_REPLY_HEADER_SIZE + data_length,
                        NULL, 0, NULL, 0);
  close(reply);
  return ERROR_SUCCESS == e;
}

// The oldest parked read gets what is buffered, or EOF.
static void read_answer(struct pipe *p) {
  struct parked_read r = p->reads[p->reads_head];
  p->reads_head = (p->reads_head + 1) % PIPE_PARKED_READS;
  p->reads_count--;
  size_t n = (r.count < p->length) ? r.count : p->length;
  if (n > FS_DATA_MAX) {
    n = FS_DATA_MAX;
  }
  ring_peek(p, g_reply.data, n);
  err_t status = (n > 0) ? ERROR_SUCCESS : ERROR_IPC_CHANNEL_CLOSED;
  // A reader that gave up has closed its reply channel; the bytes stay for
  // the next read.
  if (reply_send(r.reply, r.request_id, status, n, n)) {
    ring_drop(p, n);
  }
}

// The bytes go in only if the writer is still there to be told they did.
static void write_answer(struct pipe *p, err_t status) {
  p->write_parked = false;
  size_t n = (ERROR_SUCCESS == status) ? p->write_count : 0;
  if (reply_send(p->write_reply, p->write_request_id, status, n, 0) && n > 0) {
    ring_put(p, parked_write_bytes(p), n);
  }
  p->write_reply = -1;
}

// Completes whatever parked requests can now complete, then republishes
// both ends' readiness.
static void pipe_settle(struct pipe *p) {
  for (;;) {
    if (p->reads_count > 0 && (p->length > 0 || -1 == p->writer)) {
      read_answer(p);
    } else if (p->write_parked && -1 == p->reader) {
      write_answer(p, ERROR_IPC_CHANNEL_CLOSED);
    } else if (p->write_parked && pipe_room(p) >= p->write_count) {
      write_answer(p, ERROR_SUCCESS);
    } else {
      break;
    }
  }

  if (-1 != p->reader) {
    fs_server_hold_client(p->reader, PIPE_PARKED_READS == p->reads_count);
    u32 ready = 0;
    if (p->length > 0 || -1 == p->writer) {
      ready |= FS_POLL_IN;
    }
    if (-1 == p->writer) {
      ready |= FS_POLL_HUP;
    }
    fs_server_set_ready(p->reader, ready);
  }
  if (-1 != p->writer) {
    fs_server_hold_client(p->writer, p->write_parked);
    u32 ready = 0;
    if (-1 == p->reader) {
      ready = FS_POLL_OUT | FS_POLL_ERR;
    } else if (!p->write_parked && pipe_room(p) >= FS_DATA_MAX) {
      ready = FS_POLL_OUT;
    }
    fs_server_set_ready(p->writer, ready);
  }
}

static void pipe_maybe_free(struct pipe *p) {
  if (-1 != p->reader || -1 != p->writer) {
    return;
  }
  for (size_t i = 0; i < p->reads_count; i++) {
    close(p->reads[(p->reads_head + i) % PIPE_PARKED_READS].reply);
  }
  if (p->write_parked) {
    close(p->write_reply);
  }
  UNUSED(sa_munmap(p->ring, PIPE_MAPPING_SIZE));
  close(p->allocator);
  free(p);
  live_pipes--;
}

static struct pipe *current_pipe(int *out_end) {
  return fs_server_current_ctx(out_end);
}

static err_t piped_read(int connection, void *buf, size_t count,
                        size_t offset, size_t *out_len, u64 request_id,
                        int reply) {
  (void)connection;
  (void)offset;
  int end;
  struct pipe *p = current_pipe(&end);
  if (!p || PIPE_END_READ != end) {
    return ERROR_OD_HAS_NO_READ;
  }
  if (0 == p->reads_count && p->length > 0) {
    size_t n = (count < p->length) ? count : p->length;
    ring_peek(p, buf, n);
    ring_drop(p, n);
    *out_len = n;
    pipe_settle(p);
    return ERROR_SUCCESS;
  }
  if (0 == p->reads_count && -1 == p->writer) {
    return ERROR_IPC_CHANNEL_CLOSED;
  }
  if (0 == count) {
    *out_len = 0;
    return ERROR_SUCCESS;
  }
  if (fs_server_current_oflags() & O_NONBLOCK) {
    reply_send(reply, request_id, ERROR_READ_WOULD_BLOCK, 0, 0);
    return ERROR_READ_WOULD_BLOCK;
  }
  if (PIPE_PARKED_READS == p->reads_count) {
    return ERROR_EXHAUSTED;
  }
  size_t slot = (p->reads_head + p->reads_count) % PIPE_PARKED_READS;
  p->reads[slot].request_id = request_id;
  p->reads[slot].reply = reply;
  p->reads[slot].count = count;
  p->reads_count++;
  pipe_settle(p);
  return ERROR_READ_WOULD_BLOCK;
}

static err_t piped_write(int connection, const void *buf, size_t count,
                         size_t offset, size_t *out_len, u64 request_id,
                         int reply) {
  (void)connection;
  (void)offset;
  int end;
  struct pipe *p = current_pipe(&end);
  if (!p || PIPE_END_WRITE != end) {
    return ERROR_OD_HAS_NO_WRITE;
  }
  if (-1 == p->reader) {
    return ERROR_IPC_CHANNEL_CLOSED;
  }
  if (count > PIPE_PARKED_WRITE_SIZE) {
    count = PIPE_PARKED_WRITE_SIZE;
  }
  if (!p->write_parked && pipe_room(p) >= count) {
    ring_put(p, buf, count);
    *out_len = count;
    pipe_settle(p);
    return ERROR_SUCCESS;
  }
  // All or nothing, so writes from several writers never interleave.
  if (fs_server_current_oflags() & O_NONBLOCK) {
    reply_send(reply, request_id, ERROR_WRITE_WOULD_BLOCK, 0, 0);
    return ERROR_WRITE_WOULD_BLOCK;
  }
  if (p->write_parked) {
    return ERROR_EXHAUSTED;
  }
  memcpy(parked_write_bytes(p), buf, count);
  p->write_parked = true;
  p->write_request_id = request_id;
  p->write_reply = reply;
  p->write_count = count;
  pipe_settle(p);
  return ERROR_WRITE_WOULD_BLOCK;
}

static void piped_close(int connection) {
  int end;
  struct pipe *p = current_pipe(&end);
  close(connection);
  if (!p) {
    return;
  }
  if (PIPE_END_READ == end) {
    p->reader = -1;
    p->head = 0;
    p->length = 0;
    for (; p->reads_count > 0; p->reads_count--) {
      close(p->reads[p->reads_head].reply);
      p->reads_head = (p->reads_head + 1) % PIPE_PARKED_READS;
    }
  } else {
    p->writer = -1;
  }
  pipe_settle(p);
  pipe_maybe_free(p);
}

static err_t piped_stat(int connection, struct stat *out) {
  (void)connection;
  int end;
  struct pipe *p = current_pipe(&end);
  memset(out, 0, sizeof(*out));
  out->st_mode = S_IFIFO | ((PIPE_END_READ == end) ? S_IRUSR : S_IWUSR);
  out->st_size = p ? (off_t)p->length : 0;
  return ERROR_SUCCESS;
}

static const struct fs_server_ops piped_ops = {
    .read = piped_read,
    .write = piped_write,
    .close = piped_close,
    .stat = piped_stat,
};

// A stale kpoll event must not park the whole server in a receive.
static err_t make_nonblocking(int od) {
  if (-1 == ipc_control(od, IPC_CONTROL_SETFL, O_NONBLOCK)) {
    return ERROR_GENERIC_TODO;
  }
  return ERROR_SUCCESS;
}

// Takes `allocator` whatever it returns.
static err_t pipe_create(int allocator, int ends[2]) {
  struct pipe *p = calloc(1, sizeof(*p));
  if (!p) {
    close(allocator);
    return ERROR_NO_MEMORY;
  }
  p->allocator = allocator;
  p->reader = -1;
  p->writer = -1;
  p->write_reply = -1;
  int read_client = -1;
  int write_client = -1;
  bool reader_served = false;
  bool writer_served = false;
  err_t e;

  int shm;
  if (ERROR_SUCCESS !=
      (e = sa_shm_create_from(allocator, PIPE_MAPPING_SIZE, &shm))) {
    goto fail;
  }
  void *ring;
  e = sa_mmap_from(allocator, NULL, PIPE_MAPPING_SIZE, PROT_READ | PROT_WRITE,
                   MAP_SHARED, shm, 0, &ring);
  close(shm);
  if (ERROR_SUCCESS != e) {
    goto fail;
  }
  p->ring = ring;

  if (ERROR_SUCCESS !=
      (e = sa_channel_from(allocator, &p->reader, &read_client))) {
    goto fail;
  }
  if (ERROR_SUCCESS !=
      (e = sa_channel_from(allocator, &p->writer, &write_client))) {
    goto fail;
  }
  if (ERROR_SUCCESS != (e = make_nonblocking(p->reader)) ||
      ERROR_SUCCESS != (e = make_nonblocking(p->writer))) {
    goto fail;
  }
  reader_served = fs_server_add_client_ctx(p->reader, O_RDONLY, p, PIPE_END_READ);
  writer_served =
      fs_server_add_client_ctx(p->writer, O_WRONLY, p, PIPE_END_WRITE);
  if (!reader_served || !writer_served) {
    LOG("could not serve a new pipe's ends\n");
    e = ERROR_EXHAUSTED;
    goto fail;
  }
  pipe_settle(p);

  live_pipes++;
  ends[0] = read_client;
  ends[1] = write_client;
  return ERROR_SUCCESS;

fail:
  if (reader_served) {
    fs_server_remove_client(p->reader);
  }
  if (writer_served) {
    fs_server_remove_client(p->writer);
  }
  if (-1 != read_client) {
    close(read_client);
  }
  if (-1 != write_client) {
    close(write_client);
  }
  if (-1 != p->reader) {
    close(p->reader);
  }
  if (-1 != p->writer) {
    close(p->writer);
  }
  if (p->ring) {
    UNUSED(sa_munmap(p->ring, PIPE_MAPPING_SIZE));
  }
  close(allocator);
  free(p);
  return e;
}


static void handle_request(const void *buf, u64 length, const int *ods,
                           u64 count) {
  int reply = (count > 0) ? ods[0] : -1;
  int allocator = (count > 1) ? ods[1] : -1;
  if (-1 == reply) {
    return;
  }

  const struct pipe_request *req = buf;
  struct pipe_reply answer = {.status = ERROR_INVALID_ARGUMENT};
  int ends[2] = {-1, -1};
  if (length < sizeof(*req) || PIPE_OP_CREATE != req->op) {
    if (-1 != allocator) {
      close(allocator);
    }
  } else if (-1 == allocator) {
    answer.status = ERROR_NO_ALLOCATOR;
  } else {
    answer.status = pipe_create(allocator, ends);
  }

  bool created = ERROR_SUCCESS == answer.status;
  err_t e = sa_ipc_send(reply, &answer, sizeof(answer), ends, created ? 2 : 0,
                        NULL, 0);
  close(reply);
  if (ERROR_SUCCESS != e) {
    LOG("could not answer a create: %s (%d)\n", error_name(e), e);
  }
  if (!created) {
    LOG("create failed: %s (%d)\n", error_name(answer.status), answer.status);
    return;
  }
  // Ours go; if the reply did not arrive, so do the pipe's ends and it frees.
  close(ends[0]);
  close(ends[1]);
}

static void on_endpoint(int endpoint) {
  // The largest message a channel carries, so no request is ever refused
  // and left at the head of the queue.
  static u8 buf[32 * 1024];
  for (;;) {
    u64 length = 0;
    u64 count = 0;
    int ods[2] = {-1, -1};
    err_t e = sa_ipc_recv(endpoint, buf, sizeof(buf), &length, ods, 2, &count,
                          0);
    if (ERROR_READ_WOULD_BLOCK == e) {
      break;
    }
    if (ERROR_SUCCESS != e) {
      LOG("endpoint receive failed: %s (%d)\n", error_name(e), e);
      break;
    }
    handle_request(buf, length, ods, count);
  }
  if (!fs_server_watch_od(endpoint, on_endpoint)) {
    LOG("could not re-arm the endpoint, exiting\n");
    exit(1);
  }
}

int main(int argc, char **argv) {
  if (argc < 2) {
    LOG("usage: piped <serve-path>\n");
    return 1;
  }
  int endpoint;
  if (-1 == mount_table_resolve(argv[1], &endpoint, NULL)) {
    LOG("'%s' not in our mount table\n", argv[1]);
    return 1;
  }

  err_t e;
  if (ERROR_SUCCESS != (e = make_nonblocking(endpoint))) {
    LOG("could not make the endpoint non-blocking\n");
    return 1;
  }
  fs_server_set_offsets(FS_SERVER_OFFSETS_STREAM);
  if (!fs_server_init(NULL, 0, &piped_ops) ||
      !fs_server_watch_od(endpoint, on_endpoint)) {
    LOG("could not start serving\n");
    return 1;
  }
  mount_table_remove(argv[1]);
  LOG("serving '%s'\n", argv[1]);

  for (;;) {
    fs_server_wait(-1);
    fs_server_dispatch();
  }
}
