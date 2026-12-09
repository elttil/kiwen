// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_FSPROTO_H
#define SYS_FSPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <dirent.h>
#include <error.h>
#include <stddef.h>
#include <syscalls.h>
#include <typedefs.h>

// The protocol every filesystem-like service speaks over a channel. OPEN's
// reply either attaches an od the client uses directly, or attaches none and
// later requests for reply.handle come back over the same channel.

#define FS_PATH_MAX 192
#define FS_DATA_MAX 32704

enum {
  FS_OP_OPEN = 1,
  FS_OP_READ = 2,
  FS_OP_WRITE = 3,
  FS_OP_CLOSE = 4,
  // The entries from cookie `offset` on (0 is the first), packed in
  // reply.data as FS_DIRENT_SIZE() records: at most `arg` bytes of them, but
  // always at least one. reply.length is the bytes used. Each d_off is the
  // cookie that resumes after its entry, and means nothing but that.
  // ERROR_END_OF_DIRECTORY past the last.
  FS_OP_GETDENT = 5,
  // Returns this connection's struct stat in reply.data, reply.length set
  // to sizeof(struct stat). Optional (ERROR_OPERATION_NOT_SUPPORTED).
  FS_OP_STAT = 6,
  // FS_OP_READ into the shared-memory object attached after the reply
  // channel, from its start, instead of into reply.data. arg == 0 reads
  // to EOF. A read longer than the object is ERROR_BUFFER_TOO_SMALL with
  // nothing written. The server backs only what it writes, on the
  // object's allocator. Optional (ERROR_OPERATION_NOT_SUPPORTED); callers
  // fall back to FS_OP_READ on any error.
  FS_OP_READ_INTO = 7,
  // Answered once everything this server has accepted is on its backing
  // device. No payload. Optional: a caller treats
  // ERROR_OPERATION_NOT_SUPPORTED as success, since such a server caches
  // nothing.
  FS_OP_SYNC = 8,
  // By path relative to the connection, as FS_OP_OPEN takes. mode is in
  // `arg` for MKDIR. Optional (ERROR_OPERATION_NOT_SUPPORTED).
  FS_OP_MKDIR = 9,
  FS_OP_UNLINK = 10,
  FS_OP_RMDIR = 11,
  // A request in the server's own protocol: data[] carries it, `arg` its
  // length, reply.data[] the answer. Ordered against the connection's data.
  // Optional (ERROR_OPERATION_NOT_SUPPORTED), which is how a caller tells a
  // terminal from a file.
  FS_OP_CTL = 12,
  // Readiness, without consuming anything. `arg` is the FS_POLL_* interest,
  // plus FS_POLL_WAIT to be answered only once one of them holds;
  // reply.length is the FS_POLL_* set that holds. HUP and ERR are reported
  // whether asked for or not.
  FS_OP_POLL = 13,
  // `arg` is the connection's O_NONBLOCK bit, the one status flag a server
  // sees. Answered by libfsserver, not the server's ops.
  FS_OP_SETFL = 14,
  // Moves the connection's position: `arg` is SEEK_SET/SEEK_CUR/SEEK_END and
  // `offset` an i64 relative to it. reply.length is the resulting position.
  // ERROR_OD_HAS_NO_LSEEK on a connection that has none.
  FS_OP_SEEK = 15,
  // `path` is renamed to the second path, which starts at
  // data[FS_PATH_MAX]; both resolve as MKDIR's does.
  FS_OP_RENAME = 16,
  // Sets the connection's file to `offset` bytes; what it grows by reads
  // as zeroes.
  FS_OP_TRUNCATE = 17,
  // Makes the shared-memory object attached after the reply channel a
  // buffer of this connection, the first `arg` bytes of it. reply.handle
  // names it in the ops below. The object stays the caller's, and the
  // server backs what it maps on the object's allocator.
  FS_OP_ATTACH = 18,
  // Ends buffer `handle`. Closing the connection ends all of its buffers.
  FS_OP_DETACH = 19,
  // FS_OP_READ and FS_OP_WRITE with the bytes at `buffer_offset` of buffer
  // `handle` instead of in data[]. `arg` is not capped at FS_DATA_MAX, and
  // reply.length may be less than it: the caller asks again for the rest.
  FS_OP_READ_BUF = 20,
  FS_OP_WRITE_BUF = 21,
  // Asks the server for a buffer of `arg` bytes, paid for by the allocator
  // attached after the reply channel. The reply carries the buffer's memory
  // for the caller to map, and reply.handle names it as FS_OP_ATTACH's does.
  FS_OP_GET_BUF = 22,
  // FS_OP_WRITE_BUF of `arg` regions in order, a struct fs_buf_entry each in
  // data[]. reply.length is the bytes written; when that is short of all of
  // them the caller asks again for the rest.
  FS_OP_WRITEV_BUF = 23,
  // FS_OP_READ_BUF into up to `arg` regions, a struct fs_buf_entry each in
  // data[]. It waits as a read does for the first; the rest are filled only
  // with what is already there. reply.length is how many were filled, in
  // order, and data[] holds a u32 for each: the bytes that went into it.
  FS_OP_READV_BUF = 24,
};

struct fs_buf_entry {
  u64 handle;
  u64 buffer_offset;
  u64 length;
};
_Static_assert(24 == sizeof(struct fs_buf_entry), "fs_buf_entry is ABI");

// One GETDENT record: a struct dirent cut after its name's NUL, padded so the
// next record's d_off is aligned.
#define FS_DIRENT_SIZE(name_length)                                            \
  ((offsetof(struct dirent, d_name) + (size_t)(name_length) + 1 + 7) &         \
   ~(size_t)7)

// As a READ or WRITE offset: at the connection's own position, which the
// server then advances by the bytes transferred. Everyone holding the
// connection shares that position.
#define FS_OFFSET_CURSOR (~0ull)

#define FS_POLL_IN (1 << 0)
#define FS_POLL_OUT (1 << 1)
#define FS_POLL_HUP (1 << 2)
#define FS_POLL_ERR (1 << 3)
#define FS_POLL_WAIT (1ull << 32)

struct fs_request {
  u64 request_id; // chosen by the client, echoed in the reply
  i32 op;
  u32 reserved;
  u64 handle; // READ/WRITE/CLOSE: which handle to operate on.
  u64 arg;    // OPEN: flags. READ: requested length. WRITE: data length.
  u64 offset; // READ/WRITE: byte offset into the resource, or
              // FS_OFFSET_CURSOR. SEEK: a signed distance. GETDENT: a
              // cookie. TRUNCATE: the length.
  union {
    char path[FS_PATH_MAX]; // OPEN, MKDIR, UNLINK, RMDIR, RENAME
    u8 data[FS_DATA_MAX];   // WRITE, RENAME, CTL, WRITEV_BUF, READV_BUF
    u64 buffer_offset;      // READ_BUF, WRITE_BUF
  };
};
_Static_assert(40 == offsetof(struct fs_request, path), "fs_request is ABI");
_Static_assert(40 + FS_DATA_MAX == sizeof(struct fs_request),
               "fs_request is ABI");
_Static_assert(sizeof(struct fs_request) <= IPC_MAX_MSG_SIZE,
               "one fs_request is one message");

struct fs_reply {
  u64 request_id;
  err_t status;
  u32 reserved;
  u64 handle;           // OPEN: handle assigned for the logical path.
  u64 length;           // READ: bytes returned. WRITE: bytes written.
                        // GETDENT: bytes of records.
                        // READ_INTO: bytes written to the object, not to
                        // data[], which that op leaves unused.
  u8 data[FS_DATA_MAX]; // READ: inline payload. GETDENT: dirent records.
};
_Static_assert(32 == offsetof(struct fs_reply, data), "fs_reply is ABI");
_Static_assert(32 + FS_DATA_MAX == sizeof(struct fs_reply), "fs_reply is ABI");
_Static_assert(sizeof(struct fs_reply) <= IPC_MAX_MSG_SIZE,
               "one fs_reply is one message");

// The bytes before path[]/data[]: a message is this plus the bytes of the
// union it uses, so a receiver accepts any length from this up.
#define FS_REQUEST_HEADER_SIZE offsetof(struct fs_request, data)
#define FS_REPLY_HEADER_SIZE offsetof(struct fs_reply, data)

#ifdef __cplusplus
}
#endif
#endif // SYS_FSPROTO_H
