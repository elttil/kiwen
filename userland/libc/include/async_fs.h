// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef ASYNC_FS_H
#define ASYNC_FS_H
#ifdef __cplusplus
extern "C" {
#endif
#include <dirent.h>
#include <stddef.h>
#include <sys/fsproto.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <typedefs.h>

#define FS_REPLY_TIMEOUT_MS 5000

// Each *_async() sends a request and returns its reply od: the reader of a
// channel made for that one request, which the caller may wait on. Its
// *_result() blocks for the reply, unpacks it and closes the reply od.
// *_result_status() returns the err_t, not -1/errno. A request nobody
// collects is dropped by closing its reply od.

// Resolves `path` through the mount table; -1, both outputs untouched, if
// nothing matches. *out_connection is the caller's end of the connection
// offered to the server. open_result() takes both ods: it returns the
// connection, or closes it if the open failed or the server attached an od
// of its own.
int open_async(const char *path, int flags, int *out_reply_od,
               int *out_connection);
int open_result(int reply_od, int connection);
err_t open_result_status(int reply_od, int connection, int *out_fd,
                         u64 timeout);
// Like open_result_status(), also copying any struct stat the server attached
// to the open reply into `out_stat` (zeroed when the server sent none).
err_t open_result_stat_status(int reply_od, int connection, int *out_fd,
                              struct stat *out_stat);

// open_async() on a connection the caller already holds.
int open_async_on(int fd, const char *path, int flags, int *out_reply_od,
                  int *out_connection);
// open_async_on() that also grants `buffer_handle` (held on `fd`, 0 for none)
// to the newly opened connection.
int open_async_on_buf(int fd, const char *path, int flags, u64 buffer_handle,
                      int *out_reply_od, int *out_connection);
// open_async()/open_async_on() returning the err_t instead of -1/errno.
err_t open_async_status(const char *path, int flags, int *out_reply_od,
                        int *out_connection);
err_t open_async_on_status(int fd, const char *path, int flags,
                           int *out_reply_od, int *out_connection);
err_t open_async_on_buf_status(int fd, const char *path, int flags,
                               u64 buffer_handle, int *out_reply_od,
                               int *out_connection);
// Offers someone else's connection instead of creating one; the caller
// keeps `connection_reader` and collects with a `connection` of -1. A
// successful open_result_status() of -1 means the server took the offer.
err_t open_async_on_offering(int fd, const char *path, int flags,
                             int connection_reader, int *out_reply_od);

// At an explicit offset, ignored by resources without one. Never touches the
// connection's position.
int pread_async(int fd, size_t count, size_t offset, int *out_reply_od);
ssize_t pread_result(int reply_od, void *buf, size_t count);
err_t pread_result_status(int reply_od, void *buf, size_t count, size_t *out_n);

// At the connection's position, which the server advances by the bytes
// transferred. Requests on one connection are served in submit order.
int read_async(int fd, size_t count, int *out_reply_od);
ssize_t read_result(int reply_od, void *buf, size_t count);
err_t read_result_status(int reply_od, void *buf, size_t count, size_t *out_n);

// FS_OP_WATCH: *out_od is a channel reader, paid for by
// sa_default_allocator(), with an empty message per change to `path`.
// Watch before reading the file, or a change in between is missed. Receive
// until ERROR_READ_WOULD_BLOCK before rereading: a burst queues many.
// ERROR_IPC_CHANNEL_CLOSED: the server ended the watch.
err_t fs_watch(const char *path, int *out_od);

// FS_OP_ATTACH: the first `length` bytes of shared-memory object `shm`,
// which stays the caller's, become a buffer of `connection`. It lasts
// until fs_detach_once() or the connection closes.
err_t fs_attach_once(int connection, int shm, size_t length, u64 *out_buffer);
err_t fs_detach_once(int connection, u64 buffer);
// The same without waiting. A detach nobody waits for is dropped by closing
// its reply od.
err_t fs_attach_async(int connection, int shm, size_t length,
                      int *out_reply_od);
err_t fs_attach_result(int reply_od, u64 *out_buffer);
err_t fs_detach_async(int connection, u64 buffer, int *out_reply_od);

// FS_OP_GET_BUF: a buffer of `length` bytes made by the server and paid for
// by `allocator`, which stays the caller's. *out_od is its memory, for the
// caller to map; *out_buffer names it as fs_attach_once()'s does.
err_t fs_get_buf_once(int connection, int allocator, size_t length,
                      u64 *out_buffer, int *out_od);

// pread_async()/pwrite_async() between the resource and `buffer_offset` of
// an attached buffer. `count` is not capped at FS_DATA_MAX; *out_n may be
// less than it without that being end of file, and the caller asks again
// for the rest.
err_t fs_read_buf_async(int connection, u64 buffer, size_t buffer_offset,
                        size_t count, size_t offset, int *out_reply_od);
err_t fs_write_buf_async(int connection, u64 buffer, size_t buffer_offset,
                         size_t count, size_t offset, int *out_reply_od);
// fs_read_buf_async() into `count` ranges of the buffer at once: the
// resource's bytes from `offset` on fill ranges[0], then ranges[1], and so
// on. *out_n of fs_buf_result() is the bytes read in all.
// ERROR_OPERATION_NOT_SUPPORTED from a server that has no such read.
err_t fs_read_bufv_async(int connection, u64 buffer,
                         const struct fs_buf_range *ranges, size_t count,
                         size_t offset, int *out_reply_od);
// fs_write_buf_async() of `count` ranges, one write per range.
err_t fs_write_bufv_async(int connection, u64 buffer,
                          const struct fs_buf_range *ranges, size_t count,
                          size_t offset, int *out_reply_od);
// FS_OP_RELAY. `sink` stays the caller's and must not be written to until the
// reply is in. `sink_buffer` is `buffer`'s memory as sink's server knows it.
err_t fs_relay_async(int connection, u64 buffer, size_t buffer_offset,
                     size_t buffer_length, size_t count, size_t offset,
                     int sink, u64 sink_buffer, size_t sink_offset,
                     int *out_reply_od);
// The reply to any of the five: the bytes moved. For a relay, the bytes
// `sink` took, which *out_n is under ERROR_PARTIAL_PROGRESS as well.
err_t fs_buf_result(int reply_od, size_t *out_n);
// fs_buf_result() that leaves `reply_reader` open, for a reply channel that
// gets more than one message.
err_t fs_buf_result_on(int reply_reader, size_t *out_n);

// fs_write_buf_async() answered on `reply_writer`, which stays the caller's.
// Never waits: ERROR_WRITE_WOULD_BLOCK when connection's queue is full.
err_t fs_write_buf_send(int connection, int reply_writer, u64 buffer,
                        size_t buffer_offset, size_t count, size_t offset);

// One blocking round trip of the same, waiting without limit as
// fs_read_once() does. `offset` may be FS_OFFSET_CURSOR.
err_t fs_read_buf_once(int connection, u64 buffer, size_t buffer_offset,
                       size_t count, size_t offset, size_t *out_n);
err_t fs_write_buf_once(int connection, u64 buffer, size_t buffer_offset,
                        size_t count, size_t offset, size_t *out_n);

// open_result() that never waits. 1 once the reply is in (a failed open sets
// *out_fd -1 and errno), 0 while in flight, with both ods still the caller's.
int open_result_poll(int reply_od, int connection, int *out_fd);

// pread_result(), but only if the reply is already in - never waits. 1 once
// it is (with *out_n 0 and errno set on a failure), 0 while it is still in
// flight, with reply_od still the caller's.
int pread_result_poll(int reply_od, void *buf, size_t count, size_t *out_n);

int pwrite_async(int fd, const void *buf, size_t count, size_t offset,
                 int *out_reply_od);
ssize_t pwrite_result(int reply_od);
err_t pwrite_result_status(int reply_od, size_t *out_n);

int write_async(int fd, const void *buf, size_t count, int *out_reply_od);
ssize_t write_result(int reply_od);
err_t write_result_status(int reply_od, size_t *out_n);

// One blocking round trip. count is capped at FS_DATA_MAX; the caller loops
// for more. `offset` may be FS_OFFSET_CURSOR.
err_t fs_write_once(int fd, const void *buf, size_t count, size_t offset,
                    size_t *out_written);
err_t fs_read_once(int fd, void *buf, size_t count, size_t offset,
                   size_t *out_read);

// A request in the server's own protocol. ERROR_OPERATION_NOT_SUPPORTED if it
// takes none, which is how a caller tells a terminal from a file.
err_t fs_control_once(int fd, const void *in, size_t in_len, void *out,
                      size_t out_max, size_t *out_len);
// fs_control_once() for a request whose answer carries an fd. *out_fd is -1
// if the reply had none.
err_t fs_control_once_with_fd(int fd, const void *in, size_t in_len, void *out,
                              size_t out_max, size_t *out_len, int *out_fd);

// fs_control_once_with_fd() for a request the server may park (accept on a
// socket): waits `timeout` ms for the answer, or without limit for
// TIMEOUT_IPC_FOREVER.
err_t fs_control_parked(int fd, const void *in, size_t in_len, void *out,
                        size_t out_max, size_t *out_len, int *out_fd,
                        u64 timeout);
// The same in two halves: wait on the reply od, then collect.
// fs_control_result() waits without limit if the answer is not in yet.
err_t fs_control_async(int fd, const void *in, size_t in_len,
                       int *out_reply_od);
err_t fs_control_result(int reply_od, void *out, size_t out_max,
                        size_t *out_len, int *out_fd);

// Tells `fd`'s server its O_NONBLOCK bit. ERROR_OPERATION_NOT_SUPPORTED from
// a server not on libfsserver.
err_t fs_setfl_once(int fd, int flags);

// The entries from `cookie` on as FS_DIRENT_SIZE() records, at most `size`
// bytes but at least one; each d_off resumes after its entry, and 0 is the
// first. ERROR_END_OF_DIRECTORY past the last.
err_t fs_getdents_once(int fd, u64 cookie, void *buf, size_t size,
                       size_t *out_len);
// The one entry at `cookie`.
err_t fs_getdent_once(int fd, u64 cookie, struct dirent *out);

// ERROR_OD_HAS_NO_STAT if the server owning `fd` does not implement stat.
err_t fs_stat_once(int fd, struct stat *out);
err_t fs_stat_async(int fd, int *out_reply_od);
err_t fs_stat_result(int reply_od, struct stat *out);
// ERROR_OPERATION_NOT_SUPPORTED: the server keeps no cache; treat as success.
err_t fs_sync_once(int fd);
err_t fs_mkdir_once(int fd, const char *path, int mode);
err_t fs_unlink_once(int fd, const char *path);
err_t fs_rmdir_once(int fd, const char *path);
// Both paths on the one connection `fd`.
err_t fs_rename_once(int fd, const char *from, const char *to);
err_t fs_truncate_once(int fd, u64 length);
err_t fs_chmod_once(int fd, int mode);

// ERROR_OD_HAS_NO_LSEEK if the connection has no position to move, and
// ERROR_OPERATION_NOT_SUPPORTED from a server not on libfsserver.
err_t fs_seek_once(int fd, i64 offset, int whence, u64 *out_position);

#ifdef __cplusplus
}
#endif
#endif // ASYNC_FS_H
