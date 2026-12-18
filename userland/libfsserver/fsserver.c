// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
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

#define FS_SERVER_MAX_EVENTS 64
// Requests one connection gets handled per fs_server_dispatch().
#define FS_SERVER_DRAIN_MAX 32

// CLIENT entries dispatch through try_handle_one(); WATCHED ones only
// call on_ready. A POLL entry is a parked FS_OP_POLL: `od` is its reply
// channel, registered for no events, so kpoll reports only the client
// closing it. A RELAY entry is one of the ods an FS_OP_RELAY waits on.
enum {
  FS_SERVER_ENTRY_CLIENT,
  FS_SERVER_ENTRY_WATCHED,
  FS_SERVER_ENTRY_POLL,
  FS_SERVER_ENTRY_RELAY,
};

#ifndef FS_SERVER_MAX_BUFFERS
#define FS_SERVER_MAX_BUFFERS 512
#endif
#define FS_SERVER_BUFFER_WORDS ((FS_SERVER_MAX_BUFFERS + 63) / 64)

struct fs_server_entry {
  bool in_use;
  int od;
  // Unique to this use of the slot, and the kpoll identifier it is
  // registered under. The od and the slot can both be reused within one
  // kpoll batch; this cannot.
  u64 generation;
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
  u32 poll_events;

  // RELAY only.
  struct fs_server_relay *relay;

  int slot;
};

static struct kevent g_pending_kpoll[FS_SERVER_MAX_EVENTS];
static size_t g_pending_kpoll_count;

// kpoll can echo an entry's address after it is removed, so an entry is
// never freed; removal only clears in_use.
static struct fs_server_entry **g_entries;
static int g_entries_cap;
// Highest index ever used, +1, and the bound of every scan. Monotonic:
// freed slots below it are reused.
static int g_entries_high_water = 0;
static int g_entries_free_hint = 0;
static int g_poll_count = 0;
static u64 g_next_generation = 0;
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
  for (int k = 0; k < g_entries_high_water; k++) {
    int i = (g_entries_free_hint + k) % g_entries_high_water;
    if (!g_entries[i]->in_use) {
      g_entries_free_hint = (i + 1) % g_entries_high_water;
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
  g_entries[g_entries_high_water] = e;
  e->slot = g_entries_high_water;
  g_entries_high_water++;
  return e;
}

static void kpoll_flush_pending(void) {
  if (0 == g_pending_kpoll_count) {
    return;
  }
  size_t count = g_pending_kpoll_count;
  g_pending_kpoll_count = 0;
  if (ERROR_SUCCESS != kpoll(g_kpoll_od, g_pending_kpoll, count, NULL, 0)) {
    for (size_t i = 0; i < count; i++) {
      kpoll(g_kpoll_od, &g_pending_kpoll[i], 1, NULL, 0);
    }
  }
}

static void kpoll_queue_change(struct kevent ev) {
  if (FS_SERVER_MAX_EVENTS == g_pending_kpoll_count) {
    kpoll_flush_pending();
  }
  g_pending_kpoll[g_pending_kpoll_count++] = ev;
}

static bool kpoll_cancel_pending_add(int od, u64 generation) {
  for (size_t i = 0; i < g_pending_kpoll_count; i++) {
    if (g_pending_kpoll[i].od == od &&
        g_pending_kpoll[i].identifier == generation &&
        (KEVENT_ADD_OD == g_pending_kpoll[i].mod ||
         KEVENT_ADD_ONESHOT_OD == g_pending_kpoll[i].mod)) {
      g_pending_kpoll_count--;
      if (i < g_pending_kpoll_count) {
        memmove(&g_pending_kpoll[i], &g_pending_kpoll[i + 1],
                (g_pending_kpoll_count - i) * sizeof(g_pending_kpoll[0]));
      }
      return true;
    }
  }
  return false;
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
  int slot = e->slot;
  *e = (struct fs_server_entry){
      .in_use = true,
      .od = od,
      .generation = ++g_next_generation,
      .kind = kind,
      .flags = flags,
      .on_ready = on_ready,
      .oflags = oflags,
      .ctx = ctx,
      .ctx_type = ctx_type,
      .cursor_reply = -1,
      .poll_connection = -1,
      .slot = slot,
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
  ev.mod =
      (FS_SERVER_ENTRY_WATCHED == kind) ? KEVENT_ADD_ONESHOT_OD : KEVENT_ADD_OD;
  ev.flags = flags;
  // Echoed back on every event, so dispatch finds the entry directly.
  ev.object = e;
  ev.identifier = e->generation;
  kpoll_queue_change(ev);
  return e;
}

static void polls_answer(int connection, u32 ready);
static void buffers_drop(const u64 *held);

static bool buffer_held(const u64 *held, u64 id) {
  return 0 != (held[id / 64] & ((u64)1 << (id % 64)));
}

// Removes every entry for `od`, not just the first. KEVENT_DEL_OD matches
// (od, identifier), so each entry's listener is torn down on its own.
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
    g_entries_free_hint = i;
    if (FS_SERVER_ENTRY_POLL == e->kind) {
      g_poll_count--;
    }
    if (!kpoll_cancel_pending_add(od, e->generation)) {
      struct kevent ev;
      memset(&ev, 0, sizeof(ev));
      ev.od = od;
      ev.mod = KEVENT_DEL_OD;
      ev.identifier = e->generation;
      kpoll_queue_change(ev);
    }
    for (int w = 0; w < FS_SERVER_BUFFER_WORDS; w++) {
      held[w] |= e->buffers[w];
      e->buffers[w] = 0;
    }
    e->cursor_reply = -1;
    free(e->scope);
    e->scope = NULL;
    e->ctx = NULL;
    was_client |= FS_SERVER_ENTRY_CLIENT == e->kind;
    found = true;
  }
  if (!found) {
    return;
  }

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
  // READ_BUFs and WRITE_BUFs not yet completed.
  u32 in_flight;
  // What ops->buffer_attached() returned for it.
  void *ctx;
};
static struct fs_server_buffer g_buffers[FS_SERVER_MAX_BUFFERS];

static size_t g_transfer_max = FS_DATA_MAX;

void fs_server_set_transfer_max(size_t max) {
  g_transfer_max = max;
}

// Bit n set: FS_OP n's output pointer arrives NULL.
static u64 g_own_output;

void fs_server_set_own_output(i32 op) {
  g_own_output |= (u64)1 << op;
}

// A buffer a request is received into. A WRITE or CTL holds its own until
// answered, since its input lies there.
struct fs_server_receive {
  struct fs_server_receive *next;
  bool held;
  struct fs_request req;
};
// Every one ever made: one, plus one per WRITE or CTL ever waiting at once.
static struct fs_server_receive *g_receives;
// The one the request being dispatched arrived in.
static struct fs_server_receive *g_receive;

static struct fs_server_receive *receive_free(void) {
  for (struct fs_server_receive *b = g_receives; b; b = b->next) {
    if (!b->held) {
      return b;
    }
  }
  struct fs_server_receive *b = malloc(sizeof(*b));
  if (!b) {
    return NULL;
  }
  b->held = false;
  b->next = g_receives;
  g_receives = b;
  return b;
}

static const struct fs_server_ops *g_ops;

static void buffer_release(struct fs_server_buffer *b) {
  if (b->ctx) {
    g_ops->buffer_detached(b->ctx);
  }
  (void)sa_munmap(b->base, b->length);
  sa_close(b->shm);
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
  for (int w = 0; w < FS_SERVER_BUFFER_WORDS; w++) {
    u64 bits = held[w];
    for (; bits;) {
      int bit = __builtin_ctzll(bits);
      bits &= bits - 1;
      buffer_unhold(&g_buffers[w * 64 + bit]);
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
    b->ctx = NULL;
    if (g_ops->buffer_attached) {
      b->ctx = g_ops->buffer_attached(shm, length);
    }
    // 1-based so 0 means "no buffer" on FS_OP_OPEN.
    *out_id = (u64)i + 1;
    return ERROR_SUCCESS;
  }
  return ERROR_EXHAUSTED;
}

static struct fs_server_buffer *buffer_find(const struct fs_server_entry *conn,
                                            u64 id) {
  if (0 == id || id > FS_SERVER_MAX_BUFFERS) {
    return NULL;
  }
  u64 idx = id - 1;
  if (!buffer_held(conn->buffers, idx)) {
    return NULL;
  }
  return &g_buffers[idx];
}

// The buffer and address a READ_BUF or WRITE_BUF names, false unless all of
// [buffer_offset, buffer_offset + arg) lies inside it.
static bool buffer_range(const struct fs_server_entry *conn,
                         const struct fs_request *req, size_t body_len,
                         struct fs_server_buffer **out_buffer, u8 **out_at) {
  if (body_len < sizeof(req->buffer_offset)) {
    return false;
  }
  struct fs_server_buffer *b = buffer_find(conn, req->handle);
  if (!b) {
    return false;
  }
  if (req->buffer_offset > b->length ||
      req->arg > b->length - req->buffer_offset) {
    return false;
  }
  *out_buffer = b;
  *out_at = b->base + req->buffer_offset;
  return true;
}

static void transfer_end(struct fs_server_buffer *b) {
  if (0 == --b->in_flight && b->ended) {
    buffer_release(b);
  }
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

// ~32KB each, too big for the stack. g_reply's data[] is where an op puts
// its answer during its call on a server that does not complete later;
// g_answer carries every other reply.
static struct fs_reply g_reply;
static struct fs_reply g_answer;

// -1 attaches nothing. Never waits: the client can leave its reply channel
// full, and the server must not stall on that.
static bool reply_send(int reply_od, const void *reply, size_t length,
                       int attached_od) {
  int attached = attached_od;
  return ERROR_SUCCESS == sa_ipc_send(reply_od, reply, length, &attached,
                                      (-1 == attached_od) ? 0 : 1, NULL, 0);
}

// A reply without data or an od, for a request no op sees. Closes reply_od.
static void reply_status(int reply_od, err_t status, u64 length) {
  memset(&g_answer, 0, FS_REPLY_HEADER_SIZE);
  g_answer.status = status;
  g_answer.length = length;
  reply_send(reply_od, &g_answer, FS_REPLY_HEADER_SIZE, -1);
  sa_close(reply_od);
}

// Answers and drops every poll parked on `connection` that `ready` satisfies.
static void polls_answer(int connection, u32 ready) {
  if (0 == g_poll_count) {
    return;
  }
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
    remove_entry(reply);
    reply_status(reply, ERROR_SUCCESS, revents);
  }
}

// False means nothing was parked, and the caller still owns `reply`.
static bool poll_park(int connection, int reply, u32 events) {
  struct fs_server_entry *e =
      add_entry(reply, FS_SERVER_ENTRY_POLL, NULL, 0, NULL, O_RDWR, NULL, 0);
  if (!e) {
    return false;
  }
  e->poll_connection = connection;
  e->poll_events = events;
  g_poll_count++;
  return true;
}

static struct fs_server_entry *find_client(int od);

static bool client_listen(struct fs_server_entry *conn, bool listen) {
  kpoll_flush_pending();
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = conn->od;
  ev.mod = listen ? KEVENT_ADD_OD : KEVENT_DEL_OD;
  ev.flags = conn->flags;
  ev.object = conn;
  ev.identifier = conn->generation;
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
  if (!conn) {
    return;
  }
  if (hold == conn->held) {
    return;
  }
  if (!conn->cursor_parked) {
    if (!client_listen(conn, !hold)) {
      return;
    }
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

// Before the op runs: it may complete from inside its own call.
static void cursor_begin(struct fs_server_request *r) {
  if (!r->at_cursor) {
    return;
  }
  if (FS_SERVER_OFFSETS_SEEKABLE != g_offsets) {
    return;
  }
  r->conn->cursor_reply = r->reply_od;
}

static void cursor_end(struct fs_server_request *r, bool delivered,
                       err_t status, size_t length) {
  struct fs_server_entry *conn = r->conn;
  if (!r->at_cursor) {
    return;
  }
  // Closed meanwhile, its slot possibly taken by another connection.
  if (!conn->in_use || conn->od != r->connection) {
    return;
  }
  if (conn->cursor_reply == r->reply_od) {
    conn->cursor_reply = -1;
    if (conn->cursor_parked) {
      conn->cursor_parked = false;
      if (!conn->held) {
        client_listen(conn, true);
      }
    }
  }
  // r->offset, not the position sent: an O_APPEND write lands at the end.
  if (!delivered) {
    return;
  }
  // A relay that failed part way moved `length` bytes all the same.
  if (ERROR_SUCCESS == status || ERROR_PARTIAL_PROGRESS == status) {
    conn->position = r->offset + length;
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
  return NULL != add_entry(od, FS_SERVER_ENTRY_WATCHED, on_ready,
                           KEVENT_CAN_READ, NULL, O_RDWR, NULL, 0);
}

void fs_server_unwatch_od(int od) {
  remove_entry(od);
}

void fs_server_remove_client(int od) {
  remove_entry(od);
}

bool fs_server_add_client(int od) {
  return NULL != add_entry(od, FS_SERVER_ENTRY_CLIENT, NULL, KEVENT_CAN_READ,
                           NULL, O_RDWR, NULL, 0);
}

bool fs_server_add_client_ctx(int od, int oflags, void *ctx, int ctx_type) {
  return NULL != add_entry(od, FS_SERVER_ENTRY_CLIENT, NULL, KEVENT_CAN_READ,
                           NULL, oflags, ctx, ctx_type);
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
  for (int w = 0; w < FS_SERVER_BUFFER_WORDS; w++) {
    u64 bits = parent->buffers[w] & ~child->buffers[w];
    for (; bits;) {
      int bit = __builtin_ctzll(bits);
      bits &= bits - 1;
      g_buffers[w * 64 + bit].holders++;
      child->buffers[w] |= (u64)1 << bit;
    }
  }
}

bool fs_server_inherit_buffer(int from, int to, u64 handle) {
  struct fs_server_entry *parent = find_client(from);
  struct fs_server_entry *child = find_client(to);
  if (!parent || !child) {
    return false;
  }
  struct fs_server_buffer *b = buffer_find(parent, handle);
  if (!b) {
    return false;
  }
  u64 idx = handle - 1;
  if (!buffer_held(child->buffers, idx)) {
    b->holders++;
    child->buffers[idx / 64] |= (u64)1 << (idx % 64);
  }
  return true;
}

// Requests are reused, never freed: one in flight per waiting client.
static struct fs_server_request *g_free_requests;

static struct fs_server_request *request_new(void) {
  struct fs_server_request *r = g_free_requests;
  if (!r) {
    return malloc(sizeof(*r));
  }
  g_free_requests = r->next_free;
  return r;
}

static void request_free(struct fs_server_request *r) {
  r->next_free = g_free_requests;
  g_free_requests = r;
}

// An open mints a sibling handle, not a subtree, unless the server says
// otherwise by registering the od itself before completing - which is the
// only way a scoped view gets composed paths.
static void register_new_conn(int od, int oflags) {
  if (find_client(od)) {
    return;
  }
  add_entry(od, FS_SERVER_ENTRY_CLIENT, NULL, KEVENT_CAN_READ, NULL, oflags,
            NULL, 0);
}

// A SEEK_END's answer, from the size its stat op put in r->stat.
static err_t seek_end(struct fs_server_request *r, err_t status,
                      u64 *out_position) {
  i64 target;
  if (ERROR_SUCCESS != status) {
    return status;
  }
  if (__builtin_add_overflow((i64)r->stat.st_size, (i64)r->offset, &target)) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (target < 0) {
    return ERROR_INVALID_ARGUMENT;
  }
  // Closed meanwhile, its slot possibly taken by another connection.
  if (!r->conn->in_use || r->conn->od != r->connection) {
    return ERROR_INVALID_OD;
  }
  r->conn->position = (u64)target;
  *out_position = (u64)target;
  return ERROR_SUCCESS;
}

// The bytes of an answer at `from`, at most `max`, into the reply. `from` is
// already there when the op wrote into g_reply during its call.
static size_t reply_data(const struct fs_server_request *r,
                         struct fs_reply *reply, const void *from, size_t max,
                         size_t length) {
  size_t n = length < max ? length : max;
  if (0 == n) {
    return 0;
  }
  if (!r->output_in_reply) {
    memcpy(reply->data, from, n);
  }
  return n;
}

static void relay_read_done(struct fs_server_request *inner, err_t status);

bool fs_server_complete(struct fs_server_request *r, err_t status) {
  // A read a relay made: there is no client to answer.
  if (-1 == r->reply_od) {
    relay_read_done(r, status);
    return true;
  }
  size_t length = r->length;
  struct fs_reply *reply = r->output_in_reply ? &g_reply : &g_answer;
  size_t data_len = 0;
  int attached = r->handoff;
  memset(reply, 0, FS_REPLY_HEADER_SIZE);
  reply->status = status;
  reply->handle = r->handle;
  switch (r->op) {
  case FS_OP_OPEN:
    if (ERROR_SUCCESS == status && -1 != r->server) {
      register_new_conn(r->server, r->flags);
      if (0 != r->handle) {
        fs_server_inherit_buffer(r->connection, r->server, r->handle);
      }
    }
    if (ERROR_SUCCESS == status && 0 != r->stat.st_mode) {
      memcpy(reply->data, &r->stat, sizeof(r->stat));
      data_len = sizeof(r->stat);
      reply->length = sizeof(r->stat);
    }
    break;
  case FS_OP_READ:
    data_len = reply_data(r, reply, r->buf, r->count, length);
    reply->length = data_len;
    break;
  case FS_OP_READ_BUF:
  case FS_OP_READ_BUFV:
  case FS_OP_WRITE_BUF:
  case FS_OP_WRITE_BUFV:
    reply->length = length < r->count ? length : r->count;
    break;
  case FS_OP_GETDENT:
    if (ERROR_SUCCESS == status && 0 == length) {
      reply->status = ERROR_END_OF_DIRECTORY;
      break;
    }
    if (ERROR_SUCCESS == status) {
      data_len = reply_data(r, reply, r->buf, r->count, length);
      reply->length = data_len;
    }
    break;
  case FS_OP_STAT:
    if (ERROR_SUCCESS == status) {
      memcpy(reply->data, &r->stat, sizeof(r->stat));
      data_len = sizeof(r->stat);
      reply->length = sizeof(r->stat);
    }
    break;
  case FS_OP_SEEK:
    reply->length = length;
    if (r->seek_end) {
      reply->status = seek_end(r, status, &reply->length);
    }
    break;
  case FS_OP_CTL:
    if (ERROR_SUCCESS != status) {
      attached = -1;
      break;
    }
    data_len = reply_data(r, reply, r->out, r->out_max, length);
    reply->length = data_len;
    break;
  default:
    reply->length = length;
    break;
  }
  bool delivered =
      reply_send(r->reply_od, reply, FS_REPLY_HEADER_SIZE + data_len, attached);
  cursor_end(r, delivered, reply->status, reply->length);
  // A WATCH answered with success leaves its channel to the server.
  bool reply_kept = false;
  if (FS_OP_WATCH == r->op) {
    reply_kept = ERROR_SUCCESS == status;
  }
  // polls_answer() tells the client to send again on this channel.
  if (ERROR_BACKEND_QUEUE_FULL == status) {
    sa_assert_check(r->conn->in_use && r->conn->od == r->connection);
    if (delivered) {
      reply_kept = poll_park(r->connection, r->reply_od, FS_POLL_OUT);
      if (!reply_kept) {
        // A client that answers several writes on one channel holds its
        // writer, so closing our end would not tell it to send again.
        memset(&g_answer, 0, FS_REPLY_HEADER_SIZE);
        reply_send(r->reply_od, &g_answer, FS_REPLY_HEADER_SIZE, -1);
      }
    }
  }
  if (!reply_kept) {
    sa_close(r->reply_od);
  }
  sa_close(r->offered);
  sa_close(r->handoff);
  if (r->transfer) {
    transfer_end(r->transfer);
  }
  if (r->input) {
    r->input->held = false;
  }
  request_free(r);
  return delivered;
}

// What an op returned: its answer, or ERROR_COMPLETES_LATER when it kept `r`,
// which may already be answered and gone.
static void op_returned(struct fs_server_request *r, err_t status) {
  if (ERROR_COMPLETES_LATER == status) {
    return;
  }
  fs_server_complete(r, status);
}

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
  int n = snprintf(out, out_size, "%s%s%s", scope, ('\0' != *scope) ? "/" : "",
                   rel);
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

static bool op_takes_od(i32 op) {
  switch (op) {
  case FS_OP_OPEN:
  case FS_OP_ATTACH:
  case FS_OP_GET_BUF:
  case FS_OP_RELAY:
    return true;
  default:
    return false;
  }
}

// Every path-taking op resolves its path here and nowhere else.
static bool request_path(struct fs_server_request *r, struct fs_request *req,
                         size_t body_len) {
  size_t end = body_len < FS_PATH_MAX ? body_len : FS_PATH_MAX - 1;
  req->path[end] = '\0';
  return path_resolve(r->conn, req->path, r->path);
}

// The `count` input bytes at `from`, inside the received request, which the
// request holds until it is answered.
static void request_input(struct fs_server_request *r, void *from,
                          size_t count) {
  r->buf = from;
  r->count = count;
  r->input = g_receive;
  g_receive->held = true;
}

// Where the op answers into, unless it brings its own.
static void *request_output(struct fs_server_request *r) {
  if (g_own_output & ((u64)1 << r->op)) {
    return NULL;
  }
  r->output_in_reply = true;
  return g_reply.data;
}

static void handle_open(struct fs_server_request *r, struct fs_request *req,
                        size_t body_len, int supplied) {
  r->offered = supplied;
  // Without this a read-only connection hands out read-write children,
  // so a caller can reopen its way back to the access it was denied.
  r->flags = (int)req->arg & (r->conn->oflags | ~O_ACCMODE);
  if (0 != req->handle) {
    if (!buffer_find(r->conn, req->handle)) {
      fs_server_complete(r, ERROR_INVALID_ARGUMENT);
      return;
    }
    r->handle = req->handle;
  }
  if (!request_path(r, req, body_len)) {
    fs_server_complete(r, ERROR_NO_FILE);
    return;
  }
  if (r->flags & (O_CREAT | O_TRUNC)) {
    if (!fs_conn_writable(r->conn)) {
      fs_server_complete(r, ERROR_PERMISSION_DENIED);
      return;
    }
  }
  if (!g_ops->open) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  op_returned(r, g_ops->open(r));
}

static void run_read(struct fs_server_request *r, struct fs_request *req) {
  if (!fs_conn_readable(r->conn)) {
    fs_server_complete(r, ERROR_PERMISSION_DENIED);
    return;
  }
  if (!request_offset(r->conn, req->offset, &r->at_cursor, &r->offset)) {
    fs_server_complete(r, ERROR_OD_HAS_NO_LSEEK);
    return;
  }
  r->flags = r->conn->oflags;
  if (!g_ops->read) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  cursor_begin(r);
  op_returned(r, g_ops->read(r));
}

static void handle_read(struct fs_server_request *r, struct fs_request *req) {
  r->count = req->arg < FS_DATA_MAX ? req->arg : FS_DATA_MAX;
  r->buf = request_output(r);
  run_read(r, req);
}

static void handle_read_buf(struct fs_server_request *r, struct fs_request *req,
                            size_t body_len) {
  struct fs_server_buffer *buffer;
  u8 *at;
  if (!buffer_range(r->conn, req, body_len, &buffer, &at)) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  buffer->in_flight++;
  r->transfer = buffer;
  r->buffer_ctx = buffer->ctx;
  r->buffer_offset = req->buffer_offset;
  r->buf = at;
  r->count = req->arg < g_transfer_max ? req->arg : g_transfer_max;
  run_read(r, req);
}

// Every range inside the buffer, and the bytes they hold in all.
static bool bufv_ranges(const struct fs_server_buffer *b,
                        const struct fs_buf_range *ranges, u64 count,
                        u64 *out_total) {
  u64 total = 0;
  for (u64 i = 0; i < count; i++) {
    if (ranges[i].buffer_offset > b->length ||
        ranges[i].length > b->length - ranges[i].buffer_offset) {
      return false;
    }
    if (__builtin_add_overflow(total, ranges[i].length, &total)) {
      return false;
    }
  }
  *out_total = total;
  return true;
}

static void handle_read_bufv(struct fs_server_request *r,
                             struct fs_request *req, size_t body_len) {
  u64 total;
  if (!g_ops->read_bufv) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  if (0 == req->arg || req->arg > FS_BUFV_MAX ||
      body_len < req->arg * sizeof(req->ranges[0])) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  struct fs_server_buffer *buffer = buffer_find(r->conn, req->handle);
  if (!buffer) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  if (!bufv_ranges(buffer, req->ranges, req->arg, &total)) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  if (!fs_conn_readable(r->conn)) {
    fs_server_complete(r, ERROR_PERMISSION_DENIED);
    return;
  }
  if (!request_offset(r->conn, req->offset, &r->at_cursor, &r->offset)) {
    fs_server_complete(r, ERROR_OD_HAS_NO_LSEEK);
    return;
  }
  buffer->in_flight++;
  r->transfer = buffer;
  r->buffer_ctx = buffer->ctx;
  r->buf = buffer->base;
  r->count = total < g_transfer_max ? total : g_transfer_max;
  // The ranges lie in the received request, held until it is answered.
  r->ranges = req->ranges;
  r->range_count = req->arg;
  r->input = g_receive;
  g_receive->held = true;
  r->flags = r->conn->oflags;
  cursor_begin(r);
  op_returned(r, g_ops->read_bufv(r));
}

static void run_write(struct fs_server_request *r, struct fs_request *req) {
  struct fs_server_entry *conn = r->conn;
  // No open is involved here, so the flag mask on open cannot gate it.
  if (!fs_conn_writable(conn)) {
    fs_server_complete(r, ERROR_PERMISSION_DENIED);
    return;
  }
  if (!request_offset(conn, req->offset, &r->at_cursor, &r->offset)) {
    fs_server_complete(r, ERROR_OD_HAS_NO_LSEEK);
    return;
  }
  r->flags = conn->oflags;
  if (!g_ops->write) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  cursor_begin(r);
  op_returned(r, g_ops->write(r));
}

static void handle_write(struct fs_server_request *r, struct fs_request *req,
                         size_t body_len) {
  size_t count = req->arg < body_len ? req->arg : body_len;
  request_input(r, req->data, count);
  run_write(r, req);
}

static void handle_write_buf(struct fs_server_request *r,
                             struct fs_request *req, size_t body_len) {
  struct fs_server_buffer *buffer;
  u8 *at;
  if (!buffer_range(r->conn, req, body_len, &buffer, &at)) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  buffer->in_flight++;
  r->transfer = buffer;
  r->buffer_ctx = buffer->ctx;
  r->buffer_offset = req->buffer_offset;
  r->buf = at;
  r->count = req->arg < g_transfer_max ? req->arg : g_transfer_max;
  run_write(r, req);
}

static void handle_write_bufv(struct fs_server_request *r,
                              struct fs_request *req, size_t body_len) {
  u64 total;
  if (!g_ops->write_bufv) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  if (0 == req->arg || req->arg > FS_BUFV_MAX ||
      body_len < req->arg * sizeof(req->ranges[0])) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  struct fs_server_buffer *buffer = buffer_find(r->conn, req->handle);
  if (!buffer) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  if (!bufv_ranges(buffer, req->ranges, req->arg, &total)) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  if (!fs_conn_writable(r->conn)) {
    fs_server_complete(r, ERROR_PERMISSION_DENIED);
    return;
  }
  if (!request_offset(r->conn, req->offset, &r->at_cursor, &r->offset)) {
    fs_server_complete(r, ERROR_OD_HAS_NO_LSEEK);
    return;
  }
  buffer->in_flight++;
  r->transfer = buffer;
  r->buffer_ctx = buffer->ctx;
  r->buf = buffer->base;
  r->count = total < g_transfer_max ? total : g_transfer_max;
  // The ranges lie in the received request, held until it is answered.
  r->ranges = req->ranges;
  r->range_count = req->arg;
  r->input = g_receive;
  g_receive->held = true;
  r->flags = r->conn->oflags;
  cursor_begin(r);
  op_returned(r, g_ops->write_bufv(r));
}

// Bounds one read, so the first bytes reach the sink before a large region
// is full.
#define FS_SERVER_RELAY_CHUNK 262144

// One FS_OP_RELAY: ops->read into the region, FS_OP_WRITE_BUFs of that to the
// sink until it has all of it, then the next read.
struct fs_server_relay {
  // Its `length` counts the bytes the sink has taken.
  struct fs_server_request *request;
  struct fs_server_buffer *buffer;
  u64 generation;
  // The three ods are ours until the relay ends.
  int sink;
  int sink_reply_reader;
  int sink_reply_writer;
  u64 sink_handle;
  u64 sink_offset;
  size_t region_offset;
  size_t region_length;
  u64 offset;
  u64 remaining;
  // The bytes read and not yet taken by the sink.
  size_t chunk_offset;
  size_t chunk_length;
  bool reading;
  bool writing;
  // The sink answered ERROR_BACKEND_QUEUE_FULL: its next message on
  // sink_reply_reader says to send the write again.
  bool sink_full;
  // The client closed the reply channel while `reading`.
  bool cancelled;
};

static void relay_end(struct fs_server_relay *relay, err_t status) {
  struct fs_server_request *r = relay->request;
  remove_entry(r->reply_od);
  remove_entry(relay->sink_reply_reader);
  remove_entry(relay->sink);
  sa_close(relay->sink_reply_reader);
  sa_close(relay->sink_reply_writer);
  sa_close(relay->sink);
  free(relay);
  if (ERROR_SUCCESS != status) {
    if (r->length > 0) {
      status = ERROR_PARTIAL_PROGRESS;
    }
  }
  fs_server_complete(r, status);
}

static void relay_read(struct fs_server_relay *relay) {
  struct fs_server_request *outer = relay->request;
  struct fs_server_entry *conn = outer->conn;
  // Closed meanwhile, its slot possibly taken by another connection.
  if (!conn->in_use || conn->generation != relay->generation) {
    relay_end(relay, ERROR_RELAY_SOURCE_FAILED);
    return;
  }
  struct fs_server_request *inner = request_new();
  if (!inner) {
    relay_end(relay, ERROR_RELAY_INIT_FAILED);
    return;
  }
  size_t count = FS_SERVER_RELAY_CHUNK;
  if (count > g_transfer_max) {
    count = g_transfer_max;
  }
  if (count > relay->region_length) {
    count = relay->region_length;
  }
  if (count > relay->remaining) {
    count = (size_t)relay->remaining;
  }
  *inner = (struct fs_server_request){
      .connection = outer->connection,
      .offered = -1,
      .listener = -1,
      .handoff = -1,
      .server = -1,
      .op = FS_OP_READ_BUF,
      .reply_od = -1,
      .relay = relay,
      .conn = conn,
      .flags = conn->oflags,
      .offset = relay->offset,
      .buf = relay->buffer->base + relay->region_offset,
      .count = count,
      .buffer_ctx = relay->buffer->ctx,
      .buffer_offset = relay->region_offset,
  };
  relay->reading = true;
  // ops->read may ask for the connection's context, which
  // fs_server_dispatch() sets only around a request it received.
  g_current_ctx = conn->ctx;
  g_current_ctx_type = conn->ctx_type;
  g_current_oflags = conn->oflags;
  err_t status = g_ops->read(inner);
  g_current_ctx = NULL;
  g_current_ctx_type = 0;
  g_current_oflags = 0;
  op_returned(inner, status);
}

static void relay_write(struct fs_server_relay *relay) {
  err_t e = fs_write_buf_send(relay->sink, relay->sink_reply_writer,
                              relay->sink_handle, relay->chunk_offset,
                              relay->chunk_length, relay->sink_offset);
  if (ERROR_WRITE_WOULD_BLOCK == e) {
    // Waiting for room in the sink's queue here would stall every client.
    struct fs_server_entry *room =
        add_entry(relay->sink, FS_SERVER_ENTRY_RELAY, NULL, KEVENT_CAN_WRITE,
                  NULL, O_RDWR, NULL, 0);
    if (!room) {
      relay_end(relay, ERROR_RELAY_INIT_FAILED);
      return;
    }
    room->relay = relay;
    return;
  }
  if (ERROR_SUCCESS != e) {
    relay_end(relay, ERROR_RELAY_SINK_FAILED);
    return;
  }
  relay->writing = true;
}

static void relay_read_done(struct fs_server_request *inner, err_t status) {
  struct fs_server_relay *relay = inner->relay;
  size_t n = inner->length < inner->count ? inner->length : inner->count;
  request_free(inner);
  relay->reading = false;
  if (relay->cancelled) {
    relay_end(relay, ERROR_SUCCESS);
    return;
  }
  if (ERROR_SUCCESS != status) {
    relay_end(relay, ERROR_RELAY_SOURCE_FAILED);
    return;
  }
  // The end of the resource.
  if (0 == n) {
    relay_end(relay, ERROR_SUCCESS);
    return;
  }
  relay->chunk_offset = relay->region_offset;
  relay->chunk_length = n;
  relay->offset += n;
  relay->remaining -= n;
  relay_write(relay);
}

static void relay_write_done(struct fs_server_relay *relay) {
  size_t n = 0;
  relay->writing = false;
  err_t e = fs_buf_result_on(relay->sink_reply_reader, &n);
  if (ERROR_BACKEND_QUEUE_FULL == e) {
    relay->sink_full = true;
    return;
  }
  if (ERROR_SUCCESS != e) {
    relay_end(relay, ERROR_RELAY_SINK_FAILED);
    return;
  }
  // More than it was sent: nothing this sink says can be relied on.
  if (n > relay->chunk_length) {
    relay_end(relay, ERROR_RELAY_SINK_FAILED);
    return;
  }
  // It takes no more.
  if (0 == n) {
    relay_end(relay, ERROR_SUCCESS);
    return;
  }
  relay->request->length += n;
  relay->chunk_offset += n;
  relay->chunk_length -= n;
  if (FS_OFFSET_CURSOR != relay->sink_offset) {
    relay->sink_offset += n;
  }
  if (relay->chunk_length > 0) {
    relay_write(relay);
    return;
  }
  if (0 == relay->remaining) {
    relay_end(relay, ERROR_SUCCESS);
    return;
  }
  relay_read(relay);
}

// The message a sink sends after ERROR_BACKEND_QUEUE_FULL. Only its arrival
// counts.
static void relay_sink_has_room(struct fs_server_relay *relay) {
  size_t unused = 0;
  relay->sink_full = false;
  err_t e = fs_buf_result_on(relay->sink_reply_reader, &unused);
  if (ERROR_SUCCESS != e) {
    relay_end(relay, ERROR_RELAY_SINK_FAILED);
    return;
  }
  relay_write(relay);
}

static void relay_cancel(struct fs_server_relay *relay) {
  // ops->read holds the read's request; the relay ends when it is answered.
  if (relay->reading) {
    // Closed stays reported, so the entry cannot wait for relay_end().
    remove_entry(relay->request->reply_od);
    relay->cancelled = true;
    return;
  }
  relay_end(relay, ERROR_SUCCESS);
}

// Takes `sink` and both ends of the channel the sink answers on.
static void handle_relay(struct fs_server_request *r, struct fs_request *req,
                         size_t body_len, int sink, int sink_reply_reader,
                         int sink_reply_writer) {
  err_t e = ERROR_RELAY_INIT_FAILED;
  struct fs_server_buffer *buffer;
  struct fs_server_relay *relay;
  struct fs_server_entry *watch;
  struct fs_server_entry *answers;
  if (-1 == sink || -1 == sink_reply_reader || -1 == sink_reply_writer) {
    goto err_handle_relay;
  }
  // The bytes of a write that fails must not be lost, so the read has to be
  // one that can be made again.
  if (!g_ops->read || FS_SERVER_OFFSETS_SEEKABLE != g_offsets) {
    e = ERROR_OPERATION_NOT_SUPPORTED;
    goto err_handle_relay;
  }
  if (body_len < sizeof(req->relay)) {
    goto err_handle_relay;
  }
  buffer = buffer_find(r->conn, req->handle);
  if (!buffer) {
    goto err_handle_relay;
  }
  if (0 == req->relay.buffer_length ||
      req->relay.buffer_offset > buffer->length ||
      req->relay.buffer_length > buffer->length - req->relay.buffer_offset) {
    goto err_handle_relay;
  }
  if (!fs_conn_readable(r->conn)) {
    goto err_handle_relay;
  }
  if (!request_offset(r->conn, req->offset, &r->at_cursor, &r->offset)) {
    goto err_handle_relay;
  }
  relay = malloc(sizeof(*relay));
  if (!relay) {
    goto err_handle_relay;
  }
  // Registered for no events, so kpoll reports only the client closing it.
  watch = add_entry(r->reply_od, FS_SERVER_ENTRY_RELAY, NULL, 0, NULL, O_RDWR,
                    NULL, 0);
  if (!watch) {
    goto err_handle_relay_relay;
  }
  watch->relay = relay;
  answers = add_entry(sink_reply_reader, FS_SERVER_ENTRY_RELAY, NULL,
                      KEVENT_CAN_READ, NULL, O_RDWR, NULL, 0);
  if (!answers) {
    goto err_handle_relay_watch;
  }
  answers->relay = relay;
  *relay = (struct fs_server_relay){
      .request = r,
      .buffer = buffer,
      .generation = r->conn->generation,
      .sink = sink,
      .sink_reply_reader = sink_reply_reader,
      .sink_reply_writer = sink_reply_writer,
      .sink_handle = req->relay.sink_handle,
      .sink_offset = req->relay.sink_offset,
      .region_offset = req->relay.buffer_offset,
      .region_length = req->relay.buffer_length,
      .offset = r->offset,
      .remaining = req->arg,
  };
  buffer->in_flight++;
  r->transfer = buffer;
  r->relay = relay;
  cursor_begin(r);
  if (0 == relay->remaining) {
    relay_end(relay, ERROR_SUCCESS);
    return;
  }
  relay_read(relay);
  return;
err_handle_relay_watch:
  remove_entry(r->reply_od);
err_handle_relay_relay:
  free(relay);
err_handle_relay:
  sa_close(sink);
  sa_close(sink_reply_reader);
  sa_close(sink_reply_writer);
  fs_server_complete(r, e);
}

static void handle_attach(struct fs_server_request *r, struct fs_request *req,
                          int supplied) {
  if (-1 == supplied) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  err_t e = buffer_attach(r->conn, supplied, req->arg, &r->handle);
  if (ERROR_SUCCESS != e) {
    sa_close(supplied);
  }
  fs_server_complete(r, e);
}

static void handle_get_buf(struct fs_server_request *r, struct fs_request *req,
                           int supplied) {
  int shm;
  if (-1 == supplied) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  err_t e = sa_shm_create_from(supplied, req->arg, &shm);
  sa_close(supplied);
  if (ERROR_SUCCESS != e) {
    fs_server_complete(r, e);
    return;
  }
  // The buffer keeps `shm`; the client gets a dup of it.
  e = sa_dup(shm, 0, &r->handoff);
  if (ERROR_SUCCESS != e) {
    sa_close(shm);
    fs_server_complete(r, e);
    return;
  }
  e = buffer_attach(r->conn, shm, req->arg, &r->handle);
  if (ERROR_SUCCESS != e) {
    sa_close(shm);
    fs_server_complete(r, e);
    return;
  }
  fs_server_complete(r, ERROR_SUCCESS);
}

static void handle_detach(struct fs_server_request *r, struct fs_request *req) {
  u64 id = req->handle;
  struct fs_server_buffer *b = buffer_find(r->conn, id);
  if (!b) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  u64 idx = id - 1;
  r->conn->buffers[idx / 64] &= ~((u64)1 << (idx % 64));
  buffer_unhold(b);
  fs_server_complete(r, ERROR_SUCCESS);
}

static void handle_ctl(struct fs_server_request *r, struct fs_request *req,
                       size_t body_len) {
  size_t in_len = req->arg < body_len ? req->arg : body_len;
  if (!g_ops->ctl) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  request_input(r, req->data, in_len);
  r->out = request_output(r);
  r->out_max = FS_DATA_MAX;
  op_returned(r, g_ops->ctl(r));
}

static void handle_getdent(struct fs_server_request *r,
                           struct fs_request *req) {
  size_t size = req->arg < FS_DATA_MAX ? req->arg : FS_DATA_MAX;
  if (size < FS_DIRENT_SIZE(255)) {
    size = FS_DIRENT_SIZE(255);
  }
  if (!g_ops->getdent) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  r->offset = req->offset;
  r->buf = request_output(r);
  r->count = size;
  op_returned(r, g_ops->getdent(r));
}

static void handle_stat(struct fs_server_request *r) {
  if (!g_ops->stat) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  op_returned(r, g_ops->stat(r));
}

static void handle_mkdir(struct fs_server_request *r, struct fs_request *req,
                         size_t body_len) {
  if (!request_path(r, req, body_len)) {
    fs_server_complete(r, ERROR_NO_FILE);
    return;
  }
  if (!fs_conn_writable(r->conn)) {
    fs_server_complete(r, ERROR_PERMISSION_DENIED);
    return;
  }
  if (!g_ops->mkdir) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  r->flags = (int)req->arg;
  op_returned(r, g_ops->mkdir(r));
}

static void handle_unlink(struct fs_server_request *r, struct fs_request *req,
                          size_t body_len) {
  if (!request_path(r, req, body_len)) {
    fs_server_complete(r, ERROR_NO_FILE);
    return;
  }
  if (!fs_conn_writable(r->conn)) {
    fs_server_complete(r, ERROR_PERMISSION_DENIED);
    return;
  }
  if (!g_ops->unlink) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  op_returned(r, g_ops->unlink(r));
}

static void handle_watch(struct fs_server_request *r, struct fs_request *req,
                         size_t body_len) {
  if (!request_path(r, req, body_len)) {
    fs_server_complete(r, ERROR_NO_FILE);
    return;
  }
  if (!fs_conn_readable(r->conn)) {
    fs_server_complete(r, ERROR_PERMISSION_DENIED);
    return;
  }
  if (!g_ops->watch) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  r->listener = r->reply_od;
  op_returned(r, g_ops->watch(r));
}

static void handle_rmdir(struct fs_server_request *r, struct fs_request *req,
                         size_t body_len) {
  bool dotdot;
  if (!request_path(r, req, body_len)) {
    fs_server_complete(r, ERROR_NO_FILE);
    return;
  }
  if (!fs_conn_writable(r->conn)) {
    fs_server_complete(r, ERROR_PERMISSION_DENIED);
    return;
  }
  if (path_ends_in_dot(req->path, &dotdot)) {
    fs_server_complete(r, dotdot ? ERROR_FILE_ALREADY_EXISTS
                                 : ERROR_INVALID_ARGUMENT);
    return;
  }
  if (!g_ops->rmdir) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  op_returned(r, g_ops->rmdir(r));
}

// data[] holds the source path in its first FS_PATH_MAX bytes and the
// destination after them.
static void handle_rename(struct fs_server_request *r, struct fs_request *req,
                          size_t body_len) {
  char *raw_to = (char *)req->data + FS_PATH_MAX;
  size_t to_len = body_len > FS_PATH_MAX ? body_len - FS_PATH_MAX : 0;
  bool dotdot;
  if (0 == to_len) {
    fs_server_complete(r, ERROR_NO_FILE);
    return;
  }
  raw_to[to_len < FS_PATH_MAX ? to_len : FS_PATH_MAX - 1] = '\0';
  if (!request_path(r, req, body_len)) {
    fs_server_complete(r, ERROR_NO_FILE);
    return;
  }
  if (!path_resolve(r->conn, raw_to, r->to)) {
    fs_server_complete(r, ERROR_NO_FILE);
    return;
  }
  if (!fs_conn_writable(r->conn)) {
    fs_server_complete(r, ERROR_PERMISSION_DENIED);
    return;
  }
  if (path_ends_in_dot(req->path, &dotdot)) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  if (path_ends_in_dot(raw_to, &dotdot)) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  if (!g_ops->rename) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  op_returned(r, g_ops->rename(r));
}

static void handle_truncate(struct fs_server_request *r,
                            struct fs_request *req) {
  // POSIX: EBADF for a descriptor not open for writing.
  if (!fs_conn_writable(r->conn)) {
    fs_server_complete(r, ERROR_INVALID_OD);
    return;
  }
  if (!g_ops->truncate) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  r->offset = req->offset;
  op_returned(r, g_ops->truncate(r));
}

static void handle_chmod(struct fs_server_request *r, struct fs_request *req) {
  if (!fs_conn_writable(r->conn)) {
    fs_server_complete(r, ERROR_PERMISSION_DENIED);
    return;
  }
  if (!g_ops->chmod) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  r->flags = (int)req->arg;
  op_returned(r, g_ops->chmod(r));
}

static void handle_sync(struct fs_server_request *r) {
  if (!g_ops->sync) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  op_returned(r, g_ops->sync(r));
}

static void handle_poll(struct fs_server_request *r, struct fs_request *req) {
  u32 events = (u32)req->arg;
  if (!client_reports_ready(r->conn)) {
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
  u32 revents = client_ready(r->conn) & (events | FS_POLL_HUP | FS_POLL_ERR);
  if (0 == revents && (req->arg & FS_POLL_WAIT)) {
    // The parked poll owns reply_od from here on.
    if (poll_park(r->connection, r->reply_od, events)) {
      request_free(r);
      return;
    }
  }
  r->length = revents;
  fs_server_complete(r, ERROR_SUCCESS);
}

static void handle_seek(struct fs_server_request *r, struct fs_request *req) {
  u64 whence = req->arg;
  i64 base;
  i64 target;
  if (FS_SERVER_OFFSETS_SEEKABLE != g_offsets) {
    fs_server_complete(r, ERROR_OD_HAS_NO_LSEEK);
    return;
  }
  if (SEEK_SET == whence) {
    base = 0;
  } else if (SEEK_CUR == whence) {
    base = (i64)r->conn->position;
  } else if (SEEK_END == whence) {
    // Moved by fs_server_complete() once the stat op has the size.
    if (!g_ops->stat) {
      fs_server_complete(r, ERROR_OD_HAS_NO_LSEEK);
      return;
    }
    r->seek_end = true;
    r->offset = req->offset;
    op_returned(r, g_ops->stat(r));
    return;
  } else {
    fs_server_complete(r, ERROR_INVALID_WHENCE);
    return;
  }
  if (__builtin_add_overflow(base, (i64)req->offset, &target)) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  if (target < 0) {
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return;
  }
  r->conn->position = (u64)target;
  r->length = (u64)target;
  fs_server_complete(r, ERROR_SUCCESS);
}

static void handle_setfl(struct fs_server_request *r, struct fs_request *req) {
  struct fs_server_entry *conn = r->conn;
  conn->oflags = (conn->oflags & ~O_NONBLOCK) | ((int)req->arg & O_NONBLOCK);
  fs_server_complete(r, ERROR_SUCCESS);
}

static void handle_close(struct fs_server_request *r) {
  remove_entry(r->connection);
  if (g_ops->close) {
    g_ops->close(r->connection);
  }
  fs_server_complete(r, ERROR_SUCCESS);
}

// The two sink reply ods are -1 unless the op is FS_OP_RELAY.
static void handle(struct fs_server_request *r, struct fs_request *req,
                   size_t body_len, int supplied, int sink_reply_reader,
                   int sink_reply_writer) {
  switch (req->op) {
  case FS_OP_OPEN:
    handle_open(r, req, body_len, supplied);
    return;
  case FS_OP_READ:
    handle_read(r, req);
    return;
  case FS_OP_READ_BUF:
    handle_read_buf(r, req, body_len);
    return;
  case FS_OP_READ_BUFV:
    handle_read_bufv(r, req, body_len);
    return;
  case FS_OP_WRITE:
    handle_write(r, req, body_len);
    return;
  case FS_OP_WRITE_BUF:
    handle_write_buf(r, req, body_len);
    return;
  case FS_OP_WRITE_BUFV:
    handle_write_bufv(r, req, body_len);
    return;
  case FS_OP_RELAY:
    handle_relay(r, req, body_len, supplied, sink_reply_reader,
                 sink_reply_writer);
    return;
  case FS_OP_ATTACH:
    handle_attach(r, req, supplied);
    return;
  case FS_OP_GET_BUF:
    handle_get_buf(r, req, supplied);
    return;
  case FS_OP_DETACH:
    handle_detach(r, req);
    return;
  case FS_OP_CTL:
    handle_ctl(r, req, body_len);
    return;
  case FS_OP_GETDENT:
    handle_getdent(r, req);
    return;
  case FS_OP_STAT:
    handle_stat(r);
    return;
  case FS_OP_MKDIR:
    handle_mkdir(r, req, body_len);
    return;
  case FS_OP_UNLINK:
    handle_unlink(r, req, body_len);
    return;
  case FS_OP_RMDIR:
    handle_rmdir(r, req, body_len);
    return;
  case FS_OP_RENAME:
    handle_rename(r, req, body_len);
    return;
  case FS_OP_WATCH:
    handle_watch(r, req, body_len);
    return;
  case FS_OP_TRUNCATE:
    handle_truncate(r, req);
    return;
  case FS_OP_CHMOD:
    handle_chmod(r, req);
    return;
  case FS_OP_SYNC:
    handle_sync(r);
    return;
  case FS_OP_POLL:
    handle_poll(r, req);
    return;
  case FS_OP_SEEK:
    handle_seek(r, req);
    return;
  case FS_OP_SETFL:
    handle_setfl(r, req);
    return;
  case FS_OP_CLOSE:
    handle_close(r);
    return;
  default:
    fs_server_complete(r, ERROR_OPERATION_NOT_SUPPORTED);
    return;
  }
}

// False once `conn` has no request waiting. `timeout` 0 never waits for one.
static bool try_handle_one(struct fs_server_entry *conn, u64 timeout) {
  int conn_od = conn->od;
  u64 n;
  u64 incoming_count = 0;
  int incoming[4];
  g_receive = receive_free();
  if (!g_receive) {
    LOG("no memory to receive a request on od=%d into\n", conn_od);
    return false;
  }
  struct fs_request *req = &g_receive->req;
  err_t e = sa_ipc_recv(conn_od, req, sizeof(*req), &n, incoming, 4,
                        &incoming_count, timeout);
  if (ERROR_IPC_CHANNEL_CLOSED == e) {
    // Closed and drained. Without remove_entry() the slot is never reused
    // and every scan grows by one per closed connection.
    remove_entry(conn_od);
    if (g_ops->close) {
      g_ops->close(conn_od);
    }
    return true;
  }
  if (ERROR_SUCCESS != e) {
    return false;
  }
  // Replies never go over conn_od, which is shared.
  int reply_od = (0 < incoming_count) ? incoming[0] : -1;
  int supplied = (1 < incoming_count) ? incoming[1] : -1;
  // FS_OP_RELAY only: the channel its writes to the sink are answered on.
  int sink_reply_reader = (2 < incoming_count) ? incoming[2] : -1;
  int sink_reply_writer = (3 < incoming_count) ? incoming[3] : -1;
  if (n < FS_REQUEST_HEADER_SIZE) {
    sa_close(reply_od);
    sa_close(supplied);
    sa_close(sink_reply_reader);
    sa_close(sink_reply_writer);
    return false;
  }
  if (!op_takes_od(req->op)) {
    sa_close(supplied);
    supplied = -1;
  }
  if (FS_OP_RELAY != req->op) {
    sa_close(sink_reply_reader);
    sa_close(sink_reply_writer);
    sink_reply_reader = -1;
    sink_reply_writer = -1;
  }
  if (-1 == reply_od) {
    // There is nowhere to answer; the sender's timeout reports it.
    sa_close(supplied);
    sa_close(sink_reply_reader);
    sa_close(sink_reply_writer);
    return true;
  }
  struct fs_server_request *r = request_new();
  if (!r) {
    sa_close(supplied);
    sa_close(sink_reply_reader);
    sa_close(sink_reply_writer);
    reply_status(reply_od, ERROR_NO_MEMORY, 0);
    return true;
  }
  *r = (struct fs_server_request){
      .connection = conn_od,
      .offered = -1,
      .listener = -1,
      .handoff = -1,
      .server = -1,
      .op = req->op,
      .reply_od = reply_od,
      .conn = conn,
  };
  // Bytes past `n` are a previous request's, not this one's.
  handle(r, req, (size_t)n - FS_REQUEST_HEADER_SIZE, supplied,
         sink_reply_reader, sink_reply_writer);
  return true;
}

// Collected by fs_server_wait(), consumed by the fs_server_dispatch()
// that follows it.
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
  size_t pending = g_pending_kpoll_count;
  g_pending_kpoll_count = 0;
  if (pending > 0) {
    memcpy(g_events, g_pending_kpoll, pending * sizeof(g_events[0]));
  }
  if (pending < FS_SERVER_MAX_EVENTS) {
    memset(g_events + pending, 0,
           (FS_SERVER_MAX_EVENTS - pending) * sizeof(g_events[0]));
  }
  g_nevents = 0;
  err_t e =
      kpoll(g_kpoll_od, g_events, FS_SERVER_MAX_EVENTS, &g_nevents, timeout_ms);
  if (ERROR_SUCCESS != e && pending > 0) {
    for (size_t i = 0; i < pending; i++) {
      kpoll(g_kpoll_od, &g_pending_kpoll[i], 1, NULL, 0);
    }
    memset(g_events, 0, sizeof(g_events));
    g_nevents = 0;
    kpoll(g_kpoll_od, g_events, FS_SERVER_MAX_EVENTS, &g_nevents, timeout_ms);
  }
}

void fs_server_dispatch(void) {
  size_t nevents = g_nevents;
  g_nevents = 0;

  for (size_t i = 0; i < nevents; i++) {
    int od = g_events[i].od;
    u64 generation = g_events[i].identifier;
    struct fs_server_entry *e = g_events[i].object;
    // An earlier event in this batch can have removed the entry, or
    // removed it and handed the slot to a new entry, even one on the same
    // reused od.
    if (!e || !e->in_use || e->generation != generation || e->held ||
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
      sa_close(od);
      continue;
    }
    if (FS_SERVER_ENTRY_RELAY == e->kind) {
      struct fs_server_relay *relay = e->relay;
      if (od == relay->sink) {
        // The sink's queue has room for the write that found none.
        remove_entry(od);
        relay_write(relay);
        continue;
      }
      if (od != relay->sink_reply_reader) {
        // Its reply channel: the client stopped waiting.
        relay_cancel(relay);
        continue;
      }
      if (relay->sink_full) {
        relay_sink_has_room(relay);
        continue;
      }
      // An answer to no write: this sink is not one we understand.
      if (!relay->writing) {
        relay_end(relay, ERROR_RELAY_SINK_FAILED);
        continue;
      }
      relay_write_done(relay);
      continue;
    }
    if (FS_SERVER_ENTRY_WATCHED == e->kind) {
      void (*on_ready)(int) = e->on_ready;
      // Added with KEVENT_ADD_ONESHOT_OD: kpoll has dropped the listener.
      e->in_use = false;
      e->on_ready = NULL;
      g_entries_free_hint = e->slot;
      if (on_ready) {
        on_ready(od);
      }
      continue;
    }
    // Bounded, so one busy connection cannot keep every other one waiting.
    for (int round = 0; round < FS_SERVER_DRAIN_MAX; round++) {
      // Captured before the call: an EOF removes the entry before ops->close
      // runs, and ops->close still needs the context.
      g_current_ctx = e->ctx;
      g_current_ctx_type = e->ctx_type;
      g_current_oflags = e->oflags;
      bool handled = try_handle_one(e, 0 == round ? TIMEOUT_IPC_DEFAULT : 0);
      g_current_ctx = NULL;
      g_current_ctx_type = 0;
      g_current_oflags = 0;
      if (!handled || !e->in_use || e->generation != generation || e->held ||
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
