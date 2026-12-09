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

// Each *_async() sends a request and returns; its *_result() blocks for the
// reply and unpacks it. *_result_status() returns the err_t, not -1/errno.

// Resolves `path` through the mount table; -1, *out_request_id untouched, if
// nothing matches.
int open_async(const char *path, int flags, u64 *out_request_id);
int open_result(u64 request_id);
err_t open_result_status(u64 request_id, int *out_fd);

// open_async() on a connection the caller already holds.
int open_async_on(int fd, const char *path, int flags, u64 *out_request_id);
// open_async()/open_async_on() returning the err_t instead of -1/errno.
err_t open_async_status(const char *path, int flags, u64 *out_request_id);
err_t open_async_on_status(int fd, const char *path, int flags,
                           u64 *out_request_id);
// Offers someone else's connection instead of creating one; the caller
// keeps `connection_reader`. A successful open_result_status() of -1 means
// the server took the offer.
err_t open_async_on_offering(int fd, const char *path, int flags,
                             int connection_reader, u64 *out_request_id);

// At an explicit offset, ignored by resources without one. Never touches the
// connection's position.
int pread_async(int fd, size_t count, size_t offset, u64 *out_request_id);
ssize_t pread_result(u64 request_id, void *buf, size_t count);
err_t pread_result_status(u64 request_id, void *buf, size_t count,
                         size_t *out_n);

// At the connection's position, which the server advances by the bytes
// transferred. Requests on one connection are served in submit order.
int read_async(int fd, size_t count, u64 *out_request_id);
ssize_t read_result(u64 request_id, void *buf, size_t count);
err_t read_result_status(u64 request_id, void *buf, size_t count,
                        size_t *out_n);

// FS_OP_READ_INTO the shared-memory object `shm`, which stays the caller's;
// count 0 reads to EOF. *out_length is the bytes written from its start.
// Any error means fall back to pread_async().
err_t read_into_async(int fd, int shm, size_t count, size_t offset,
                      u64 *out_request_id);
err_t read_into_result(u64 request_id, u64 *out_length);

// FS_OP_ATTACH: the first `length` bytes of shared-memory object `shm`,
// which stays the caller's, become a buffer of `connection`. It lasts
// until fs_detach_once() or the connection closes.
err_t fs_attach_once(int connection, int shm, size_t length, u64 *out_buffer);
err_t fs_detach_once(int connection, u64 buffer);
// The same without waiting. A detach nobody waits for is dropped with
// async_fs_cancel().
err_t fs_attach_async(int connection, int shm, size_t length,
                      u64 *out_request_id);
err_t fs_attach_result(u64 request_id, u64 *out_buffer);
err_t fs_detach_async(int connection, u64 buffer, u64 *out_request_id);

// FS_OP_GET_BUF: a buffer of `length` bytes made by the server and paid for
// by `allocator`, which stays the caller's. *out_od is its memory, for the
// caller to map; *out_buffer names it as fs_attach_once()'s does.
err_t fs_get_buf_once(int connection, int allocator, size_t length,
                      u64 *out_buffer, int *out_od);

// pread_async()/pwrite_async() between the resource and `buffer_offset` of
// an attached buffer. `count` is not capped at FS_DATA_MAX; *out_n may be
// less than it without that being end of file, and the caller asks again
// for the rest.
err_t pread_buf_async(int connection, u64 buffer, size_t buffer_offset,
                      size_t count, size_t offset, u64 *out_request_id);
err_t pread_buf_result(u64 request_id, size_t *out_n);
err_t pwrite_buf_async(int connection, u64 buffer, size_t buffer_offset,
                       size_t count, size_t offset, u64 *out_request_id);
err_t pwrite_buf_result(u64 request_id, size_t *out_n);
// pwrite_buf_async() of `count` regions in order, as one request. Its
// pwrite_buf_result() is the bytes written across them.
err_t pwritev_buf_async(int connection, const struct fs_buf_entry *entries,
                        size_t count, size_t offset, u64 *out_request_id);
// One read into up to `count` regions. It waits for the first as
// pread_buf_async() does; the rest get only what the server already has.
// The first *out_count regions were filled, lengths[i] bytes into region i.
err_t preadv_buf_async(int connection, const struct fs_buf_entry *entries,
                       size_t count, size_t offset, u64 *out_request_id);
err_t preadv_buf_result(u64 request_id, u32 *lengths, size_t max,
                        size_t *out_count);

// The reply channel of a pending request, to wait on before its *_result().
// Not consumed. -1 if request_id isn't pending.
int async_fs_pending_od(u64 request_id);

// open_result() that never waits. 1 once the reply is in (a failed open sets
// *out_fd -1 and errno), 0 while in flight, -1 if request_id isn't pending.
int open_result_poll(u64 request_id, int *out_fd);

// pread_result(), but only if the reply is already in - never waits. 1 once
// it is (with *out_n 0 and errno set on a failure), 0 while it is still in
// flight, -1 if request_id isn't pending.
int pread_result_poll(u64 request_id, void *buf, size_t count, size_t *out_n);

// Drops a pending request without waiting for its reply, closing the reply
// channel. For a read the server answers only when it has something.
void async_fs_cancel(u64 request_id);

int pwrite_async(int fd, const void *buf, size_t count, size_t offset,
                 u64 *out_request_id);
ssize_t pwrite_result(u64 request_id);
err_t pwrite_result_status(u64 request_id, size_t *out_n);

int write_async(int fd, const void *buf, size_t count, u64 *out_request_id);
ssize_t write_result(u64 request_id);
err_t write_result_status(u64 request_id, size_t *out_n);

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
err_t fs_control_once_with_fd(int fd, const void *in, size_t in_len,
                              void *out, size_t out_max, size_t *out_len,
                              int *out_fd);

// fs_control_once_with_fd() for a request the server may park (accept on a
// socket): waits for the answer without limit.
err_t fs_control_parked(int fd, const void *in, size_t in_len, void *out,
                        size_t out_max, size_t *out_len, int *out_fd);
// The same in two halves: wait on async_fs_pending_od(), then collect.
// fs_control_result() waits without limit if the answer is not in yet.
err_t fs_control_async(int fd, const void *in, size_t in_len,
                       u64 *out_request_id);
err_t fs_control_result(u64 request_id, void *out, size_t out_max,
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
// ERROR_OPERATION_NOT_SUPPORTED: the server keeps no cache; treat as success.
err_t fs_sync_once(int fd);
err_t fs_mkdir_once(int fd, const char *path, int mode);
err_t fs_unlink_once(int fd, const char *path);
err_t fs_rmdir_once(int fd, const char *path);
// Both paths on the one connection `fd`.
err_t fs_rename_once(int fd, const char *from, const char *to);
err_t fs_truncate_once(int fd, u64 length);

// ERROR_OD_HAS_NO_LSEEK if the connection has no position to move, and
// ERROR_OPERATION_NOT_SUPPORTED from a server not on libfsserver.
err_t fs_seek_once(int fd, i64 offset, int whence, u64 *out_position);

#ifdef __cplusplus
}
#endif
#endif // ASYNC_FS_H
