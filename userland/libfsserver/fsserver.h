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

// Where a getdent op puts entries, through fs_dirents_put().
struct fs_dirents {
  u8 *buf;
  size_t size;
  size_t used;
};

// False, with nothing added, once the entry does not fit.
bool fs_dirents_put(struct fs_dirents *out, u64 d_off, u32 ino,
                    const char *name, size_t name_length);

struct fs_server_buffer;
struct fs_server_entry;
struct fs_server_receive;
struct fs_server_relay;

// One client request, from the op being called until it is answered.
// libfsserver fills the inputs the op has; the op fills the outputs its op
// has. An op answers by returning the status, or returns
// ERROR_COMPLETES_LATER and calls fs_server_complete() itself, during its
// call or after.
struct fs_server_request {
  int connection;

  // OPEN, MKDIR, UNLINK, RMDIR, RENAME, WATCH: "." and ".." collapsed and, on a
  // scoped connection, composed under the scope.
  char path[FS_PATH_MAX];
  // RENAME: where `path` goes, resolved as `path` is.
  char to[FS_PATH_MAX];
  // OPEN: O_* flags, masked by the connection's own. READ, WRITE: the
  // connection's O_* flags. MKDIR, CHMOD: the mode.
  int flags;
  // OPEN: the reader end of a connection the client created and offered, -1
  // for none. The op takes it by setting this to -1; an offer still here at
  // completion is closed.
  int offered;
  // READ, WRITE: the byte offset. A write with O_APPEND in `flags` goes at
  // the end of the file instead, and the op sets this to where it went.
  // GETDENT: the cookie, 0 for the first entry. TRUNCATE: the new length.
  u64 offset;

  // READ, GETDENT: where the answer goes, at most `count` bytes. Valid only
  // during the op's call, unless the client named an attached buffer, which
  // is valid until the request is answered. After fs_server_set_own_output()
  // for the op it is NULL instead: the op points it at bytes it keeps until
  // the request is answered.
  // WRITE, CTL: the `count` bytes the client sent, valid until the request is
  // answered.
  void *buf;
  size_t count;
  // CTL: where the answer goes, at most `out_max` bytes. As a READ's `buf`.
  void *out;
  size_t out_max;
  // READ_BUFV: the ranges of the client's buffer the answer goes to, in
  // order, as offsets from `buf`, which is the start of that buffer. At
  // most `count` bytes go in, however much the ranges hold. Valid until the
  // request is answered.
  // WRITE_BUFV: the ranges written from, one write per range.
  const struct fs_buf_range *ranges;
  size_t range_count;
  // READ_BUF, READ_BUFV, WRITE_BUF, WRITE_BUFV: what ops->buffer_attached()
  // returned for the client's buffer, NULL if nothing.
  void *buffer_ctx;
  // READ_BUF, WRITE_BUF: where in the client's buffer `buf` lies.
  size_t buffer_offset;

  // The bytes put at `buf` or `out` (READ, GETDENT, CTL) or written (WRITE).
  size_t length;
  // STAT: the answer.
  struct stat stat;
  // OPEN, CTL: an od handed to the client with the reply, -1 for none.
  // libfsserver closes it once the request is answered, sent or not; an op
  // that keeps using the od hands over a dup of it.
  int handoff;
  // WATCH: the reply channel. Answered ERROR_SUCCESS it stays open and is
  // the server's, which ends the watch if fs_server_complete() returns false.
  int listener;
  // OPEN: our end of a new connection, served from then on, -1 for none.
  // Unless the op registered it itself, it is served flat (no scope) with
  // the open's flags.
  int server;

  // libfsserver's own from here on.
  i32 op;
  // -1 for a request libfsserver makes itself and answers itself: a read of
  // `relay`.
  int reply_od;
  // FS_OP_RELAY, and each read made for it: the relay.
  struct fs_server_relay *relay;
  struct fs_server_entry *conn;
  bool at_cursor;
  // READ_BUF, WRITE_BUF: the client's buffer `buf` lies in.
  struct fs_server_buffer *transfer;
  // The output (`buf` or `out`) is the dispatch reply's data[], valid only
  // during the op's call.
  bool output_in_reply;
  // WRITE, CTL: the received request the input lies in, held until answered.
  struct fs_server_receive *input;
  u64 handle;
  // FS_OP_SEEK from the end: the stat op is asked, with `offset` the distance.
  bool seek_end;
  struct fs_server_request *next_free;
};

// Answers a request whose op returned ERROR_COMPLETES_LATER, and ends it: the
// op must not touch `r` afterwards. False means the client stopped waiting
// and nothing was delivered, so what the reply carried must not count as
// consumed.
bool fs_server_complete(struct fs_server_request *r, err_t status);

// Each op returns the status of its answer, or ERROR_COMPLETES_LATER when it
// keeps `r` and answers through fs_server_complete(). A NULL op is
// ERROR_OPERATION_NOT_SUPPORTED.
struct fs_server_ops {
  // On success sets r->handoff to the od the client gets, and r->server to
  // our end when that is a new connection. A new connection is usually the
  // one r->offered holds, with r->handoff left -1: the client already holds
  // its end.
  err_t (*open)(struct fs_server_request *r);

  // A read waiting for data that may never come must not park on an
  // O_NONBLOCK connection (fs_server_current_oflags()): it answers
  // ERROR_READ_WOULD_BLOCK at once instead. Waiting on a device is not that.
  err_t (*read)(struct fs_server_request *r);
  // FS_OP_READ_BUFV: a read into r->ranges. Optional, may be NULL: the
  // client is told ERROR_OPERATION_NOT_SUPPORTED and reads range by range.
  err_t (*read_bufv)(struct fs_server_request *r);
  // Same O_NONBLOCK rule, with ERROR_WRITE_WOULD_BLOCK.
  // ERROR_BACKEND_QUEUE_FULL needs the connection's FS_POLL_OUT off by the
  // time the op returns: the client is told to send again when it turns on.
  err_t (*write)(struct fs_server_request *r);
  // FS_OP_WRITE_BUFV: one write per range of r->ranges. Optional.
  err_t (*write_bufv)(struct fs_server_request *r);
  void (*close)(int connection); // optional, may be NULL

  // FS_OP_CTL, in this server's own protocol. Same O_NONBLOCK rule, with
  // ERROR_CTL_WOULD_BLOCK.
  err_t (*ctl)(struct fs_server_request *r);

  // Puts the entries from cookie r->offset on into r->buf, until none are
  // left or fs_dirents_put() refuses one; each d_off is the cookie after it.
  // An entry present for the whole listing is listed exactly once.
  // ERROR_NOT_A_DIRECTORY for a connection that is not one. libfsserver
  // turns success with no entries into ERROR_END_OF_DIRECTORY.
  err_t (*getdent)(struct fs_server_request *r);

  // Puts the answer in r->stat. Also asked for a SEEK_END, with r->op
  // FS_OP_SEEK.
  err_t (*stat)(struct fs_server_request *r);

  // FS_OP_SYNC: must not answer until everything already acknowledged is on
  // the backing device. Clients treat NULL as success.
  err_t (*sync)(struct fs_server_request *r);

  // Never reached on a read-only connection. A new path-taking op must
  // resolve through request_path() as these do; one wired straight through
  // escapes its scope.
  err_t (*mkdir)(struct fs_server_request *r);
  err_t (*unlink)(struct fs_server_request *r);
  err_t (*rmdir)(struct fs_server_request *r);
  err_t (*rename)(struct fs_server_request *r);

  // Never reached on a connection without write access.
  err_t (*truncate)(struct fs_server_request *r);
  err_t (*chmod)(struct fs_server_request *r);

  // Never reached on a connection without read access.
  err_t (*watch)(struct fs_server_request *r);

  // A client made the first `length` bytes of shared-memory object `shm` a
  // buffer. What this returns comes back as r->buffer_ctx on every transfer
  // in that buffer, and to buffer_detached() once the buffer has ended and
  // no transfer in it is left. NULL: the server leaves the buffer alone, and
  // buffer_detached() is not called for it. `shm` stays libfsserver's.
  // Optional, both or neither.
  void *(*buffer_attached)(int shm, size_t length);
  void (*buffer_detached)(void *ctx);
};

// For FS_OP_READ, FS_OP_GETDENT or FS_OP_CTL: the op's output pointer (`buf`,
// or a CTL's `out`) arrives NULL, and the op brings its own bytes. Needed by
// an op that answers after its call returns, since without this the pointer
// is valid only during the call.
void fs_server_set_own_output(i32 op);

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
// `buf` inside the client's buffer. Their count, and the bytes of all of a
// READ_BUFV's or WRITE_BUFV's ranges, are cut to FS_DATA_MAX, as
// every other request's is, unless the server raises that here; an op may
// still transfer less than it was asked for.
void fs_server_set_transfer_max(size_t max);

// What a READ or WRITE offset means on this server's connections.
enum fs_server_offsets {
  // Passed to the ops as sent, and FS_OP_SEEK is refused.
  FS_SERVER_OFFSETS_UNSPECIFIED,
  // The ops honour it, so every connection has a position FS_OP_SEEK can
  // move. A request at FS_OFFSET_CURSOR that is answered later stalls its
  // connection until fs_server_complete(). Only such a server takes
  // FS_OP_RELAY.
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
// Connection `to` also holds `from`'s buffer `handle`, under the same handle.
// False if either connection is unknown or `from` does not hold `handle`.
bool fs_server_inherit_buffer(int from, int to, u64 handle);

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
