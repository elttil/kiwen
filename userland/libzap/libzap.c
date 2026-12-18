// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <error.h>
#include <fcntl.h>
#include <log.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fsproto.h>
#include <sys/kpoll.h>
#include <sys/mman.h>
#include <sys/netproto.h>
#include <sys/uptime.h>
#include <unistd.h>

#include "libzap.h"

#define LOG(fmt, ...) logmsg("libzap", fmt, ##__VA_ARGS__)

static u64 zap_diag_submitted = 0;
static u64 zap_diag_completed = 0;

#define ZAP_OBJECT_TYPE 0x00
#define ZAP_WATCH_OBJECT_TYPE 0x01
// A struct zap_request waiting on its reply_od for the message that says a
// refused write can go again.
#define ZAP_ROOM_OBJECT_TYPE 0x02

#define ZAP_MAX_WATCHES 64
#define ZAP_PENDING_MAX 128

struct zap_watch {
  int fd;
  void (*callback)(int fd, u8 flags, void *user_ctx);
  void *user_ctx;

  // Once set, ->callback must not be called; the struct stays allocated
  // until zap_run() drains ctx->pending_free after the current batch.
  bool is_dead;
  struct zap_watch *pending_free_next;
};

struct zap_ctx {
  int kpoll_od;
  size_t max_events;
  // Reused across kpoll() calls so a persistent watch keeps firing. Never
  // defer a DEL_OD into it: a reused od number loses an unrelated listener.
  struct kevent *events;
  // kpoll() cannot be asked what is registered for an od.
  struct zap_watch *watches[ZAP_MAX_WATCHES];
  // Freed only once every event in the current batch has been dispatched.
  struct zap_watch *pending_free;
  struct kevent pending[ZAP_PENDING_MAX];
  size_t pending_count;
  bool in_dispatch;
};

err_t zap_init(size_t max_events, struct zap_ctx **out_ctx) {
  err_t e;
  int kpoll_od;
  if (ERROR_SUCCESS != (e = sa_kpoll_create(&kpoll_od))) {
    return e;
  }

  struct zap_ctx *ctx = malloc(sizeof(struct zap_ctx));
  if (!ctx) {
    close((int)kpoll_od);
    return ERROR_NO_MEMORY;
  }
  memset(ctx, 0, sizeof(*ctx));

  ctx->events = malloc(sizeof(struct kevent) * max_events);
  if (!ctx->events) {
    close((int)kpoll_od);
    free(ctx);
    return ERROR_NO_MEMORY;
  }
  memset(ctx->events, 0, sizeof(struct kevent) * max_events);

  ctx->kpoll_od = (int)kpoll_od;
  ctx->max_events = max_events;
  *out_ctx = ctx;
  return ERROR_SUCCESS;
}

static void zap_flush_pending(struct zap_ctx *ctx) {
  if (0 == ctx->pending_count) {
    return;
  }
  size_t count = ctx->pending_count;
  ctx->pending_count = 0;
  err_t e = kpoll(ctx->kpoll_od, ctx->pending, count, NULL, 0);
  if (ERROR_SUCCESS == e) {
    return;
  }
  bool was_in_dispatch = ctx->in_dispatch;
  ctx->in_dispatch = false;
  for (size_t i = 0; i < count; i++) {
    if (KEVENT_KERNEL_RETURN == ctx->pending[i].mod) {
      continue;
    }
    struct zap_request *req = ctx->pending[i].object;
    struct zap_request copy = *req;
    free(req);
    // Closing a relay's reply od leaves its region in use.
    sa_assert_check(ZAP_REQUEST_RELAY != copy.type);
    sa_close(copy.reply_od);
    if (ZAP_REQUEST_OPEN == copy.type) {
      sa_close(copy.req.open.connection);
    } else if (ZAP_REQUEST_ATTACH == copy.type) {
      free(copy.req.attach.buffer);
      copy.req.attach.buffer = NULL;
    }
    if (copy.callback) {
      copy.callback(ERROR_NO_MEMORY, &copy);
    }
  }
  ctx->in_dispatch = was_in_dispatch;
}

static err_t zap_submit_as(struct zap_ctx *ctx, int reply, u8 object_type,
                           struct zap_request *request) {
  err_t e;
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = reply;
  // One message per registration, so a one-shot listener needs no DEL_OD.
  ev.mod = KEVENT_ADD_ONESHOT_OD;
  ev.flags = KEVENT_CAN_READ;
  ev.object = request;
  ev.object_type = object_type;
  ev.identifier = (u64)request;
  if (ctx->in_dispatch) {
    ctx->pending[ctx->pending_count++] = ev;
    zap_diag_submitted++;
    if (ZAP_PENDING_MAX == ctx->pending_count) {
      zap_flush_pending(ctx);
    }
    return ERROR_SUCCESS;
  }
  if (ERROR_SUCCESS != (e = kpoll(ctx->kpoll_od, &ev, 1, NULL, 0))) {
    return e;
  }
  zap_diag_submitted++;
  return ERROR_SUCCESS;
}

static err_t zap_submit(struct zap_ctx *ctx, int reply,
                        struct zap_request *request) {
  return zap_submit_as(ctx, reply, ZAP_OBJECT_TYPE, request);
}

static err_t zap_open_submit(struct zap_ctx *ctx, int reply, int connection,
                             void (*callback)(err_t status,
                                              struct zap_request *request),
                             void *user_ctx) {
  err_t e;
  struct zap_request *request = malloc(sizeof(struct zap_request));
  if (!request) {
    e = ERROR_NO_MEMORY;
    goto err_zap_open;
  }
  memset(request, 0, sizeof(*request));
  request->ctx = user_ctx;
  request->reply_od = reply;
  request->type = ZAP_REQUEST_OPEN;
  request->req.open.connection = connection;
  request->callback = callback;

  if (ERROR_SUCCESS != (e = zap_submit(ctx, reply, request))) {
    goto err_zap_open;
  }
  return ERROR_SUCCESS;
err_zap_open:
  free(request);
  sa_close(reply);
  sa_close(connection);
  return e;
}

err_t zap_open(struct zap_ctx *ctx, const char *path, int flags,
               void (*callback)(err_t status, struct zap_request *request),
               void *user_ctx) {
  int reply;
  int connection;
  if (-1 == open_async(path, flags, &reply, &connection)) {
    return ERROR_GENERIC_TODO;
  }
  return zap_open_submit(ctx, reply, connection, callback, user_ctx);
}

err_t zap_open_on(struct zap_ctx *ctx, int dir_fd, const char *path, int flags,
                  void (*callback)(err_t status, struct zap_request *request),
                  void *user_ctx) {
  int reply;
  int connection;
  if (-1 == open_async_on(dir_fd, path, flags, &reply, &connection)) {
    return ERROR_GENERIC_TODO;
  }
  return zap_open_submit(ctx, reply, connection, callback, user_ctx);
}

err_t zap_fstat(struct zap_ctx *ctx, int fd,
                void (*callback)(err_t status, struct zap_request *request),
                void *user_ctx) {
  int reply;
  err_t e;
  if (ERROR_SUCCESS != (e = fs_stat_async(fd, &reply))) {
    return e;
  }
  struct zap_request *request = malloc(sizeof(struct zap_request));
  if (!request) {
    sa_close(reply);
    return ERROR_NO_MEMORY;
  }
  memset(request, 0, sizeof(*request));
  request->ctx = user_ctx;
  request->reply_od = reply;
  request->type = ZAP_REQUEST_FSTAT;
  request->req.fstat.fd = fd;
  request->callback = callback;
  if (ERROR_SUCCESS != (e = zap_submit(ctx, reply, request))) {
    free(request);
    sa_close(reply);
    return e;
  }
  return ERROR_SUCCESS;
}

err_t zap_read(struct zap_ctx *ctx, int fd, size_t count,
               void (*callback)(err_t status, struct zap_request *request),
               void *user_ctx) {
  int reply;
  if (-1 == read_async(fd, count, &reply)) {
    return ERROR_GENERIC_TODO;
  }

  err_t e;
  struct zap_request *request = malloc(sizeof(struct zap_request));
  if (!request) {
    e = ERROR_NO_MEMORY;
    goto err_zap_read;
  }
  memset(request, 0, sizeof(*request));
  request->ctx = user_ctx;
  request->reply_od = reply;
  request->type = ZAP_REQUEST_READ;
  request->req.read.fd = fd;
  request->callback = callback;

  if (ERROR_SUCCESS != (e = zap_submit(ctx, reply, request))) {
    goto err_zap_read;
  }
  return ERROR_SUCCESS;
err_zap_read:
  free(request);
  sa_close(reply);
  return e;
}

err_t zap_pread(struct zap_ctx *ctx, int fd, size_t count, size_t offset,
                void (*callback)(err_t status, struct zap_request *request),
                void *user_ctx) {
  int reply;
  if (-1 == pread_async(fd, count, offset, &reply)) {
    return ERROR_GENERIC_TODO;
  }

  err_t e;
  struct zap_request *request = malloc(sizeof(struct zap_request));
  if (!request) {
    e = ERROR_NO_MEMORY;
    goto err_zap_pread;
  }
  memset(request, 0, sizeof(*request));
  request->ctx = user_ctx;
  request->reply_od = reply;
  request->type = ZAP_REQUEST_PREAD;
  request->req.read.fd = fd;
  request->req.read.offset = offset;
  request->callback = callback;

  if (ERROR_SUCCESS != (e = zap_submit(ctx, reply, request))) {
    goto err_zap_pread;
  }
  return ERROR_SUCCESS;
err_zap_pread:
  free(request);
  sa_close(reply);
  return e;
}

static err_t write_send(struct zap_ctx *ctx, const struct zap_request *proto) {
  const struct zap_request_write *w = &proto->req.write;
  size_t offset = FS_OFFSET_CURSOR;
  if (ZAP_REQUEST_PWRITE == proto->type) {
    offset = w->offset;
  }
  int reply;
  if (-1 == pwrite_async(w->fd, w->buf, w->count, offset, &reply)) {
    return ERROR_GENERIC_TODO;
  }

  err_t e;
  struct zap_request *request = malloc(sizeof(struct zap_request));
  if (!request) {
    e = ERROR_NO_MEMORY;
    goto err_write_send;
  }
  *request = *proto;
  request->reply_od = reply;

  if (ERROR_SUCCESS != (e = zap_submit(ctx, reply, request))) {
    goto err_write_send;
  }
  return ERROR_SUCCESS;
err_write_send:
  free(request);
  sa_close(reply);
  return e;
}

err_t zap_write(struct zap_ctx *ctx, int fd, const void *buf, size_t count,
                void (*callback)(err_t status, struct zap_request *request),
                void *user_ctx) {
  struct zap_request proto;
  memset(&proto, 0, sizeof(proto));
  proto.ctx = user_ctx;
  proto.type = ZAP_REQUEST_WRITE;
  proto.callback = callback;
  proto.req.write.fd = fd;
  proto.req.write.buf = buf;
  proto.req.write.count = count;
  return write_send(ctx, &proto);
}

err_t zap_pwrite(struct zap_ctx *ctx, int fd, const void *buf, size_t count,
                 size_t offset,
                 void (*callback)(err_t status, struct zap_request *request),
                 void *user_ctx) {
  struct zap_request proto;
  memset(&proto, 0, sizeof(proto));
  proto.ctx = user_ctx;
  proto.type = ZAP_REQUEST_PWRITE;
  proto.callback = callback;
  proto.req.write.fd = fd;
  proto.req.write.offset = offset;
  proto.req.write.buf = buf;
  proto.req.write.count = count;
  return write_send(ctx, &proto);
}

#define ZAP_BUFFER_UNIT 4096

// Memory every zap_buffer over it allocates regions from.
struct zap_pool {
  int memory;
  size_t size;
  u8 *base;
  size_t units;
  size_t cursor;
  u8 *used;   // one bit per unit
  u32 *spans; // units in the region starting at this unit, 0 if none does
  u32 buffers;
};

struct zap_buffer {
  u64 handle;
  struct zap_pool *pool;
};

err_t zap_open_on_buf(struct zap_ctx *ctx, int dir_fd, const char *path,
                      int flags, struct zap_buffer *buffer,
                      void (*callback)(err_t status,
                                       struct zap_request *request),
                      void *user_ctx) {
  int reply;
  int connection;
  u64 handle = buffer ? buffer->handle : 0;
  if (-1 ==
      open_async_on_buf(dir_fd, path, flags, handle, &reply, &connection)) {
    return ERROR_GENERIC_TODO;
  }
  return zap_open_submit(ctx, reply, connection, callback, user_ctx);
}

err_t zap_buffer_establish(int fd, int allocator, size_t size,
                           struct zap_buffer **out_buffer) {
  size = (size + 4095) & ~(size_t)4095;
  if (0 == size) {
    return ERROR_INVALID_ARGUMENT;
  }
  size_t units = size / ZAP_BUFFER_UNIT;
  struct zap_buffer *buffer = calloc(1, sizeof(*buffer));
  struct zap_pool *pool = calloc(1, sizeof(*pool));
  u8 *used = calloc(1, (units + 7) / 8);
  u32 *spans = calloc(units, sizeof(*spans));
  int memory = -1;
  void *base;
  err_t e = (buffer && pool && used && spans) ? ERROR_SUCCESS : ERROR_NO_MEMORY;
  if (ERROR_SUCCESS == e) {
    e = fs_get_buf_once(fd, allocator, size, &buffer->handle, &memory);
  }
  if (ERROR_SUCCESS == e) {
    e = sa_mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, memory, 0,
                &base);
  }
  if (ERROR_SUCCESS != e) {
    close(memory);
    free(buffer);
    free(pool);
    free(used);
    free(spans);
    return e;
  }
  pool->memory = memory;
  pool->size = size;
  pool->base = base;
  pool->units = units;
  pool->used = used;
  pool->spans = spans;
  pool->buffers = 1;
  buffer->pool = pool;
  *out_buffer = buffer;
  return ERROR_SUCCESS;
}

err_t zap_buffer_attach(struct zap_ctx *ctx, struct zap_buffer *buffer, int fd,
                        void (*callback)(err_t status,
                                         struct zap_request *request),
                        void *user_ctx) {
  err_t e;
  int reply;
  struct zap_buffer *attached = calloc(1, sizeof(*attached));
  struct zap_request *request = malloc(sizeof(struct zap_request));
  if (!attached) {
    e = ERROR_NO_MEMORY;
    goto err_zap_buffer_attach;
  }
  if (!request) {
    e = ERROR_NO_MEMORY;
    goto err_zap_buffer_attach;
  }
  if (ERROR_SUCCESS != (e = fs_attach_async(fd, buffer->pool->memory,
                                            buffer->pool->size, &reply))) {
    goto err_zap_buffer_attach;
  }
  attached->pool = buffer->pool;
  memset(request, 0, sizeof(*request));
  request->ctx = user_ctx;
  request->reply_od = reply;
  request->type = ZAP_REQUEST_ATTACH;
  request->req.attach.fd = fd;
  request->req.attach.buffer = attached;
  request->callback = callback;
  if (ERROR_SUCCESS != (e = zap_submit(ctx, reply, request))) {
    goto err_zap_buffer_attach_reply;
  }
  return ERROR_SUCCESS;
err_zap_buffer_attach_reply:
  sa_close(reply);
err_zap_buffer_attach:
  free(attached);
  free(request);
  return e;
}

err_t zap_buffer_attach_once(struct zap_buffer *buffer, int fd,
                             struct zap_buffer **out_buffer) {
  struct zap_buffer *attached = calloc(1, sizeof(*attached));
  if (!attached) {
    return ERROR_NO_MEMORY;
  }
  err_t e = fs_attach_once(fd, buffer->pool->memory, buffer->pool->size,
                           &attached->handle);
  if (ERROR_SUCCESS != e) {
    free(attached);
    return e;
  }
  attached->pool = buffer->pool;
  attached->pool->buffers++;
  *out_buffer = attached;
  return ERROR_SUCCESS;
}

void zap_buffer_close(struct zap_buffer *buffer) {
  struct zap_pool *pool = buffer->pool;
  free(buffer);
  if (0 != --pool->buffers) {
    return;
  }
  (void)sa_munmap(pool->base, pool->size);
  close(pool->memory);
  free(pool->used);
  free(pool->spans);
  free(pool);
}

static void *pool_scan(struct zap_pool *pool, size_t start, size_t end,
                       size_t need) {
  size_t run = 0;
  for (size_t i = start; i < end;) {
    if (0 == (i & 7) && i + 8 <= end && 0xff == pool->used[i / 8]) {
      run = 0;
      i += 8;
      continue;
    }
    if (0 == (i & 7) && i + 8 <= end && 0 == pool->used[i / 8] &&
        run + 8 < need) {
      run += 8;
      i += 8;
      continue;
    }
    run = (pool->used[i / 8] & (1 << (i % 8))) ? 0 : run + 1;
    if (run == need) {
      size_t first = i + 1 - need;
      for (size_t u = first; u <= i; u++) {
        pool->used[u / 8] |= (u8)(1 << (u % 8));
      }
      pool->spans[first] = (u32)need;
      pool->cursor = (i + 1 < pool->units) ? (i + 1) : 0;
      return pool->base + first * ZAP_BUFFER_UNIT;
    }
    i++;
  }
  return NULL;
}

void *zap_buffer_alloc(struct zap_buffer *buffer, size_t count) {
  struct zap_pool *pool = buffer->pool;
  size_t need = (count + ZAP_BUFFER_UNIT - 1) / ZAP_BUFFER_UNIT;
  if (0 == need || need > pool->units) {
    return NULL;
  }
  void *p = pool_scan(pool, pool->cursor, pool->units, need);
  if (p) {
    return p;
  }
  size_t wrap_end = pool->cursor + need - 1;
  if (wrap_end > pool->units) {
    wrap_end = pool->units;
  }
  return pool_scan(pool, 0, wrap_end, need);
}

// The units of the region starting at `region`, 0 if none does.
static size_t pool_span(const struct zap_pool *pool, const void *region,
                        size_t *out_first) {
  size_t at = (size_t)((const u8 *)region - pool->base);
  if ((const u8 *)region < pool->base || 0 != at % ZAP_BUFFER_UNIT ||
      at / ZAP_BUFFER_UNIT >= pool->units) {
    return 0;
  }
  *out_first = at / ZAP_BUFFER_UNIT;
  return pool->spans[*out_first];
}

void zap_buffer_free(struct zap_buffer *buffer, void *region) {
  struct zap_pool *pool = buffer->pool;
  size_t first;
  size_t span = pool_span(pool, region, &first);
  for (size_t u = first; u < first + span; u++) {
    pool->used[u / 8] &= (u8) ~(1 << (u % 8));
  }
  if (span) {
    pool->spans[first] = 0;
  }
}

// Sends what `proto` has left to transfer and queues a copy of it.
static err_t submit_send(struct zap_ctx *ctx, const struct zap_request *proto) {
  const struct zap_request_submit *s = &proto->req.submit;
  size_t at = (size_t)((u8 *)s->data - s->buffer->pool->base) +
              s->region_offset + s->length;
  size_t count = s->count - s->length;
  int reply;
  err_t e = (ZAP_REQUEST_SUBMIT_WRITE == proto->type)
                ? fs_write_buf_async(s->fd, s->buffer->handle, at, count,
                                     s->offset, &reply)
                : fs_read_buf_async(s->fd, s->buffer->handle, at, count,
                                    s->offset, &reply);
  if (ERROR_SUCCESS != e) {
    return e;
  }
  struct zap_request *request = malloc(sizeof(struct zap_request));
  if (!request) {
    e = ERROR_NO_MEMORY;
    goto err_submit_send;
  }
  *request = *proto;
  request->reply_od = reply;
  if (ERROR_SUCCESS != (e = zap_submit(ctx, reply, request))) {
    goto err_submit_send;
  }
  return ERROR_SUCCESS;
err_submit_send:
  free(request);
  sa_close(reply);
  return e;
}

static err_t
submit_begin(struct zap_ctx *ctx, int type, int fd, struct zap_buffer *buffer,
             void *region, size_t region_offset, size_t count, size_t offset,
             void (*callback)(err_t status, struct zap_request *request),
             void *user_ctx) {
  size_t first;
  size_t span = pool_span(buffer->pool, region, &first);
  size_t cap = span * ZAP_BUFFER_UNIT;
  if (0 == count || region_offset > cap || count > cap - region_offset) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct zap_request proto;
  memset(&proto, 0, sizeof(proto));
  proto.ctx = user_ctx;
  proto.type = type;
  proto.callback = callback;
  proto.req.submit.fd = fd;
  proto.req.submit.buffer = buffer;
  proto.req.submit.data = region;
  proto.req.submit.region_offset = region_offset;
  proto.req.submit.count = count;
  proto.req.submit.offset = offset;
  return submit_send(ctx, &proto);
}

err_t zap_submit_read(struct zap_ctx *ctx, int fd, struct zap_buffer *buffer,
                      void *region, size_t count,
                      void (*callback)(err_t status,
                                       struct zap_request *request),
                      void *user_ctx) {
  return submit_begin(ctx, ZAP_REQUEST_SUBMIT_READ, fd, buffer, region, 0,
                      count, FS_OFFSET_CURSOR, callback, user_ctx);
}

err_t zap_submit_pread(struct zap_ctx *ctx, int fd, struct zap_buffer *buffer,
                       void *region, size_t count, size_t offset,
                       void (*callback)(err_t status,
                                        struct zap_request *request),
                       void *user_ctx) {
  return submit_begin(ctx, ZAP_REQUEST_SUBMIT_READ, fd, buffer, region, 0,
                      count, offset, callback, user_ctx);
}

err_t zap_submit_pread_at(struct zap_ctx *ctx, int fd,
                          struct zap_buffer *buffer, void *region,
                          size_t region_offset, size_t count, size_t offset,
                          void (*callback)(err_t status,
                                           struct zap_request *request),
                          void *user_ctx) {
  return submit_begin(ctx, ZAP_REQUEST_SUBMIT_READ, fd, buffer, region,
                      region_offset, count, offset, callback, user_ctx);
}

err_t zap_submit_write(struct zap_ctx *ctx, int fd, struct zap_buffer *buffer,
                       void *region, size_t count,
                       void (*callback)(err_t status,
                                        struct zap_request *request),
                       void *user_ctx) {
  return submit_begin(ctx, ZAP_REQUEST_SUBMIT_WRITE, fd, buffer, region, 0,
                      count, FS_OFFSET_CURSOR, callback, user_ctx);
}

err_t zap_submit_relay(struct zap_ctx *ctx, int fd, struct zap_buffer *buffer,
                       void *region, size_t count, size_t offset, int sink,
                       struct zap_buffer *sink_buffer,
                       void (*callback)(err_t status,
                                        struct zap_request *request),
                       void *user_ctx) {
  size_t first;
  size_t span = pool_span(buffer->pool, region, &first);
  if (0 == span || 0 == count || buffer->pool != sink_buffer->pool) {
    return ERROR_INVALID_ARGUMENT;
  }
  err_t e;
  int reply;
  struct zap_request *request = malloc(sizeof(struct zap_request));
  if (!request) {
    return ERROR_NO_MEMORY;
  }
  if (ERROR_SUCCESS !=
      (e = fs_relay_async(fd, buffer->handle, first * ZAP_BUFFER_UNIT,
                          span * ZAP_BUFFER_UNIT, count, offset, sink,
                          sink_buffer->handle, FS_OFFSET_CURSOR, &reply))) {
    goto err_zap_submit_relay;
  }
  memset(request, 0, sizeof(*request));
  request->ctx = user_ctx;
  request->reply_od = reply;
  request->type = ZAP_REQUEST_RELAY;
  request->req.relay.fd = fd;
  request->req.relay.sink = sink;
  request->req.relay.region = region;
  request->req.relay.count = count;
  request->req.relay.offset = offset;
  request->callback = callback;
  e = zap_submit(ctx, reply, request);
  // The server is working in `region`: closing `reply` now would not say
  // when it and the sink have stopped.
  sa_assert_check(ERROR_SUCCESS == e);
  return ERROR_SUCCESS;
err_zap_submit_relay:
  free(request);
  return e;
}

err_t zap_watch_fd(struct zap_ctx *ctx, int fd, u8 flags,
                   void (*callback)(int fd, u8 flags, void *user_ctx),
                   void *user_ctx) {
  int slot = -1;
  for (int i = 0; i < ZAP_MAX_WATCHES; i++) {
    if (!ctx->watches[i]) {
      slot = i;
      break;
    }
  }
  if (-1 == slot) {
    return ERROR_EXHAUSTED;
  }

  struct zap_watch *watch = malloc(sizeof(struct zap_watch));
  if (!watch) {
    return ERROR_NO_MEMORY;
  }
  watch->fd = fd;
  watch->callback = callback;
  watch->user_ctx = user_ctx;
  watch->is_dead = false;
  watch->pending_free_next = NULL;

  err_t e;
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = fd;
  ev.mod = KEVENT_ADD_OD;
  ev.flags = flags;
  ev.object = watch;
  ev.object_type = ZAP_WATCH_OBJECT_TYPE;
  // A one-shot reply listener can share this od number; zap_unwatch_fd()
  // must remove only this watch.
  ev.identifier = (u64)watch;
  if (ERROR_SUCCESS != (e = kpoll(ctx->kpoll_od, &ev, 1, NULL, 0))) {
    free(watch);
    return e;
  }

  ctx->watches[slot] = watch;
  return ERROR_SUCCESS;
}

void zap_unwatch_fd(struct zap_ctx *ctx, int fd) {
  // zap_watch_fd() allows a second watch on one fd; only the first is removed.
  int matches = 0;
  for (int i = 0; i < ZAP_MAX_WATCHES; i++) {
    if (ctx->watches[i] && ctx->watches[i]->fd == fd) {
      matches++;
    }
  }
  if (matches > 1) {
    printf("[zap_unwatch_fd] fd=%d has %d colliding watch slots!\n", fd,
           matches);
  }
  for (int i = 0; i < ZAP_MAX_WATCHES; i++) {
    if (ctx->watches[i] && ctx->watches[i]->fd == fd) {
      struct zap_watch *watch = ctx->watches[i];

      struct kevent ev;
      memset(&ev, 0, sizeof(ev));
      ev.od = fd;
      ev.mod = KEVENT_DEL_OD;
      // Without it, DEL_OD can hit another listener on the same od.
      ev.identifier = (u64)watch;
      kpoll(ctx->kpoll_od, &ev, 1, NULL, 0);

      ctx->watches[i] = NULL;
      watch->is_dead = true;

      // A later event in the current batch can still point at this watch.
      watch->pending_free_next = ctx->pending_free;
      ctx->pending_free = watch;
      return;
    }
  }
}

_Static_assert(sizeof(struct sockaddr_in) == sizeof(struct net_addr),
               "an accept's answer is copied out as a sockaddr_in");

struct zap_accept_ctx {
  struct zap_ctx *zap;
  int listener;
  void (*callback)(int fd, struct sockaddr_in *addr, void *user_ctx);
  void *user_ctx;
};

static void zap_accept_complete(err_t status, struct zap_request *request);

static err_t zap_accept_arm(struct zap_accept_ctx *actx) {
  struct zap_request *request = malloc(sizeof(struct zap_request));
  if (!request) {
    return ERROR_NO_MEMORY;
  }
  memset(request, 0, sizeof(*request));
  request->ctx = actx;
  request->type = ZAP_REQUEST_ACCEPT;
  request->req.accept.fd = -1;
  request->callback = zap_accept_complete;

  err_t e;
  struct net_ctl ctl = {.op = NET_CTL_ACCEPT};
  if (ERROR_SUCCESS != (e = fs_control_async(actx->listener, &ctl, sizeof(ctl),
                                             &request->reply_od))) {
    free(request);
    return e;
  }
  if (ERROR_SUCCESS !=
      (e = zap_submit(actx->zap, request->reply_od, request))) {
    sa_close(request->reply_od);
    free(request);
    return e;
  }
  return ERROR_SUCCESS;
}

static bool accept_failure_is_per_connection(err_t e) {
  return ERROR_CONNECTION_ABORTED == e || ERROR_CONNECTION_RESET == e;
}

static void zap_accept_complete(err_t status, struct zap_request *request) {
  struct zap_accept_ctx *actx = request->ctx;

  bool keep =
      ERROR_SUCCESS == status || accept_failure_is_per_connection(status);
  if (ERROR_SUCCESS != status) {
    LOG("accept on od %d failed: %s (%d)\n", actx->listener, error_name(status),
        status);
  }
  err_t e;
  if (keep && ERROR_SUCCESS != (e = zap_accept_arm(actx))) {
    LOG("re-arming accept on od %d failed: %s (%d)\n", actx->listener,
        error_name(e), e);
    keep = false;
  }
  if (!keep) {
    LOG("no longer accepting on od %d\n", actx->listener);
  }

  if (ERROR_SUCCESS == status) {
    actx->callback(request->req.accept.fd, &request->req.accept.addr,
                   actx->user_ctx);
  }
  if (!keep) {
    free(actx);
  }
}

err_t zap_accept(struct zap_ctx *ctx, int listen_fd,
                 void (*callback)(int fd, struct sockaddr_in *addr,
                                  void *user_ctx),
                 void *user_ctx) {
  struct zap_accept_ctx *actx = malloc(sizeof(struct zap_accept_ctx));
  if (!actx) {
    return ERROR_NO_MEMORY;
  }
  actx->zap = ctx;
  actx->listener = listen_fd;
  actx->callback = callback;
  actx->user_ctx = user_ctx;

  err_t err = zap_accept_arm(actx);
  if (ERROR_SUCCESS != err) {
    free(actx);
  }
  return err;
}

static err_t await_room(struct zap_ctx *ctx, const struct zap_request *proto) {
  struct zap_request *request = malloc(sizeof(struct zap_request));
  if (!request) {
    return ERROR_NO_MEMORY;
  }
  *request = *proto;
  err_t e =
      zap_submit_as(ctx, request->reply_od, ZAP_ROOM_OBJECT_TYPE, request);
  if (ERROR_SUCCESS != e) {
    free(request);
    return e;
  }
  return ERROR_SUCCESS;
}

static void handle_room(struct zap_ctx *ctx, struct zap_request request) {
  zap_diag_completed++;
  // Not read: a message and a closed reply_od both mean send again.
  sa_close(request.reply_od);
  err_t status;
  switch (request.type) {
  case ZAP_REQUEST_WRITE:
  case ZAP_REQUEST_PWRITE:
    status = write_send(ctx, &request);
    break;
  case ZAP_REQUEST_SUBMIT_WRITE:
    status = submit_send(ctx, &request);
    break;
  default:
    sa_assert_check(0);
  }
  if (ERROR_SUCCESS == status) {
    return;
  }
  if (ZAP_REQUEST_SUBMIT_WRITE == request.type) {
    zap_buffer_free(request.req.submit.buffer, request.req.submit.data);
    request.req.submit.data = NULL;
  }
  if (request.callback) {
    request.callback(status, &request);
  }
}

// zap_request_read.buffer points here until the next read completion.
static u8 zap_read_scratch[FS_DATA_MAX];

static void handle_request(struct zap_ctx *ctx, struct kevent *ev,
                           struct zap_request request) {
  zap_diag_completed++;

  // No DEL_OD or close(): the *_result() call closes the reply od, which
  // drops its listener, and the od number may be reused right after. The
  // writes close theirs themselves, unless they wait on it for room.

  err_t status = ERROR_GENERIC_TODO;
  size_t n;

  switch (request.type) {
  case ZAP_REQUEST_OPEN: {
    int fd = -1;
    status =
        open_result_stat_status(request.reply_od, request.req.open.connection,
                                &fd, &request.req.open.statbuf);
    request.req.open.fd = fd;
    break;
  }
  case ZAP_REQUEST_READ:
    n = 0;
    status = read_result_status(request.reply_od, zap_read_scratch,
                                sizeof(zap_read_scratch), &n);
    request.req.read.buffer = zap_read_scratch;
    request.req.read.buffer_length = n;
    break;
  case ZAP_REQUEST_PREAD:
    n = 0;
    status = pread_result_status(request.reply_od, zap_read_scratch,
                                 sizeof(zap_read_scratch), &n);
    request.req.read.buffer = zap_read_scratch;
    request.req.read.buffer_length = n;
    break;
  case ZAP_REQUEST_WRITE:
  case ZAP_REQUEST_PWRITE:
    n = 0;
    status = fs_buf_result_on(request.reply_od, &n);
    if (ERROR_BACKEND_QUEUE_FULL == status) {
      status = await_room(ctx, &request);
      if (ERROR_SUCCESS == status) {
        return;
      }
    }
    sa_close(request.reply_od);
    request.req.write.amount_written = n;
    break;
  case ZAP_REQUEST_SUBMIT_READ:
    n = 0;
    status = fs_buf_result(request.reply_od, &n);
    request.req.submit.length = n;
    break;
  case ZAP_REQUEST_SUBMIT_WRITE: {
    struct zap_request_submit *s = &request.req.submit;
    n = 0;
    status = fs_buf_result_on(request.reply_od, &n);
    if (ERROR_BACKEND_QUEUE_FULL == status) {
      status = await_room(ctx, &request);
      if (ERROR_SUCCESS == status) {
        return;
      }
    }
    sa_close(request.reply_od);
    s->length += n;
    if (ERROR_SUCCESS == status && n > 0 && s->length < s->count) {
      status = submit_send(ctx, &request);
      if (ERROR_SUCCESS == status) {
        return;
      }
    }
    zap_buffer_free(s->buffer, s->data);
    s->data = NULL;
    break;
  }
  case ZAP_REQUEST_RELAY:
    n = 0;
    status = fs_buf_result(request.reply_od, &n);
    request.req.relay.length = n;
    break;
  case ZAP_REQUEST_ATTACH: {
    struct zap_buffer *attached = request.req.attach.buffer;
    status = fs_attach_result(request.reply_od, &attached->handle);
    if (ERROR_SUCCESS == status) {
      attached->pool->buffers++;
    } else {
      free(attached);
      request.req.attach.buffer = NULL;
    }
    break;
  }
  case ZAP_REQUEST_FSTAT:
    status = fs_stat_result(request.reply_od, &request.req.fstat.statbuf);
    break;
  case ZAP_REQUEST_ACCEPT: {
    struct net_addr peer;
    int fd = -1;
    n = 0;
    status = fs_control_result(request.reply_od, &peer, sizeof(peer), &n, &fd);
    if (ERROR_SUCCESS == status && (-1 == fd || sizeof(peer) != n)) {
      close(fd);
      fd = -1;
      status = ERROR_INVALID_FORMAT;
    }
    if (ERROR_SUCCESS == status) {
      memcpy(&request.req.accept.addr, &peer, sizeof(peer));
    }
    request.req.accept.fd = fd;
    break;
  }
  default:
    sa_assert_check(0);
  }

  if (request.callback) {
    request.callback(status, &request);
  }
}

err_t zap_run(struct zap_ctx *ctx, i32 timeout) {
  err_t e;
  for (;;) {
    size_t pending = ctx->pending_count;
    if (pending > ctx->max_events) {
      zap_flush_pending(ctx);
      pending = 0;
    }
    if (pending > 0) {
      ctx->pending_count = 0;
      memcpy(ctx->events, ctx->pending, pending * sizeof(ctx->events[0]));
    }
    if (pending < ctx->max_events) {
      memset(ctx->events + pending, 0,
             (ctx->max_events - pending) * sizeof(ctx->events[0]));
    }
    size_t nevents = 0;
    if (ERROR_SUCCESS != (e = kpoll(ctx->kpoll_od, ctx->events, ctx->max_events,
                                    &nevents, timeout))) {
      if (pending > 0) {
        for (size_t i = 0; i < pending; i++) {
          if (KEVENT_KERNEL_RETURN == ctx->events[i].mod) {
            continue;
          }
          struct zap_request *req = ctx->events[i].object;
          struct zap_request copy = *req;
          free(req);
          // Closing a relay's reply od leaves its region in use.
          sa_assert_check(ZAP_REQUEST_RELAY != copy.type);
          sa_close(copy.reply_od);
          if (ZAP_REQUEST_OPEN == copy.type) {
            sa_close(copy.req.open.connection);
          } else if (ZAP_REQUEST_ATTACH == copy.type) {
            free(copy.req.attach.buffer);
            copy.req.attach.buffer = NULL;
          }
          if (copy.callback) {
            copy.callback(ERROR_NO_MEMORY, &copy);
          }
        }
        continue;
      }
      return e;
    }

    ctx->in_dispatch = true;
    for (size_t i = 0; i < nevents; i++) {
      struct kevent *ev = &ctx->events[i];
      if (KEVENT_KERNEL_RETURN != ev->mod) {
        continue;
      }
      if (ZAP_OBJECT_TYPE == ev->object_type) {
        struct zap_request *request = (struct zap_request *)ev->object;
        struct zap_request copy = *request;
        free(request);
        handle_request(ctx, ev, copy);
      } else if (ZAP_ROOM_OBJECT_TYPE == ev->object_type) {
        struct zap_request *request = (struct zap_request *)ev->object;
        struct zap_request copy = *request;
        free(request);
        handle_room(ctx, copy);
      } else if (ZAP_WATCH_OBJECT_TYPE == ev->object_type) {
        struct zap_watch *watch = (struct zap_watch *)ev->object;
        // May have been unwatched earlier in this batch; its free is deferred.
        if (!watch->is_dead) {
          watch->callback(ev->od, ev->flags, watch->user_ctx);
        }
        // Leaving ev->mod as returned is what keeps the watch registered.
      }
    }
    ctx->in_dispatch = false;

    while (ctx->pending_free) {
      struct zap_watch *watch = ctx->pending_free;
      ctx->pending_free = watch->pending_free_next;
      free(watch);
    }
  }
}
