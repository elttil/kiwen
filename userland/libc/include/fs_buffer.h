// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef FS_BUFFER_H
#define FS_BUFFER_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <stddef.h>
#include <sys/fsproto.h>
#include <typedefs.h>

// Memory shared with the server behind one connection: the server reads a
// resource's bytes straight into it and writes them straight out of it, so
// they never travel in a message. The caller decides what lies where in it.
struct fs_buffer {
  // The caller's, and it stays open until fs_buffer_close().
  int connection;
  int shm;
  // What fs_read_buf_async() and fs_write_buf_async() take.
  u64 handle;
  // Our mapping of it.
  u8 *base;
  size_t length;
};

// Creates `length` bytes of shared memory charged to `allocator`, maps it
// here and attaches it to `connection`. Every page of it is backed from then
// on. It never grows.
err_t fs_buffer_open(struct fs_buffer *b, int connection, int allocator,
                     size_t length);
// Detaches, unmaps and closes the memory. Not `connection`.
void fs_buffer_close(struct fs_buffer *b);
// fs_buffer_close() that hands the memory's od to the caller instead of
// closing it, for a caller that passes the bytes on, such as to an exec.
int fs_buffer_take(struct fs_buffer *b);

// The resource's bytes [offset, offset + count) to b->base + at. Waits
// without limit, and asks again for what a reply falls short of, so
// *out_n < count is the end of the resource; on a pipe or socket that means
// waiting for all of `count`. `offset` may be FS_OFFSET_CURSOR. On an error
// *out_n is what arrived before it.
err_t fs_buffer_read(struct fs_buffer *b, size_t at, size_t count, u64 offset,
                     size_t *out_n);
// The `count` bytes the caller put at b->base + at, to the resource at
// `offset`. As fs_buffer_read(), with *out_n < count only when the server
// takes no more.
err_t fs_buffer_write(struct fs_buffer *b, size_t at, size_t count, u64 offset,
                      size_t *out_n);

// One transfer sent and not waited for.
struct fs_buffer_request {
  // Readable once the reply is in; fs_buffer_result() closes it.
  int reply_od;
  // Bytes asked for.
  size_t count;
};

// The resource's bytes [offset, offset + count) to b->base + at. One
// request, not asked again: the reply may fall short of `count`.
err_t fs_buffer_read_async(struct fs_buffer *b, size_t at, size_t count,
                           u64 offset, struct fs_buffer_request *out);
// The `count` bytes at b->base + at to the resource at `offset`. One
// request, not asked again: the server may take less than `count`.
err_t fs_buffer_write_async(struct fs_buffer *b, size_t at, size_t count,
                            u64 offset, struct fs_buffer_request *out);
// The resource's bytes from `offset` on to `n` ranges of `b`: ranges[0]
// first, then ranges[1], and so on. One request, not asked again: the reply
// may end inside any range. One range is a plain FS_OP_READ_BUF; more are
// one FS_OP_READ_BUFV, which a server may answer with
// ERROR_OPERATION_NOT_SUPPORTED.
err_t fs_buffer_readv_async(struct fs_buffer *b,
                            const struct fs_buf_range *ranges, size_t n,
                            u64 offset, struct fs_buffer_request *out);
// fs_buffer_write_async() of `n` ranges, one write per range. One range is
// a plain FS_OP_WRITE_BUF, which every server takes.
err_t fs_buffer_writev_async(struct fs_buffer *b,
                             const struct fs_buf_range *ranges, size_t n,
                             u64 offset, struct fs_buffer_request *out);
// Waits for the reply to `q` and closes its reply od. *out_n is the bytes
// moved; a reply claiming more than was asked for is an error.
err_t fs_buffer_result(struct fs_buffer_request *q, size_t *out_n);

// From here until `fd` closes, read() and pread() on it go through
// `read_length` bytes of shared memory and write() and pwrite() through
// `write_length`, both charged to `allocator`. A direction given 0 stays as
// it was. A transfer larger than its direction's length goes in pieces of
// it. ERROR_INVALID_ARGUMENT for an `fd` that already has one.
//
// The buffer is this process's: a forked child's `fd` is back to messages,
// and so is every fd after close_all_except(). No thread may be inside
// read() or write() on `fd` while another closes it.
err_t fs_buffer_use(int fd, int allocator, size_t read_length,
                    size_t write_length);

#ifdef __cplusplus
}
#endif
#endif // FS_BUFFER_H
