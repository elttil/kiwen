// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef ZAP_H
#define ZAP_H
#include <dirent.h>
#include <error.h>
#include <netinet/in.h>
#include <stddef.h>
#include <sys/fsproto.h>
#include <sys/kpoll.h>
#include <sys/stat.h>
#include <typedefs.h>

enum {
  ZAP_REQUEST_OPEN = 0,
  ZAP_REQUEST_READ,
  ZAP_REQUEST_PREAD,
  ZAP_REQUEST_WRITE,
  ZAP_REQUEST_PWRITE,
  ZAP_REQUEST_ACCEPT,
  ZAP_REQUEST_SUBMIT_READ,
  ZAP_REQUEST_SUBMIT_WRITE,
  ZAP_REQUEST_ATTACH,
  ZAP_REQUEST_FSTAT,
  ZAP_REQUEST_RELAY,
};

struct zap_request_open {
  int fd;         // the freshly opened connection, on success.
  int connection; // the caller's end while the open is in flight.
  // st_mode 0 when the server sent none.
  struct stat statbuf;
};

struct zap_request_read {
  int fd;
  size_t offset; // PREAD only: the caller's offset.
  // Borrowed: valid only for the duration of the callback.
  void *buffer;
  size_t buffer_length;
};

struct zap_request_write {
  int fd;
  size_t offset; // PWRITE only.
  size_t amount_written;
  const void *buf;
  size_t count;
};

struct zap_request_accept {
  int fd; // the accepted connection, on success.
  struct sockaddr_in addr;
};

struct zap_buffer;

struct zap_request_submit {
  int fd;
  struct zap_buffer *buffer;
  // The region submitted. NULL after a write: it is free again.
  void *data;
  size_t region_offset;
  size_t count;
  size_t offset; // FS_OFFSET_CURSOR unless zap_submit_pread() gave one
  size_t length; // bytes read into the region, or written from it
};

struct zap_request_relay {
  int fd;
  int sink;
  // The region the server worked in. The caller's, as it was.
  void *region;
  size_t count;
  size_t offset;
  size_t length; // bytes `sink` took
};

struct zap_request_attach {
  int fd;
  struct zap_buffer *buffer; // the attached buffer, NULL on failure
};

struct zap_request_fstat {
  int fd;
  struct stat statbuf;
};

struct zap_request {
  void *ctx;
  int reply_od;
  int type;
  union {
    struct zap_request_open open;
    struct zap_request_read read;
    struct zap_request_write write;
    struct zap_request_accept accept;
    struct zap_request_submit submit;
    struct zap_request_relay relay;
    struct zap_request_attach attach;
    struct zap_request_fstat fstat;
  } req;
  void (*callback)(err_t status, struct zap_request *request);
};

struct zap_ctx;

// `max_events` bounds how many events one zap_run() pass handles.
err_t zap_init(size_t max_events, struct zap_ctx **out_ctx);

// Never returns except with kpoll()'s error.
err_t zap_run(struct zap_ctx *ctx, i32 timeout);

err_t zap_open(struct zap_ctx *ctx, const char *path, int flags,
               void (*callback)(err_t status, struct zap_request *request),
               void *user_ctx);
err_t zap_open_on(struct zap_ctx *ctx, int dir_fd, const char *path, int flags,
                  void (*callback)(err_t status, struct zap_request *request),
                  void *user_ctx);
err_t zap_open_on_buf(struct zap_ctx *ctx, int dir_fd, const char *path,
                      int flags, struct zap_buffer *buffer,
                      void (*callback)(err_t status,
                                       struct zap_request *request),
                      void *user_ctx);
err_t zap_fstat(struct zap_ctx *ctx, int fd,
                void (*callback)(err_t status, struct zap_request *request),
                void *user_ctx);

// Use and advance fd's implicit stream position.
err_t zap_read(struct zap_ctx *ctx, int fd, size_t count,
               void (*callback)(err_t status, struct zap_request *request),
               void *user_ctx);
// `buf` must stay as it is until `callback` runs: a refused write is sent
// again from it. One write at a time per fd, zap_pwrite() included.
err_t zap_write(struct zap_ctx *ctx, int fd, const void *buf, size_t count,
                void (*callback)(err_t status, struct zap_request *request),
                void *user_ctx);

// Explicit offset; never touch fd's implicit stream position.
err_t zap_pread(struct zap_ctx *ctx, int fd, size_t count, size_t offset,
                void (*callback)(err_t status, struct zap_request *request),
                void *user_ctx);
err_t zap_pwrite(struct zap_ctx *ctx, int fd, const void *buf, size_t count,
                 size_t offset,
                 void (*callback)(err_t status, struct zap_request *request),
                 void *user_ctx);

// Memory shared with the server behind `fd`, `size` bytes paid for by
// `allocator`. Usable on `fd` and on any fd the server has it inherit the
// buffer, as an accepted socket does from its listening one.
err_t zap_buffer_establish(int fd, int allocator, size_t size,
                           struct zap_buffer **out_buffer);
// `buffer`'s memory as the server behind `fd` knows it: a second buffer
// sharing the first one's regions, usable on `fd`. zap_buffer_close() it
// when `fd` closes.
err_t zap_buffer_attach(struct zap_ctx *ctx, struct zap_buffer *buffer, int fd,
                        void (*callback)(err_t status,
                                         struct zap_request *request),
                        void *user_ctx);
err_t zap_buffer_attach_once(struct zap_buffer *buffer, int fd,
                             struct zap_buffer **out_buffer);
// The memory goes with the last buffer over it.
void zap_buffer_close(struct zap_buffer *buffer);
// A region of the buffer's memory, NULL when there is no room for `count`
// bytes. Valid with every buffer over that memory.
void *zap_buffer_alloc(struct zap_buffer *buffer, size_t count);
void zap_buffer_free(struct zap_buffer *buffer, void *region);

// zap_read() into a region from zap_buffer_alloc(), without the bytes
// travelling in a message. The region stays the caller's.
err_t zap_submit_read(struct zap_ctx *ctx, int fd, struct zap_buffer *buffer,
                      void *region, size_t count,
                      void (*callback)(err_t status,
                                       struct zap_request *request),
                      void *user_ctx);
// zap_submit_read() at an explicit offset, as zap_pread() is to zap_read().
err_t zap_submit_pread(struct zap_ctx *ctx, int fd, struct zap_buffer *buffer,
                       void *region, size_t count, size_t offset,
                       void (*callback)(err_t status,
                                        struct zap_request *request),
                       void *user_ctx);
err_t zap_submit_pread_at(struct zap_ctx *ctx, int fd,
                          struct zap_buffer *buffer, void *region,
                          size_t region_offset, size_t count, size_t offset,
                          void (*callback)(err_t status,
                                           struct zap_request *request),
                          void *user_ctx);
// zap_write() of a region's first `count` bytes. All of them are written
// unless `status` says otherwise, and the region is freed before `callback`
// runs. One at a time per fd: a second would overtake the first's remainder.
err_t zap_submit_write(struct zap_ctx *ctx, int fd, struct zap_buffer *buffer,
                       void *region, size_t count,
                       void (*callback)(err_t status,
                                        struct zap_request *request),
                       void *user_ctx);
// fd's server writes the bytes to `sink` itself. `region` stays the caller's;
// nothing else may be written to `sink` until `callback` runs.
err_t zap_submit_relay(struct zap_ctx *ctx, int fd, struct zap_buffer *buffer,
                       void *region, size_t count, size_t offset, int sink,
                       struct zap_buffer *sink_buffer,
                       void (*callback)(err_t status,
                                        struct zap_request *request),
                       void *user_ctx);

// Persistent: `callback` runs on every pass while `flags` holds, so it must
// consume what made `fd` ready. Call zap_unwatch_fd() before closing `fd`.
err_t zap_watch_fd(struct zap_ctx *ctx, int fd, u8 flags,
                   void (*callback)(int fd, u8 flags, void *user_ctx),
                   void *user_ctx);
void zap_unwatch_fd(struct zap_ctx *ctx, int fd);

// Hands `callback` each accepted connection's fd and peer address.
// `listen_fd` must not be O_NONBLOCK. Logs and stops on any failure that is
// not one connection's own.
err_t zap_accept(struct zap_ctx *ctx, int listen_fd,
                 void (*callback)(int fd, struct sockaddr_in *addr,
                                  void *user_ctx),
                 void *user_ctx);

#endif // ZAP_H
