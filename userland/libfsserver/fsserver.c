// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/kpoll.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <unistd.h>

#include "fsserver.h"

#define LOG(fmt, ...) logmsg("fsserver", fmt, ##__VA_ARGS__)

// Dumps any kpoll event that does not land on exactly one entry.
#define FS_SERVER_DIAG 0

// FS_OP_OPEN's server is the only channel try_handle_one() mints. The
// array is on the stack.
#define FS_SERVER_MAX_NEW_CHANNELS_PER_CALL 1
#define FS_SERVER_MAX_EVENTS 32
// Requests one connection gets handled per fs_server_dispatch().
#define FS_SERVER_DRAIN_MAX 32

// CLIENT entries dispatch through try_handle_one(); WATCHED ones only
// call on_ready. A POLL entry is a parked FS_OP_POLL: `od` is its reply
// channel, registered for no events, so kpoll reports only the client
// closing it.
enum { FS_SERVER_ENTRY_CLIENT, FS_SERVER_ENTRY_WATCHED, FS_SERVER_ENTRY_POLL };

#ifndef FS_SERVER_MAX_BUFFERS
#define FS_SERVER_MAX_BUFFERS 512
#endif
#define FS_SERVER_BUFFER_WORDS ((FS_SERVER_MAX_BUFFERS + 63) / 64)

struct fs_server_entry {
  bool in_use;
  int od;
  int kind;
  // KEVENT_* mask. Dispatch matches on it too, since one od can hold
  // more than one entry.
  u32 flags;
  void (*on_ready)(int od); // FS_SERVER_ENTRY_WATCHED only

  // CLIENT only. NULL means the server resolves paths on this
  // connection against an identity it tracks itself; non-NULL
  // (including "") means requests compose under it.
  char *scope;
  int oflags; // every open beneath this connection is masked by it

  // CLIENT only: the server's own state for this connection, handed back
  // by fs_server_current_ctx() while one of its requests is dispatched.
  void *ctx;
  int ctx_type;

  // CLIENT only: FS_POLL_* for FS_OP_POLL, meaningful once ready_set.
  u32 ready;
  bool ready_set;
  bool held;

  // CLIENT only. cursor_reply is the reply od of a deferred request at
  // FS_OFFSET_CURSOR, -1 for none. Until it is answered nothing else on
  // the connection may be dispatched: the next request's offset is unknown.
  u64 position;
  int cursor_reply;
  bool cursor_parked; // unregistered from kpoll for that reason

  // CLIENT only: bit n set while this connection holds g_buffers[n].
  u64 buffers[FS_SERVER_BUFFER_WORDS];

  // POLL only.
  int poll_connection;
  u64 poll_request_id;
  u32 poll_events;
};

// kpoll can echo an entry's address after it is removed, so an entry is
// never freed; removal only clears in_use.
static struct fs_server_entry **g_entries;
static int g_entries_cap;
// Highest index ever used, +1, and the bound of every scan. Monotonic:
// freed slots below it are reused.
static int g_entries_high_water = 0;
// Lazy, so fs_server_watch_od() works before fs_server_run() starts.
static int g_kpoll_od = -1;

static bool ensure_kpoll_od(void) {
  if (-1 != g_kpoll_od) {
    return true;
  }
  int kpoll_od;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_kpoll_create(&kpoll_od))) {
    LOG("kpoll_create failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  g_kpoll_od = (int)kpoll_od;
  return true;
}

static struct fs_server_entry *entry_slot(void) {
  for (int i = 0; i < g_entries_high_water; i++) {
    if (!g_entries[i]->in_use) {
      return g_entries[i];
    }
  }
  if (g_entries_high_water == g_entries_cap) {
    int cap = g_entries_cap ? 2 * g_entries_cap : 16;
    struct fs_server_entry **grown =
        realloc(g_entries, (size_t)cap * sizeof(*grown));
    if (!grown) {
      return NULL;
    }
    g_entries = grown;
    g_entries_cap = cap;
  }
  struct fs_server_entry *e = malloc(sizeof(*e));
  if (!e) {
    return NULL;
  }
  g_entries[g_entries_high_water++] = e;
  return e;
}

static struct fs_server_entry *add_entry(int od, int kind,
                                         void (*on_ready)(int od), u32 flags,
                                         const char *scope, int oflags,
                                         void *ctx, int ctx_type) {
  if (!ensure_kpoll_od()) {
    return NULL;
  }
#if FS_SERVER_DIAG
  for (int k = 0; k < g_entries_high_water; k++) {
    if (g_entries[k]->in_use && g_entries[k]->od == od) {
      logmsg("fsserver",
             "DIAG collide: adding od=%d kind=%d over existing "
             "[%d] kind=%d\n",
             od, kind, k, g_entries[k]->kind);
    }
  }
#endif
  struct fs_server_entry *e = entry_slot();
  if (!e) {
    LOG("add_entry: growing the table past %d entries failed: %s (errno "
        "%d), dropping od=%d kind=%d\n",
        g_entries_high_water, strerror(errno), errno, od, kind);
    return NULL;
  }
  *e = (struct fs_server_entry){
      .in_use = true,
      .od = od,
      .kind = kind,
      .flags = flags,
      .on_ready = on_ready,
      .oflags = oflags,
      .ctx = ctx,
      .ctx_type = ctx_type,
      .cursor_reply = -1,
      .poll_connection = -1,
  };
  if (scope) {
    e->scope = strdup(scope);
    if (!e->scope) {
      LOG("add_entry: no memory for scope of od=%d\n", od);
      e->in_use = false;
      return NULL;
    }
  }

  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = od;
  ev.mod = KEVENT_ADD_OD;
  ev.flags = flags;
  // Echoed back on every event, so dispatch finds the entry directly.
  ev.object = e;
  // NULL nchanges: apply the change without waiting.
  err_t err;
  if (ERROR_SUCCESS != (err = kpoll(g_kpoll_od, &ev, 1, NULL, 0))) {
    LOG("add_entry: registering od=%d failed: %s (%d), mod=%u\n", od,
        error_name(err), err, (unsigned)ev.mod);
    e->in_use = false;
    free(e->scope);
    e->scope = NULL;
    e->ctx = NULL;
    return NULL;
  }
  return e;
}

// Removes every entry for `od`, not just the first: KEVENT_DEL_OD
// tears down every listener on that od in one call, so a surviving row
// would be stale and never fire again.
static void polls_answer(int connection, u32 ready);
static void buffers_drop(const u64 *held);

static bool buffer_held(const u64 *held, u64 id) {
  return 0 != (held[id / 64] & ((u64)1 << (id % 64)));
}

static int g_cursors_in_flight;

static void remove_entry(int od) {
  bool found = false;
  bool was_client = false;
  u64 held[FS_SERVER_BUFFER_WORDS] = {0};
  for (int i = 0; i < g_entries_high_water; i++) {
    struct fs_server_entry *e = g_entries[i];
    if (!e->in_use || e->od != od) {
      continue;
    }
    e->in_use = false;
    for (int w = 0; w < FS_SERVER_BUFFER_WORDS; w++) {
      held[w] |= e->buffers[w];
      e->buffers[w] = 0;
    }
    if (-1 != e->cursor_reply) {
      e->cursor_reply = -1;
      g_cursors_in_flight--;
    }
    free(e->scope);
    e->scope = NULL;
    e->ctx = NULL;
    was_client |= FS_SERVER_ENTRY_CLIENT == e->kind;
    found = true;
  }
  if (!found) {
    return;
  }

  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = od;
  ev.mod = KEVENT_DEL_OD;
  kpoll(g_kpoll_od, &ev, 1, NULL, 0);

  if (was_client) {
    buffers_drop(held);
    polls_answer(od, FS_POLL_HUP);
  }
}

// A connection's buffer, named to its client by its index here.
struct fs_server_buffer {
  bool in_use;
  // Ended with transfers still in flight; released when the last finishes.
  bool ended;
  // Connections with its bit in their `buffers`; the last one ends it.
  u32 holders;
  int shm;
  u8 *base;
  size_t length;
  u32 in_flight;
};
static struct fs_server_buffer g_buffers[FS_SERVER_MAX_BUFFERS];

// A READ_BUF or WRITE_BUF not yet answered, found by its reply od.
struct fs_server_transfer {
  int reply_od;
  struct fs_server_buffer *buffer;
  u8 *at;
  size_t max;
  // An FS_OP_READV_BUF's first region: answered as one region filled.
  bool vectored;
};
static struct fs_server_transfer *g_transfers;
static size_t g_transfer_count;
static size_t g_transfer_cap;

static size_t g_transfer_max = FS_DATA_MAX;

void fs_server_set_transfer_max(size_t max) {
  g_transfer_max = max;
}

static bool g_write_batching;

void fs_server_set_write_batching(bool enabled) {
  g_write_batching = enabled;
}

static bool (*g_try_read)(int connection, void *buf, size_t count,
                          size_t *out_len);

void fs_server_set_try_read(bool (*try_read)(int connection, void *buf,
                                             size_t count, size_t *out_len)) {
  g_try_read = try_read;
}

static void buffer_release(struct fs_server_buffer *b) {
  (void)sa_munmap(b->base, b->length);
  close(b->shm);
  b->in_use = false;
}

static void buffer_end(struct fs_server_buffer *b) {
  if (b->in_flight > 0) {
    b->ended = true;
    return;
  }
  buffer_release(b);
}

static void buffer_unhold(struct fs_server_buffer *b) {
  if (0 == --b->holders) {
    buffer_end(b);
  }
}

static void buffers_drop(const u64 *held) {
  for (int i = 0; i < FS_SERVER_MAX_BUFFERS; i++) {
    if (buffer_held(held, (u64)i)) {
      buffer_unhold(&g_buffers[i]);
    }
  }
}

// Takes `shm` on success only.
static err_t buffer_attach(struct fs_server_entry *conn, int shm, u64 length,
                           u64 *out_id) {
  if (0 == length) {
    return ERROR_INVALID_ARGUMENT;
  }
  for (int i = 0; i < FS_SERVER_MAX_BUFFERS; i++) {
    struct fs_server_buffer *b = &g_buffers[i];
    if (b->in_use) {
      continue;
    }
    void *base;
    TRY(sa_mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0,
                &base));
    b->in_use = true;
    b->ended = false;
    b->holders = 1;
    conn->buffers[i / 64] |= (u64)1 << (i % 64);
    b->shm = shm;
    b->base = base;
    b->length = length;
    b->in_flight = 0;
    *out_id = (u64)i;
    return ERROR_SUCCESS;
  }
  return ERROR_EXHAUSTED;
}

static struct fs_server_buffer *buffer_find(const struct fs_server_entry *conn,
                                           u64 id) {
  if (id >= FS_SERVER_MAX_BUFFERS || !buffer_held(conn->buffers, id)) {
    return NULL;
  }
  return &g_buffers[id];
}

// The buffer and address a READ_BUF or WRITE_BUF names, false unless all of
// [buffer_offset, buffer_offset + arg) lies inside it.
static bool buffer_range(const struct fs_server_entry *conn,
                         const struct fs_request *req, size_t body_len,
                         struct fs_server_buffer **out_buffer, u8 **out_at) {
  struct fs_server_buffer *b = buffer_find(conn, req->handle);
  if (!b || body_len < sizeof(req->buffer_offset) ||
      req->buffer_offset > b->length ||
      req->arg > b->length - req->buffer_offset) {
    return false;
  }
  *out_buffer = b;
  *out_at = b->base + req->buffer_offset;
  return true;
}

// The buffer, address and length a region of a vectored request names, false
// unless all of it lies inside a buffer `conn` holds.
static bool entry_range(const struct fs_server_entry *conn,
                        const struct fs_buf_entry *entry,
                        struct fs_server_buffer **out_buffer, u8 **out_at,
                        size_t *out_len) {
  struct fs_server_buffer *b = buffer_find(conn, entry->handle);
  if (!b || entry->buffer_offset > b->length ||
      entry->length > b->length - entry->buffer_offset) {
    return false;
  }
  *out_buffer = b;
  *out_at = b->base + entry->buffer_offset;
  *out_len = entry->length < g_transfer_max ? entry->length : g_transfer_max;
  return true;
}

static bool transfer_begin(struct fs_server_buffer *b, int reply_od, u8 *at,
                           size_t max, bool vectored) {
  if (g_transfer_count == g_transfer_cap) {
    size_t cap = g_transfer_cap ? 2 * g_transfer_cap : 32;
    struct fs_server_transfer *grown =
        realloc(g_transfers, cap * sizeof(*grown));
    if (!grown) {
      return false;
    }
    g_transfers = grown;
    g_transfer_cap = cap;
  }
  g_transfers[g_transfer_count++] = (struct fs_server_transfer){
      .reply_od = reply_od,
      .buffer = b,
      .at = at,
      .max = max,
      .vectored = vectored};
  b->in_flight++;
  return true;
}

// Ends the transfer answered on `reply_od`, false if there is none. `data`,
// if not NULL, is copied to where the transfer's bytes go; *length is
// clamped to what the request allowed.
static bool transfer_finish(int reply_od, const void *data, size_t *length,
                            bool *out_vectored) {
  for (size_t i = 0; i < g_transfer_count; i++) {
    if (g_transfers[i].reply_od != reply_od) {
      continue;
    }
    struct fs_server_transfer t = g_transfers[i];
    g_transfers[i] = g_transfers[--g_transfer_count];
    if (*length > t.max) {
      *length = t.max;
    }
    if (data && *length > 0) {
      memcpy(t.at, data, *length);
    }
    if (0 == --t.buffer->in_flight && t.buffer->ended) {
      buffer_release(t.buffer);
    }
    if (out_vectored) {
      *out_vectored = t.vectored;
    }
    return true;
  }
  return false;
}

static u32 g_default_ready;
static bool g_default_ready_set;

void fs_server_set_default_ready(u32 ready) {
  g_default_ready = ready;
  g_default_ready_set = true;
}

static bool client_reports_ready(const struct fs_server_entry *conn) {
  return conn->ready_set || g_default_ready_set;
}

static u32 client_ready(const struct fs_server_entry *conn) {
  return conn->ready_set ? conn->ready : g_default_ready;
}

// Answers and drops every poll parked on `connection` that `ready` satisfies.
static void polls_answer(int connection, u32 ready) {
  for (int i = 0; i < g_entries_high_water; i++) {
    struct fs_server_entry *e = g_entries[i];
    if (!e->in_use || FS_SERVER_ENTRY_POLL != e->kind ||
        e->poll_connection != connection) {
      continue;
    }
    u32 revents = ready & (e->poll_events | FS_POLL_HUP | FS_POLL_ERR);
    if (0 == revents) {
      continue;
    }
    int reply = e->od;
    u64 request_id = e->poll_request_id;
    remove_entry(reply);
    fs_server_reply(request_id, reply, ERROR_SUCCESS, NULL, revents, -1);
  }
}

// False means nothing was parked, and the caller still owns `reply`.
static bool poll_park(int connection, u64 request_id, int reply, u32 events) {
  struct fs_server_entry *e = add_entry(reply, FS_SERVER_ENTRY_POLL, NULL, 0,
                                        NULL, O_RDWR, NULL, 0);
  if (!e) {
    return false;
  }
  e->poll_connection = connection;
  e->poll_request_id = request_id;
  e->poll_events = events;
  return true;
}

static struct fs_server_entry *find_client(int od);

static bool client_listen(struct fs_server_entry *conn, bool listen) {
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = conn->od;
  ev.mod = listen ? KEVENT_ADD_OD : KEVENT_DEL_OD;
  ev.flags = conn->flags;
  ev.object = conn;
  err_t e;
  if (ERROR_SUCCESS != (e = kpoll(g_kpoll_od, &ev, 1, NULL, 0))) {
    LOG("listen od=%d %d failed: %s (%d)\n", conn->od, (int)listen,
        error_name(e), e);
    return false;
  }
  return true;
}

void fs_server_hold_client(int od, bool hold) {
  struct fs_server_entry *conn = find_client(od);
  if (!conn || hold == conn->held) {
    return;
  }
  if (!conn->cursor_parked && !client_listen(conn, !hold)) {
    return;
  }
  conn->held = hold;
}

static enum fs_server_offsets g_offsets;

void fs_server_set_offsets(enum fs_server_offsets offsets) {
  g_offsets = offsets;
}

// False for an explicit offset on a stream. *out is what the op runs at.
static bool request_offset(const struct fs_server_entry *conn, u64 sent,
                           bool *at_cursor, u64 *out) {
  *at_cursor = FS_OFFSET_CURSOR == sent;
  if (FS_SERVER_OFFSETS_STREAM == g_offsets) {
    *out = 0;
    return *at_cursor;
  }
  *out = *at_cursor ? conn->position : sent;
  return true;
}

// Before the op runs: a deferring op may answer from inside its own call.
static void cursor_begin(struct fs_server_entry *conn, bool at_cursor,
                         int reply_od) {
  if (at_cursor && FS_SERVER_OFFSETS_SEEKABLE == g_offsets) {
    conn->cursor_reply = reply_od;
    g_cursors_in_flight++;
  }
}

static void cursor_end(struct fs_server_entry *conn, int conn_od,
                       bool at_cursor, err_t status, size_t length) {
  if (!at_cursor || !conn->in_use || conn->od != conn_od) {
    return;
  }
  if (-1 != conn->cursor_reply) {
    conn->cursor_reply = -1;
    g_cursors_in_flight--;
  }
  if (ERROR_SUCCESS == status) {
    conn->position += length;
  }
}

static void cursor_answered(int reply_od, bool delivered, err_t status,
                            size_t length) {
  if (0 == g_cursors_in_flight) {
    return;
  }
  for (int i = 0; i < g_entries_high_water; i++) {
    struct fs_server_entry *conn = g_entries[i];
    if (!conn->in_use || conn->cursor_reply != reply_od) {
      continue;
    }
    conn->cursor_reply = -1;
    g_cursors_in_flight--;
    if (delivered && ERROR_SUCCESS == status) {
      conn->position += length;
    }
    if (conn->cursor_parked) {
      conn->cursor_parked = false;
      if (!conn->held) {
        client_listen(conn, true);
      }
    }
    return;
  }
}

void fs_server_set_ready(int od, u32 ready) {
  struct fs_server_entry *conn = find_client(od);
  if (!conn) {
    return;
  }
  conn->ready = ready;
  conn->ready_set = true;
  polls_answer(od, ready);
}

bool fs_server_watch_od(int od, void (*on_ready)(int od)) {
  return NULL != add_entry(od, FS_SERVER_ENTRY_WATCHED, on_ready, KEVENT_CAN_READ, NULL,
                   O_RDWR, NULL, 0);
}

void fs_server_unwatch_od(int od) {
  remove_entry(od);
}

void fs_server_remove_client(int od) {
  remove_entry(od);
}

bool fs_server_add_client(int od) {
  return NULL != add_entry(od, FS_SERVER_ENTRY_CLIENT, NULL, KEVENT_CAN_READ, NULL,
                   O_RDWR, NULL, 0);
}

bool fs_server_add_client_ctx(int od, int oflags, void *ctx, int ctx_type) {
  return NULL != add_entry(od, FS_SERVER_ENTRY_CLIENT, NULL, KEVENT_CAN_READ, NULL,
                   oflags, ctx, ctx_type);
}

static void *g_current_ctx;
static int g_current_ctx_type;
static int g_current_oflags;

void *fs_server_current_ctx(int *out_type) {
  if (out_type) {
    *out_type = g_current_ctx_type;
  }
  return g_current_ctx;
}

int fs_server_current_oflags(void) {
  return g_current_oflags;
}

bool fs_server_add_client_under(int od, const char *scope, int oflags) {
  char stored[FS_PATH_MAX];
  if (scope) {
    // path_join_scoped() owns the separator, so a stored scope must not
    // also end in one.
    strlcpy(stored, scope, sizeof(stored));
    size_t n = strlen(stored);
    while (n > 0 && '/' == stored[n - 1]) {
      stored[--n] = '\0';
    }
  }
  return NULL != add_entry(od, FS_SERVER_ENTRY_CLIENT, NULL, KEVENT_CAN_READ,
                   scope ? stored : NULL, oflags, NULL, 0);
}

static struct fs_server_entry *find_client(int od) {
  for (int i = 0; i < g_entries_high_water; i++) {
    struct fs_server_entry *e = g_entries[i];
    if (e->in_use && FS_SERVER_ENTRY_CLIENT == e->kind && e->od == od) {
      return e;
    }
  }
  return NULL;
}

void fs_server_inherit_buffers(int from, int to) {
  struct fs_server_entry *parent = find_client(from);
  struct fs_server_entry *child = find_client(to);
  if (!parent || !child) {
    return;
  }
  for (int i = 0; i < FS_SERVER_MAX_BUFFERS; i++) {
    if (buffer_held(parent->buffers, (u64)i) &&
        !buffer_held(child->buffers, (u64)i)) {
      g_buffers[i].holders++;
      child->buffers[i / 64] |= (u64)1 << (i % 64);
    }
  }
}

// -1 attaches nothing.
static bool reply_send(int reply_od, const void *reply, size_t length,
                       int attached_od) {
  int attached = attached_od;
  return ERROR_SUCCESS == sa_ipc_send(reply_od, reply, length, &attached,
                                      (-1 == attached_od) ? 0 : 1, NULL,
                                      TIMEOUT_IPC_DEFAULT);
}

bool fs_server_reply(u64 request_id, int reply_od, err_t status,
                     const void *data, size_t length, int attached_od) {
  static struct fs_reply reply; // ~32KB, too big for the stack
  memset(&reply, 0, sizeof(reply));
  reply.request_id = request_id;
  reply.status = status;
  size_t data_len = 0;
  bool vectored = false;
  if (g_transfer_count > 0 &&
      transfer_finish(reply_od, data, &length, &vectored)) {
    reply.length = length;
    if (vectored) {
      u32 filled = (u32)length;
      memcpy(reply.data, &filled, sizeof(filled));
      reply.length = 1;
      data_len = sizeof(filled);
    }
  } else if (data && length > 0) {
    if (length > FS_DATA_MAX) {
      length = FS_DATA_MAX;
    }
    memcpy(reply.data, data, length);
    reply.length = length;
    data_len = length;
  } else {
    reply.length = length; // a deferred write's byte count
  }
  bool delivered =
      reply_send(reply_od, &reply, FS_REPLY_HEADER_SIZE + data_len, attached_od);
  cursor_answered(reply_od, delivered, status, reply.length);
  close(reply_od);
  return delivered;
}

// Carries what the dispatch loop cannot otherwise know about the
// connection FS_OP_OPEN just minted.
struct fs_server_new_conn {
  int od;
  int oflags;
};

static bool fs_conn_writable(const struct fs_server_entry *conn) {
  return 0 != (conn->oflags & O_WRITE);
}

static bool fs_conn_readable(const struct fs_server_entry *conn) {
  return 0 != (conn->oflags & O_READ);
}

// Containment comes from running before any scope prefix is joined on,
// so ".." cannot reach one and there is no check to get wrong. Every
// path-taking op must go through here; one wired straight to `ops` is
// an escape.
static bool path_clean_relative(const char *in, char *out, size_t out_size) {
  const char *segments[FS_PATH_MAX / 2];
  size_t lengths[FS_PATH_MAX / 2];
  size_t depth = 0;
  // Preserved: a server needs it to tell a directory from a name that
  // does not exist yet, which fail differently.
  size_t len_in = strlen(in);
  bool wants_dir = len_in > 0 && '/' == in[len_in - 1];

  for (const char *p = in; *p;) {
    while ('/' == *p) {
      p++;
    }
    const char *start = p;
    while (*p && '/' != *p) {
      p++;
    }
    size_t len = (size_t)(p - start);
    if (0 == len || (1 == len && '.' == start[0])) {
      continue;
    }
    if (2 == len && '.' == start[0] && '.' == start[1]) {
      if (depth > 0) {
        depth--;
      }
      continue;
    }
    if (depth == sizeof(segments) / sizeof(segments[0])) {
      return false;
    }
    segments[depth] = start;
    lengths[depth] = len;
    depth++;
  }

  size_t pos = 0;
  for (size_t i = 0; i < depth; i++) {
    if (pos > 0) {
      if (pos + 1 >= out_size) {
        return false;
      }
      out[pos++] = '/';
    }
    if (pos + lengths[i] >= out_size) {
      return false;
    }
    memcpy(out + pos, segments[i], lengths[i]);
    pos += lengths[i];
  }
  if (wants_dir && pos > 0) {
    if (pos + 1 >= out_size) {
      return false;
    }
    out[pos++] = '/';
  }
  out[pos] = '\0';
  return true;
}

static size_t path_last_component(const char *path, const char **out) {
  size_t end = strlen(path);
  while (end > 0 && '/' == path[end - 1]) {
    end--;
  }
  size_t start = end;
  while (start > 0 && '/' != path[start - 1]) {
    start--;
  }
  *out = path + start;
  return end - start;
}

// Exactly one '/' between the halves, so the join is a path boundary
// and not a string one: "var/wwwX" must never prefix-match "var/www".
// No leading slash.
static bool path_join_scoped(char *out, size_t out_size, const char *scope,
                             const char *rel) {
  // An empty `rel` means the connection's own directory, so it keeps
  // the trailing slash rather than composing to the bare scope.
  int n = snprintf(out, out_size, "%s%s%s", scope,
                   ('\0' != *scope) ? "/" : "", rel);
  // Truncation would shorten the composed path and so widen the scope.
  return n >= 0 && (size_t)n < out_size;
}

static bool path_resolve(const struct fs_server_entry *conn, const char *raw,
                         char out[FS_PATH_MAX]) {
  char cleaned[FS_PATH_MAX];
  if (!path_clean_relative(raw, cleaned, sizeof(cleaned))) {
    return false;
  }
  if (conn->scope) {
    return path_join_scoped(out, FS_PATH_MAX, conn->scope, cleaned);
  }
  memcpy(out, cleaned, strlen(cleaned) + 1);
  return true;
}

// Checked on the raw path: cleaning drops a final "." or "..".
static bool path_ends_in_dot(const char *raw, bool *dotdot) {
  const char *last;
  size_t last_len = path_last_component(raw, &last);
  *dotdot = 2 == last_len && '.' == last[0] && '.' == last[1];
  return *dotdot || (1 == last_len && '.' == last[0]);
}

bool fs_dirents_put(struct fs_dirents *out, u64 d_off, u32 ino,
                    const char *name, size_t name_length) {
  if (name_length > 255) {
    name_length = 255;
  }
  size_t record = FS_DIRENT_SIZE(name_length);
  if (out->used + record > out->size) {
    return false;
  }
  u8 *at = out->buf + out->used;
  memset(at, 0, record);
  struct dirent *d = (struct dirent *)at;
  d->d_off = d_off;
  d->d_ino = ino;
  d->d_namelength = (u16)name_length;
  memcpy(d->d_name, name, name_length);
  out->used += record;
  return true;
}

// The connection the OPEN being dispatched offered, until a handler takes
// it; closed once the handler returns.
static int g_offered = -1;

int fs_server_take_offered(void) {
  int offered = g_offered;
  g_offered = -1;
  return offered;
}

// False once `conn` has no request waiting. `timeout` 0 never waits for one.
static bool try_handle_one(struct fs_server_entry *conn,
                           const struct fs_server_ops *ops,
                           struct fs_server_new_conn *new_channels,
                           size_t *num_new, u64 timeout) {
  int conn_od = conn->od;
  // ~32KB each, too big for the stack. Safe because dispatch never
  // reenters this.
  static struct fs_request req;
  u64 n, incoming_count = 0;
  int incoming[2];
  err_t e = sa_ipc_recv(conn_od, &req, sizeof(req), &n, incoming, 2,
                        &incoming_count, timeout);
  if (ERROR_IPC_CHANNEL_CLOSED == e) {
    // Closed and drained. Without remove_entry() the slot is never reused
    // and every scan grows by one per closed connection.
    remove_entry(conn_od);
    if (ops->close) {
      ops->close(conn_od);
    }
    return true;
  }
  if (ERROR_SUCCESS != e) {
    return false;
  }
  int incoming_od = (0 < incoming_count) ? incoming[0] : -1;
  // What the request carries besides its reply channel, for the ops that
  // take one. Closed here for every other op.
  int supplied = (1 < incoming_count) ? incoming[1] : -1;
  // Bytes past `n` are this buffer's previous contents, not the peer's.
  if (n < FS_REQUEST_HEADER_SIZE ||
      (FS_OP_READ_INTO != req.op && FS_OP_OPEN != req.op &&
       FS_OP_ATTACH != req.op && FS_OP_GET_BUF != req.op)) {
    if (-1 != supplied) {
      close(supplied);
      supplied = -1;
    }
  }
  if (n < FS_REQUEST_HEADER_SIZE) {
    if (-1 != incoming_od) {
      close(incoming_od);
    }
    return false;
  }
  size_t body_len = (size_t)n - FS_REQUEST_HEADER_SIZE;
  // A reply od arriving again means its last request was dropped unanswered.
  if (g_transfer_count > 0 && -1 != incoming_od) {
    size_t none = 0;
    (void)transfer_finish(incoming_od, NULL, &none, NULL);
  }
  if (-1 == incoming_od) {
    // Replies never go over conn_od, which is shared, so there is
    // nowhere to answer; the sender's timeout reports it.
    if (-1 != supplied) {
      close(supplied);
    }
    return true;
  }

  // Every path-taking op resolves here and nowhere else.
  char resolved[FS_PATH_MAX];
  char resolved_to[FS_PATH_MAX];
  resolved[0] = '\0';
  resolved_to[0] = '\0';
  bool path_ok = false;
  char *to_path = (char *)req.data + FS_PATH_MAX;
  if (FS_OP_OPEN == req.op || FS_OP_MKDIR == req.op ||
      FS_OP_UNLINK == req.op || FS_OP_RMDIR == req.op ||
      FS_OP_RENAME == req.op) {
    req.path[body_len < FS_PATH_MAX ? body_len : FS_PATH_MAX - 1] = '\0';
    path_ok = path_resolve(conn, req.path, resolved);
  }
  if (FS_OP_RENAME == req.op) {
    size_t to_len = body_len > FS_PATH_MAX ? body_len - FS_PATH_MAX : 0;
    to_path[to_len < FS_PATH_MAX ? to_len : FS_PATH_MAX - 1] = '\0';
    path_ok = path_ok && 0 < to_len && path_resolve(conn, to_path, resolved_to);
  }

  // Without this a read-only connection hands out read-write children,
  // so a caller can reopen its way back to the access it was denied.
  int open_flags = (int)req.arg & (conn->oflags | ~O_ACCMODE);

  static struct fs_reply reply;
  memset(&reply, 0, sizeof(reply));
  reply.request_id = req.request_id;
  int reply_od = -1;
  // Our copy of the od attached to the reply, closed once it is sent.
  int client_od_to_close = -1;
  // Not reply.length: FS_OP_WRITE puts a byte count there and no data.
  size_t reply_data_len = 0;
  static struct stat st; // this frame is already tight on ~20KB stacks

  switch (req.op) {
  case FS_OP_OPEN: {
    int client = -1;
    int server = -1;
    g_offered = supplied;
    reply.status = !path_ok ? ERROR_NO_FILE
                   : (open_flags & (O_CREAT | O_TRUNC)) &&
                           !fs_conn_writable(conn)
                       ? ERROR_PERMISSION_DENIED
                   : ops->open
                       ? ops->open(conn_od, resolved, open_flags, &client,
                                   &server, req.request_id, incoming_od)
                       : ERROR_OPERATION_NOT_SUPPORTED;
    if (-1 != g_offered) {
      close(g_offered);
      g_offered = -1;
    }
    if (ERROR_OPEN_WOULD_BLOCK == reply.status) {
      return true; // the callback owns incoming_od and replies itself
    }
    reply_od = client;
    if (ERROR_SUCCESS == reply.status && -1 != server &&
        *num_new < FS_SERVER_MAX_NEW_CHANNELS_PER_CALL) {
      struct fs_server_new_conn *n = &new_channels[(*num_new)++];
      n->od = server;
      n->oflags = open_flags;
      // With a second connection minted, client is only a handoff. Ours
      // must close, or the client's close() never drops the last reference.
      client_od_to_close = client;
    }
    break;
  }
  case FS_OP_READ:
  case FS_OP_READ_BUF: {
    size_t len = (size_t)req.arg;
    u8 *dest = reply.data;
    struct fs_server_buffer *buffer = NULL;
    if (FS_OP_READ_BUF == req.op) {
      if (!buffer_range(conn, &req, body_len, &buffer, &dest)) {
        reply.status = ERROR_INVALID_ARGUMENT;
        break;
      }
      if (len > g_transfer_max) {
        len = g_transfer_max;
      }
    } else if (len > FS_DATA_MAX) {
      len = FS_DATA_MAX;
    }
    if (!fs_conn_readable(conn)) {
      reply.status = ERROR_PERMISSION_DENIED;
      break;
    }
    size_t out_len = 0;
    bool at_cursor;
    u64 offset;
    if (!request_offset(conn, req.offset, &at_cursor, &offset)) {
      reply.status = ERROR_OD_HAS_NO_LSEEK;
      break;
    }
    if (buffer && !transfer_begin(buffer, incoming_od, dest, len, false)) {
      reply.status = ERROR_NO_MEMORY;
      break;
    }
    cursor_begin(conn, at_cursor, incoming_od);
    reply.status = ops->read ? ops->read(conn_od, dest, len, offset, &out_len,
                                         req.request_id, incoming_od)
                             : ERROR_OPERATION_NOT_SUPPORTED;
    if (ERROR_READ_WOULD_BLOCK == reply.status) {
      return true; // the callback owns incoming_od and replies itself
    }
    cursor_end(conn, conn_od, at_cursor, reply.status, out_len);
    if (buffer) {
      (void)transfer_finish(incoming_od, NULL, &out_len, NULL);
    } else {
      reply_data_len = out_len;
    }
    reply.length = out_len;
    break;
  }
  case FS_OP_READV_BUF: {
    struct fs_buf_entry entry;
    u64 count = req.arg;
    bool at_cursor;
    u64 offset;
    if (0 == count || count > body_len / sizeof(entry)) {
      reply.status = ERROR_INVALID_ARGUMENT;
      break;
    }
    if (!fs_conn_readable(conn)) {
      reply.status = ERROR_PERMISSION_DENIED;
      break;
    }
    if (!request_offset(conn, req.offset, &at_cursor, &offset)) {
      reply.status = ERROR_OD_HAS_NO_LSEEK;
      break;
    }
    // A parked first region is answered with a count, not the bytes a cursor
    // advances by.
    if (at_cursor && FS_SERVER_OFFSETS_SEEKABLE == g_offsets) {
      reply.status = ERROR_INVALID_ARGUMENT;
      break;
    }
    struct fs_server_buffer *b;
    u8 *at;
    size_t len;
    memcpy(&entry, req.data, sizeof(entry));
    if (!entry_range(conn, &entry, &b, &at, &len)) {
      reply.status = ERROR_INVALID_ARGUMENT;
      break;
    }
    if (!transfer_begin(b, incoming_od, at, len, true)) {
      reply.status = ERROR_NO_MEMORY;
      break;
    }
    size_t out_len = 0;
    reply.status = ops->read ? ops->read(conn_od, at, len, offset, &out_len,
                                         req.request_id, incoming_od)
                             : ERROR_OPERATION_NOT_SUPPORTED;
    if (ERROR_READ_WOULD_BLOCK == reply.status) {
      return true; // the callback owns incoming_od and replies itself
    }
    (void)transfer_finish(incoming_od, NULL, &out_len, NULL);
    if (ERROR_SUCCESS != reply.status) {
      break;
    }
    u64 filled = 0;
    for (;;) {
      u32 length = (u32)out_len;
      memcpy(reply.data + filled * sizeof(length), &length, sizeof(length));
      filled++;
      if (filled == count || !g_try_read) {
        break;
      }
      memcpy(&entry, req.data + filled * sizeof(entry), sizeof(entry));
      if (!entry_range(conn, &entry, &b, &at, &len) ||
          !g_try_read(conn_od, at, len, &out_len)) {
        break;
      }
    }
    reply.length = filled;
    reply_data_len = filled * sizeof(u32);
    break;
  }
  case FS_OP_READ_INTO: {
    size_t count = (size_t)req.arg; // 0 = whole file
    if (-1 == supplied) {
      reply.status = ERROR_INVALID_ARGUMENT;
    } else if (!fs_conn_readable(conn)) {
      close(supplied);
      reply.status = ERROR_PERMISSION_DENIED;
    } else if (!ops->read_into) {
      close(supplied);
      reply.status = ERROR_OPERATION_NOT_SUPPORTED;
    } else {
      reply.status = ops->read_into(conn_od, supplied, count, req.offset,
                                    req.request_id, incoming_od);
    }
    if (ERROR_READ_WOULD_BLOCK == reply.status) {
      return true; // the callback owns incoming_od and replies itself
    }
    break;
  }
  case FS_OP_WRITEV_BUF: {
    struct fs_buf_entry entry;
    u64 count = req.arg;
    if (0 == count || count > body_len / sizeof(entry)) {
      reply.status = ERROR_INVALID_ARGUMENT;
      break;
    }
    if (!g_write_batching) {
      // The WRITE_BUF below, of the first region; data[] holds both.
      memcpy(&entry, req.data, sizeof(entry));
      req.op = FS_OP_WRITE_BUF;
      req.handle = entry.handle;
      req.arg = entry.length;
      req.buffer_offset = entry.buffer_offset;
    } else {
      bool at_cursor;
      u64 offset;
      if (!fs_conn_writable(conn)) {
        reply.status = ERROR_PERMISSION_DENIED;
        break;
      }
      if (!request_offset(conn, req.offset, &at_cursor, &offset)) {
        reply.status = ERROR_OD_HAS_NO_LSEEK;
        break;
      }
      if (at_cursor) {
        conn->position = offset;
      }
      size_t total = 0;
      reply.status = ERROR_SUCCESS;
      for (u64 i = 0; i < count; i++) {
        memcpy(&entry, req.data + i * sizeof(entry), sizeof(entry));
        struct fs_server_buffer *b = buffer_find(conn, entry.handle);
        if (!b || entry.buffer_offset > b->length ||
            entry.length > b->length - entry.buffer_offset) {
          reply.status = ERROR_INVALID_ARGUMENT;
          break;
        }
        size_t out_len = 0;
        reply.status =
            ops->write ? ops->write(conn_od, b->base + entry.buffer_offset,
                                    entry.length, offset + total, &out_len,
                                    req.request_id, incoming_od)
                       : ERROR_OPERATION_NOT_SUPPORTED;
        if (ERROR_SUCCESS != reply.status) {
          break;
        }
        total += out_len;
        if (out_len < entry.length) {
          break;
        }
      }
      // Regions already written make this a short write, not a failure.
      if (total > 0) {
        reply.status = ERROR_SUCCESS;
      }
      cursor_end(conn, conn_od, at_cursor, reply.status, total);
      reply.length = total;
      break;
    }
  }
  // fallthrough
  case FS_OP_WRITE:
  case FS_OP_WRITE_BUF: {
    size_t len = (size_t)req.arg;
    u8 *src = req.data;
    struct fs_server_buffer *buffer = NULL;
    if (FS_OP_WRITE_BUF == req.op) {
      if (!buffer_range(conn, &req, body_len, &buffer, &src)) {
        reply.status = ERROR_INVALID_ARGUMENT;
        break;
      }
      if (len > g_transfer_max) {
        len = g_transfer_max;
      }
    } else if (len > body_len) {
      len = body_len;
    }
    // No open is involved here, so the flag mask above cannot gate it.
    if (!fs_conn_writable(conn)) {
      reply.status = ERROR_PERMISSION_DENIED;
      break;
    }
    size_t out_len = 0;
    bool at_cursor;
    u64 offset;
    if (!request_offset(conn, req.offset, &at_cursor, &offset)) {
      reply.status = ERROR_OD_HAS_NO_LSEEK;
      break;
    }
    // Atomic only while ops->write runs to completion: nothing else is
    // dispatched between reading the size and writing at it.
    if ((conn->oflags & O_APPEND) && ops->stat &&
        ERROR_SUCCESS == ops->stat(conn_od, &st)) {
      offset = (u64)st.st_size;
    }
    if (at_cursor) {
      conn->position = offset;
    }
    if (buffer && !transfer_begin(buffer, incoming_od, src, len, false)) {
      reply.status = ERROR_NO_MEMORY;
      break;
    }
    cursor_begin(conn, at_cursor, incoming_od);
    reply.status = ops->write ? ops->write(conn_od, src, len, offset, &out_len,
                                           req.request_id, incoming_od)
                              : ERROR_OPERATION_NOT_SUPPORTED;
    if (ERROR_WRITE_WOULD_BLOCK == reply.status) {
      return true; // the callback owns incoming_od and replies itself
    }
    cursor_end(conn, conn_od, at_cursor, reply.status, out_len);
    if (buffer) {
      (void)transfer_finish(incoming_od, NULL, &out_len, NULL);
    }
    reply.length = out_len;
    break;
  }
  case FS_OP_ATTACH: {
    u64 id = 0;
    reply.status = (-1 == supplied)
                       ? ERROR_INVALID_ARGUMENT
                       : buffer_attach(conn, supplied, req.arg, &id);
    if (ERROR_SUCCESS == reply.status) {
      reply.handle = id;
    } else if (-1 != supplied) {
      close(supplied);
    }
    break;
  }
  case FS_OP_GET_BUF: {
    if (-1 == supplied) {
      reply.status = ERROR_INVALID_ARGUMENT;
      break;
    }
    int shm = -1;
    u64 id = 0;
    reply.status = sa_shm_create_from(supplied, req.arg, &shm);
    close(supplied);
    if (ERROR_SUCCESS != reply.status) {
      break;
    }
    reply.status = buffer_attach(conn, shm, req.arg, &id);
    if (ERROR_SUCCESS != reply.status) {
      close(shm);
      break;
    }
    reply.handle = id;
    reply_od = shm; // the buffer keeps it
    break;
  }
  case FS_OP_DETACH: {
    struct fs_server_buffer *b = buffer_find(conn, req.handle);
    if (!b) {
      reply.status = ERROR_INVALID_ARGUMENT;
      break;
    }
    conn->buffers[req.handle / 64] &= ~((u64)1 << (req.handle % 64));
    buffer_unhold(b);
    reply.status = ERROR_SUCCESS;
    break;
  }
  case FS_OP_CTL: {
    size_t out_len = 0;
    int out_od = -1;
    size_t in_len = req.arg;
    if (in_len > body_len) {
      in_len = body_len;
    }
    reply.status = ops->ctl ? ops->ctl(conn_od, req.data, in_len, reply.data,
                                       sizeof(reply.data), &out_len, &out_od,
                                       req.request_id, incoming_od)
                            : ERROR_OPERATION_NOT_SUPPORTED;
    if (ERROR_CTL_WOULD_BLOCK == reply.status) {
      return true; // the callback owns incoming_od and replies itself
    }
    if (ERROR_SUCCESS == reply.status) {
      reply.length = out_len;
      reply_data_len = out_len;
      reply_od = out_od;
    }
    client_od_to_close = out_od;
    break;
  }
  case FS_OP_GETDENT: {
    size_t size = req.arg > FS_DATA_MAX ? FS_DATA_MAX : (size_t)req.arg;
    if (size < FS_DIRENT_SIZE(255)) {
      size = FS_DIRENT_SIZE(255);
    }
    struct fs_dirents out = {reply.data, size, 0};
    reply.status = ops->getdent ? ops->getdent(conn_od, req.offset, &out)
                                : ERROR_OPERATION_NOT_SUPPORTED;
    if (ERROR_SUCCESS == reply.status && 0 == out.used) {
      reply.status = ERROR_END_OF_DIRECTORY;
    }
    if (ERROR_SUCCESS == reply.status) {
      reply.length = out.used;
      reply_data_len = out.used;
    }
    break;
  }
  case FS_OP_STAT: {
    reply.status =
        ops->stat ? ops->stat(conn_od, &st) : ERROR_OPERATION_NOT_SUPPORTED;
    if (ERROR_SUCCESS == reply.status) {
      memcpy(reply.data, &st, sizeof(st));
      reply.length = sizeof(st);
      reply_data_len = sizeof(st);
    }
    break;
  }
  case FS_OP_MKDIR:
    reply.status = !path_ok                  ? ERROR_NO_FILE
                   : !fs_conn_writable(conn) ? ERROR_PERMISSION_DENIED
                   : ops->mkdir ? ops->mkdir(conn_od, resolved, (int)req.arg)
                                : ERROR_OPERATION_NOT_SUPPORTED;
    break;
  case FS_OP_UNLINK:
    reply.status = !path_ok                  ? ERROR_NO_FILE
                   : !fs_conn_writable(conn) ? ERROR_PERMISSION_DENIED
                   : ops->unlink             ? ops->unlink(conn_od, resolved)
                                             : ERROR_OPERATION_NOT_SUPPORTED;
    break;
  case FS_OP_RMDIR: {
    bool dotdot;
    bool dot = path_ends_in_dot(req.path, &dotdot);
    reply.status = !path_ok                  ? ERROR_NO_FILE
                   : !fs_conn_writable(conn) ? ERROR_PERMISSION_DENIED
                   : dotdot                  ? ERROR_FILE_ALREADY_EXISTS
                   : dot                     ? ERROR_INVALID_ARGUMENT
                   : ops->rmdir              ? ops->rmdir(conn_od, resolved)
                                             : ERROR_OPERATION_NOT_SUPPORTED;
    break;
  }
  case FS_OP_RENAME: {
    bool dotdot;
    bool dot = path_ok && (path_ends_in_dot(req.path, &dotdot) ||
                           path_ends_in_dot(to_path, &dotdot));
    reply.status = !path_ok                  ? ERROR_NO_FILE
                   : !fs_conn_writable(conn) ? ERROR_PERMISSION_DENIED
                   : dot                     ? ERROR_INVALID_ARGUMENT
                   : ops->rename ? ops->rename(conn_od, resolved, resolved_to)
                                 : ERROR_OPERATION_NOT_SUPPORTED;
    break;
  }
  case FS_OP_TRUNCATE:
    reply.status = !fs_conn_writable(conn) ? ERROR_INVALID_ARGUMENT
                   : ops->truncate         ? ops->truncate(conn_od, req.offset)
                                           : ERROR_OPERATION_NOT_SUPPORTED;
    break;
  case FS_OP_SYNC:
    reply.status =
        ops->sync ? ops->sync(conn_od) : ERROR_OPERATION_NOT_SUPPORTED;
    break;
  case FS_OP_POLL: {
    if (!client_reports_ready(conn)) {
      reply.status = ERROR_OPERATION_NOT_SUPPORTED;
      break;
    }
    u32 events = (u32)req.arg;
    u32 revents = client_ready(conn) & (events | FS_POLL_HUP | FS_POLL_ERR);
    if (0 == revents && (req.arg & FS_POLL_WAIT) &&
        poll_park(conn_od, req.request_id, incoming_od, events)) {
      return true;
    }
    reply.status = ERROR_SUCCESS;
    reply.length = revents;
    break;
  }
  case FS_OP_SEEK: {
    if (FS_SERVER_OFFSETS_SEEKABLE != g_offsets) {
      reply.status = ERROR_OD_HAS_NO_LSEEK;
      break;
    }
    i64 base = 0;
    if (SEEK_CUR == req.arg) {
      base = (i64)conn->position;
    } else if (SEEK_END == req.arg) {
      reply.status =
          ops->stat ? ops->stat(conn_od, &st) : ERROR_OD_HAS_NO_LSEEK;
      if (ERROR_SUCCESS != reply.status) {
        break;
      }
      base = (i64)st.st_size;
    } else if (SEEK_SET != req.arg) {
      reply.status = ERROR_INVALID_WHENCE;
      break;
    }
    i64 target;
    if (__builtin_add_overflow(base, (i64)req.offset, &target) || target < 0) {
      reply.status = ERROR_INVALID_ARGUMENT;
      break;
    }
    conn->position = (u64)target;
    reply.status = ERROR_SUCCESS;
    reply.length = (u64)target;
    break;
  }
  case FS_OP_SETFL:
    conn->oflags = (conn->oflags & ~O_NONBLOCK) | ((int)req.arg & O_NONBLOCK);
    reply.status = ERROR_SUCCESS;
    break;
  case FS_OP_CLOSE:
    remove_entry(conn_od);
    if (ops->close) {
      ops->close(conn_od);
    }
    reply.status = ERROR_SUCCESS;
    break;
  default:
    reply.status = ERROR_OPERATION_NOT_SUPPORTED;
    break;
  }

  // reply_od is the od the reply carries, not the channel it travels on.
  reply_send(incoming_od, &reply, FS_REPLY_HEADER_SIZE + reply_data_len,
             reply_od);
  close(incoming_od);
  if (-1 != client_od_to_close) {
    close(client_od_to_close);
  }
  return true;
}

// An open mints a sibling handle, not a subtree, unless the server says
// otherwise by registering the od itself before returning it - which is
// the only way a scoped view gets composed paths.
static void register_new_conn(const struct fs_server_new_conn *n) {
  if (find_client(n->od)) {
    return;
  }
  add_entry(n->od, FS_SERVER_ENTRY_CLIENT, NULL, KEVENT_CAN_READ, NULL,
            n->oflags, NULL, 0);
}

// Collected by fs_server_wait(), consumed by the fs_server_dispatch()
// that follows it.
static const struct fs_server_ops *g_ops;
static struct kevent g_events[FS_SERVER_MAX_EVENTS];
static size_t g_nevents;

bool fs_server_init(int *channels, size_t num_channels,
                    const struct fs_server_ops *ops) {
  if (!ensure_kpoll_od()) {
    return false;
  }
  g_ops = ops;
  for (size_t i = 0; i < num_channels; i++) {
    add_entry(channels[i], FS_SERVER_ENTRY_CLIENT, NULL, KEVENT_CAN_READ, NULL,
              O_RDWR, NULL, 0);
  }
  return true;
}

void fs_server_wait(i32 timeout_ms) {
  memset(g_events, 0, sizeof(g_events));
  g_nevents = 0;
  kpoll(g_kpoll_od, g_events, FS_SERVER_MAX_EVENTS, &g_nevents, timeout_ms);
}

void fs_server_dispatch(void) {
  size_t nevents = g_nevents;
  g_nevents = 0;

  for (size_t i = 0; i < nevents; i++) {
    int od = g_events[i].od;
    struct fs_server_entry *e = g_events[i].object;
    // An earlier event in this batch can have removed the entry, or
    // removed it and handed the slot to another od.
    if (!e || !e->in_use || e->od != od || e->held ||
        (e->flags && !(g_events[i].flags & e->flags))) {
#if FS_SERVER_DIAG
      logmsg("fsserver", "DIAG stale event od=%d flags=%u object=%p\n", od,
             (unsigned)g_events[i].flags, (void *)e);
#endif
      continue;
    }
    if (-1 != e->cursor_reply) {
      if (!e->cursor_parked) {
        e->cursor_parked = client_listen(e, false);
      }
      continue;
    }
    if (FS_SERVER_ENTRY_POLL == e->kind) {
      // The client stopped waiting and closed its end.
      remove_entry(od);
      close(od);
      continue;
    }
    if (FS_SERVER_ENTRY_WATCHED == e->kind) {
      void (*on_ready)(int) = e->on_ready;
      remove_entry(od); // one-shot
      if (on_ready) {
        on_ready(od);
      }
      continue;
    }
    // Bounded, so one busy connection cannot keep every other one waiting.
    for (int round = 0; round < FS_SERVER_DRAIN_MAX; round++) {
      struct fs_server_new_conn
          new_channels[FS_SERVER_MAX_NEW_CHANNELS_PER_CALL];
      size_t num_new = 0;
      // Captured before the call: an EOF removes the entry before ops->close
      // runs, and ops->close still needs the context.
      g_current_ctx = e->ctx;
      g_current_ctx_type = e->ctx_type;
      g_current_oflags = e->oflags;
      bool handled = try_handle_one(e, g_ops, new_channels, &num_new,
                                    0 == round ? TIMEOUT_IPC_DEFAULT : 0);
      g_current_ctx = NULL;
      g_current_ctx_type = 0;
      g_current_oflags = 0;
      for (size_t k = 0; k < num_new; k++) {
        register_new_conn(&new_channels[k]);
      }
      if (!handled || !e->in_use || e->od != od || e->held ||
          -1 != e->cursor_reply) {
        break;
      }
    }
  }
}

void fs_server_run(int *channels, size_t num_channels,
                   const struct fs_server_ops *ops, void (*poll)(void)) {
  if (!fs_server_init(channels, num_channels, ops)) {
    exit(1);
  }

  for (;;) {
    // poll() needs a steady cadence; without one, block until an event.
    fs_server_wait(poll ? 10 : -1);
    fs_server_dispatch();
    if (poll) {
      poll();
    }
  }
}
