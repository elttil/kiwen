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
#include <typedefs.h>

// Wire protocol for "open/read/write served over a channel" - the shape
// every IPC filesystem-like service speaks. Fits well inside
// IPC_MAX_MSG_SIZE (see kernel/channel.h).
//
// OPEN's reply may carry an attached fd (the fast path: a real kernel
// capability the client uses directly from then on, e.g. mmap-able BAR
// memory) OR no attached fd (the logical path: every subsequent READ/
// WRITE for reply.handle goes back over this same channel, e.g. PCI
// config access, which always needs the server's own privilege anyway).

#define FS_PATH_MAX 192
// Bumped from 192 once channels moved to a ring-buffer backing (see
// fs/channel.c) instead of fixed 256-byte message slots - at 192
// bytes/round-trip, pulling a whole driver binary off disk (ahcid,
// ps2d, ...) cost hundreds of round trips. Sized to leave comfortable
// headroom under IPC_MAX_MSG_SIZE (32KiB) for the rest of fs_reply's
// fields; fs_request's union is sized by whichever of FS_PATH_MAX/
// FS_DATA_MAX is larger, so this does grow a plain OPEN request's
// on-the-wire size too - an accepted tradeoff for WRITE needing the
// same round-trip reduction READ gets.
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
  // to sizeof(struct stat). ERROR_OD_HAS_NO_STAT if this server does not
  // implement it (see fs_server_ops.stat).
  FS_OP_STAT = 6,
  // FS_OP_READ into the shared-memory object attached after the reply
  // channel, from its start, instead of into reply.data. arg == 0 reads
  // to EOF. A read longer than the object is ERROR_BUFFER_TOO_SMALL with
  // nothing written. The server backs only what it writes, on the
  // object's allocator. Optional (ERROR_OPERATION_NOT_SUPPORTED); callers
  // fall back to FS_OP_READ on any error.
  FS_OP_READ_INTO = 7,
  // Does not return until everything this server has accepted is on
  // its backing device. A server that caches writes (ext2fsd holds
  // dirty blocks and flushes them on a timer) acknowledges a write as
  // soon as it owns the bytes, so without this there is no way for a
  // caller to find out when they are actually durable. No payload in
  // either direction; path/offset/arg are all ignored.
  //
  // Optional (ERROR_OPERATION_NOT_SUPPORTED if unimplemented, same
  // convention as .getdent/.stat/.read_into) - a server with no cache
  // has nothing to do and a caller should treat that as success, since
  // "nothing is pending" is exactly what it asked to be true.
  FS_OP_SYNC = 8,
  // Namespace mutation, by path relative to the connection - the same
  // path form FS_OP_OPEN takes, not a handle. mode is in `arg` for
  // MKDIR and ignored for the other two.
  //
  // These are separate ops rather than flags on OPEN because none of
  // them hands back a channel: there is nothing to read or write
  // afterwards, only a status. Optional per server
  // (ERROR_OPERATION_NOT_SUPPORTED when unimplemented).
  FS_OP_MKDIR = 9,
  FS_OP_UNLINK = 10,
  FS_OP_RMDIR = 11,
  // A request this particular server understands and fsproto does
  // not: data[] carries the request, reply.data[] the answer, and
  // what is in either is agreed between a server and its clients in
  // that server's own protocol header the way gfxproto.h and
  // audioproto.h already do. `arg` is the request length.
  //
  // A separate op rather than a named sub-resource for the same
  // reason MKDIR/UNLINK/RMDIR are: nothing is handed back to read or
  // write afterwards, only an answer. And on the *same connection* as
  // the data it concerns, so it is ordered against it - a terminal
  // being told to clear has to take effect after what was printed
  // before it, which a second channel could not guarantee.
  //
  // Optional (ERROR_OPERATION_NOT_SUPPORTED when unimplemented, same
  // convention as .getdent/.stat/.read_into), which is also how a
  // caller tells a terminal from a file: ask, and a file says no.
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
  u64 request_id; // client-generated, opaque to the server, echoed back
                  // verbatim - lets a caller have multiple requests
                  // outstanding on one connection and match replies to
                  // them. Relies on the server replying in request
                  // order for now (true of fs_server_run's single-
                  // threaded dispatch loop); out-of-order stashing is a
                  // deliberately deferred follow-up, not yet needed.
  int op;
  u64 handle; // READ/WRITE/CLOSE: which handle to operate on.
  u64 arg;    // OPEN: flags. READ: requested length. WRITE: data length.
  u64 offset; // READ/WRITE: byte offset into the resource, or
              // FS_OFFSET_CURSOR. SEEK: a signed distance. GETDENT: a
              // cookie. TRUNCATE: the length. Ignored by
              // resources that don't have one (e.g. PCI config reads
              // address registers via the path, not this field).
  union {
    char path[FS_PATH_MAX]; // OPEN only.
    u8 data[FS_DATA_MAX];   // WRITE only.
    u64 buffer_offset;      // READ_BUF and WRITE_BUF only.
  };
};

struct fs_reply {
  u64 request_id; // echoed back from the matching request.
  err_t status;
  u64 handle;           // OPEN: handle assigned for the logical path.
  u64 length;           // READ: bytes returned. WRITE: bytes written.
                        // GETDENT: bytes of records.
                        // READ_INTO: bytes written to the object, not to
                        // data[], which that op leaves unused.
  u8 data[FS_DATA_MAX]; // READ: inline payload. GETDENT: dirent records.
};

// How much of struct fs_request/fs_reply actually has to go out over
// ipc_send() for a given message: the fixed fields always do, but the
// trailing path[]/data[] union only needs the real bytes in it, not the
// full FS_PATH_MAX/FS_DATA_MAX allocation. Every send call site already
// knows how many bytes it wrote, so the right value is
// FS_REQUEST_HEADER_SIZE/FS_REPLY_HEADER_SIZE plus that.
//
// The receiving side's size checks are therefore ">= HEADER_SIZE", not
// "== sizeof(...)", so a truncated send is accepted.
#define FS_REQUEST_HEADER_SIZE offsetof(struct fs_request, data)
#define FS_REPLY_HEADER_SIZE offsetof(struct fs_reply, data)

#ifdef __cplusplus
}
#endif
#endif // SYS_FSPROTO_H
