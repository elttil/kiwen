// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef FSSERVER_H
#define FSSERVER_H
#include <dirent.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/fsproto.h>
#include <sys/stat.h>
#include <typedefs.h>

// Where ops->getdent puts entries, through fs_dirents_put().
struct fs_dirents {
  u8 *buf;
  size_t size;
  size_t used;
};

// False, with nothing added, once the entry does not fit.
bool fs_dirents_put(struct fs_dirents *out, u64 d_off, u32 ino,
                    const char *name, size_t name_length);

struct fs_server_ops {
  // `path` has "." and ".." collapsed and, on a scoped connection, is
  // composed under the scope; `flags` is masked by the connection's own.
  //
  // On success sets *out_client (attached to the reply) and
  // *out_server (our end, which the dispatch loop then serves), or -1
  // for the latter when handing out an od that is not a new connection.
  // A new connection is the one fs_server_take_offered() returns, with
  // *out_client left -1: the client already holds its end.
  //
  // ERROR_OPEN_WOULD_BLOCK hands request_id/reply to the callee, which
  // completes the open later with fs_server_reply().
  err_t (*open)(int connection, const char *path, int flags, int *out_client,
                int *out_server, u64 request_id, int reply);

  // ERROR_READ_WOULD_BLOCK hands request_id/reply to the callee, which
  // replies later with fs_server_reply(); a synchronous read ignores both.
  // A read waiting for data that may never come must not park on an
  // O_NONBLOCK connection (fs_server_current_oflags()): it replies
  // ERROR_READ_WOULD_BLOCK at once instead. Waiting on a device is not that.
  err_t (*read)(int connection, void *buf, size_t count, size_t offset,
                size_t *out_len, u64 request_id, int reply);

  // FS_OP_READ_INTO; count == 0 means offset to EOF. Takes `shm` whatever
  // it returns. Success is always deferred, completed with
  // fs_server_reply()'s NULL/n form. Optional, and clients fall back to
  // .read.
  err_t (*read_into)(int connection, int shm, size_t count, size_t offset,
                     u64 request_id, int reply);
  // Deferred like .read, via ERROR_WRITE_WOULD_BLOCK, with the same
  // O_NONBLOCK rule; the byte count goes in fs_server_reply()'s `length`.
  err_t (*write)(int connection, const void *buf, size_t count, size_t offset,
                 size_t *out_len, u64 request_id, int reply);
  void (*close)(int connection); // optional, may be NULL

  // FS_OP_CTL, in this server's own protocol. *out_od starts at -1; an
  // od stored there is attached to the reply and then closed, so
  // ownership passes with it. Optional (NULL ->
  // ERROR_OPERATION_NOT_SUPPORTED). Deferred like .read, via
  // ERROR_CTL_WOULD_BLOCK, with the same O_NONBLOCK rule; an od given to
  // fs_server_reply() stays the callee's to close.
  err_t (*ctl)(int connection, const void *in, size_t in_len, void *out,
               size_t out_max, size_t *out_len, int *out_od, u64 request_id,
               int reply);

  // Puts the entries from `cookie` on, until none are left or
  // fs_dirents_put() refuses one; each d_off is the cookie after it, and 0
  // is the first entry. An entry present for the whole listing is listed
  // exactly once. ERROR_END_OF_DIRECTORY when it put none, or
  // ERROR_NOT_A_DIRECTORY for a connection that is not one. Optional.
  err_t (*getdent)(int connection, u64 cookie, struct fs_dirents *out);

  // Optional.
  err_t (*stat)(int connection, struct stat *out);

  // FS_OP_SYNC: must not return until everything already acknowledged
  // is on the backing device. Optional; clients treat NULL as success.
  err_t (*sync)(int connection);

  // `path` resolved as .open's is; never reached on a read-only
  // connection. Optional. A new path-taking op must resolve in
  // try_handle_one() alongside these; one wired straight through escapes.
  err_t (*mkdir)(int connection, const char *path, int mode);
  err_t (*unlink)(int connection, const char *path);
  err_t (*rmdir)(int connection, const char *path);
  err_t (*rename)(int connection, const char *from, const char *to);

  // Never reached on a connection without write access. Optional.
  err_t (*truncate)(int connection, u64 length);
};

// Never returns. `poll` (may be NULL) runs once per loop iteration, and
// passing one bounds each wait to 10ms instead of blocking indefinitely.
void fs_server_run(int *channels, size_t num_channels,
                   const struct fs_server_ops *ops, void (*poll)(void));

// fs_server_run() decomposed, for a caller that owns its loop: init once,
// then fs_server_wait() (-1 = no timeout) and fs_server_dispatch() in
// pairs. A second wait before dispatching discards the first batch.
bool fs_server_init(int *channels, size_t num_channels,
                    const struct fs_server_ops *ops);
void fs_server_wait(i32 timeout_ms);
void fs_server_dispatch(void);

// Completes a deferred request, exactly once; closes reply. NULL/n
// completes a write or a READ_INTO of n bytes, uncapped. `attached` is an
// open's od, else -1. False means the client stopped waiting and nothing
// was delivered, so whatever the reply carried must not count as consumed.
bool fs_server_reply(u64 request_id, int reply, err_t status, const void *data,
                     size_t length, int attached);

// Inside ops->open only: the reader end of the connection the client
// created and offered, now the caller's, or -1 if it offered none or it
// was already taken. An offer nobody takes is closed after ops->open.
int fs_server_take_offered(void);

// Calls on_ready(od) once when `od` is readable, then stops watching it.
// The caller keeps ownership of `od`. Usable before fs_server_run().
// False means `od` is not watched; a self-re-arming caller has to retry.
bool fs_server_watch_od(int od, void (*on_ready)(int od));

// No-op if `od` is not watched.
void fs_server_unwatch_od(int od);

// The FS_POLL_* set that holds for client connection `od`, which FS_OP_POLL
// answers from. Answers every parked poll the new set satisfies.
void fs_server_set_ready(int od, u32 ready);

// The set for every connection never given its own; IN|OUT for a server of
// regular files. Without either, FS_OP_POLL is ERROR_OPERATION_NOT_SUPPORTED,
// so a client is told rather than guessing.
void fs_server_set_default_ready(u32 ready);

// FS_OP_READ_BUF and FS_OP_WRITE_BUF reach ops->read and ops->write with
// `buf` inside the client's buffer, and a deferred read's fs_server_reply()
// data is copied there instead of sent. Their count is cut to FS_DATA_MAX,
// as every other request's is, unless the server raises that here; an op
// may still transfer less than it was asked for.
void fs_server_set_transfer_max(size_t max);

// Says ops->write never answers ERROR_WRITE_WOULD_BLOCK, which lets one
// FS_OP_WRITEV_BUF request run it once per region. Without this only the
// request's first region is written.
void fs_server_set_write_batching(bool enabled);

// A read that never waits: false when `connection` has nothing to give right
// now. With one, an FS_OP_READV_BUF request fills more than its first region.
void fs_server_set_try_read(bool (*try_read)(int connection, void *buf,
                                             size_t count, size_t *out_len));

// What a READ or WRITE offset means on this server's connections.
enum fs_server_offsets {
  // Passed to the ops as sent, and FS_OP_SEEK is refused.
  FS_SERVER_OFFSETS_UNSPECIFIED,
  // The ops honour it, so every connection has a position FS_OP_SEEK can
  // move. A request at FS_OFFSET_CURSOR that is answered later stalls its
  // connection until fs_server_reply().
  FS_SERVER_OFFSETS_SEEKABLE,
  // A pipe, socket or terminal: anything but FS_OFFSET_CURSOR is
  // ERROR_OD_HAS_NO_LSEEK, and the ops see offset 0.
  FS_SERVER_OFFSETS_STREAM,
};
void fs_server_set_offsets(enum fs_server_offsets offsets);

// Serves `od` as a client connection minted outside ops->open. Same as
// fs_server_add_client_under(od, NULL, O_RDWR); false means not served.
bool fs_server_add_client(int od);

// fs_server_add_client() that also attaches the server's own state for
// this connection, so its ops never look the od up. `oflags` as in
// fs_server_add_client_under(); an ops->open that registers its own
// server od this way should pass the `flags` it was given.
bool fs_server_add_client_ctx(int od, int oflags, void *ctx, int ctx_type);

// The ctx/ctx_type of the connection whose request is being dispatched,
// NULL/0 if it was registered without one. Valid only inside an ops
// callback, ops->close included.
void *fs_server_current_ctx(int *out_type);

// The oflags of that same connection. Only O_NONBLOCK changes after
// registration, through FS_OP_SETFL.
int fs_server_current_oflags(void);

// Connection `to` also holds every buffer `from` holds now, under the same
// handles. A buffer lasts until its last holder detaches it or closes.
void fs_server_inherit_buffers(int from, int to);

// While held, `od`'s requests wait in its channel undispatched, and its
// readiness and parked polls are kept. A held connection's EOF waits too.
void fs_server_hold_client(int od, bool hold);

// Stops serving a connection the server closes itself, rather than one
// that ended at EOF. Must come before the close: the od number can be
// handed out again at once, and a stale entry still matches it.
void fs_server_remove_client(int od);

// NULL `scope`: ops sees paths uncomposed and resolves them against an
// identity it tracks itself. Non-NULL (including "")
// composes every path under it, so nothing above it can be named; a
// subtree view must be registered here before ops->open returns it, or
// the dispatch loop makes it flat. `oflags` masks every open beneath
// this connection, and a read-only one refuses every mutating op.
bool fs_server_add_client_under(int od, const char *scope, int oflags);

#endif // FSSERVER_H
