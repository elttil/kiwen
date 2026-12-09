// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef KPOLL_H
#define KPOLL_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <stddef.h>
#include <typedefs.h>

#define KEVENT_CAN_READ (1 << 0)
#define KEVENT_CAN_WRITE (1 << 1)
// Report readiness once per change instead of for as long as it holds.
#define KEVENT_EDGE_TRIGGERED (1 << 2)
// There is no KEVENT_IS_CLOSED. A closed peer is not its own event: it
// folds into whichever of CAN_READ/CAN_WRITE the listener asked for, so
// the caller finds out from its own normal recv or send returning
// ERROR_IPC_CHANNEL_CLOSED - rather than from a signal that can race ahead
// of real, still-unread queued data. Watch the od for CAN_READ as normal
// and treat that error as the close.

#define KEVENT_NOP_OD 0
#define KEVENT_ADD_OD 1
#define KEVENT_MOD_OD 2
#define KEVENT_DEL_OD 3
#define KEVENT_KERNEL_RETURN 4
// Same registration as KEVENT_ADD_OD, except the listener tears itself
// down (removed from kpoll->list, not just kpoll->updates) the moment
// it is actually delivered once - for a caller like zap_rs::reactor
// that boxes a one-shot Waker into ev.object and frees it itself via
// Box::from_raw() the first time it comes back: a plain ADD_OD
// listener stays LIVE in kpoll->list forever after firing, so if the
// same od number is ever reused (real, happens under load) the kernel
// delivers that same already-freed object pointer a second time.
#define KEVENT_ADD_ONESHOT_OD 5
// Per-event outcome of an ADD_OD/ADD_ONESHOT_OD this same kpoll() call
// just processed, written back into that event's own .mod in place of
// whatever request value it came in with (ADD_OD and friends are
// consumed - nothing downstream of this call needs the original value
// again). A successful ADD_OD/ADD_ONESHOT_OD is marked with the plain
// KEVENT_KERNEL_RETURN above - same meaning it already has for a real
// output event ("the kernel is done with this slot") - rather than a
// separate _SUCCESS constant, so the existing "skip a stale
// KEVENT_KERNEL_RETURN seen as input" check just above kpoll()'s own
// main loop keeps covering it for free. Only kpoll()'s overall return
// value (ERROR_KPOLL_PARTIAL_FAILURE, see error.h) tells a caller that
// *something* in the batch needs checking at all - a caller that never
// checks the overall return has no reason to go looking at individual
// .mod values either.
#define KEVENT_KERNEL_RETURN_OOM 6
#define KEVENT_KERNEL_RETURN_INVALID_OD 7

struct kevent {
  int od;
  void *object;
  u8 flags;
  u8 mod;
  u8 object_type;
  // Caller-chosen key, opaque to the kernel, for telling apart two
  // registrations that share an od - one od can carry several listeners.
  // MOD_OD/DEL_OD match on (od, identifier) together, not od alone, so one
  // cannot hit the other's registration. Supplied on ADD_OD/ADD_ONESHOT_OD
  // and echoed back on an output event, like `object`. Zero is valid: a
  // caller with one listener per od leaves it at its memset default and
  // gets od-only matching.
  u64 identifier;
};
// zap_rs's Kevent mirrors this layout field for field.
_Static_assert(sizeof(struct kevent) == 32, "struct kevent is ABI");
_Static_assert(offsetof(struct kevent, identifier) == 24,
               "struct kevent is ABI");


// Most events one kpoll() call will accept, registrations and output
// slots together. The kernel runs the whole batch with interrupts masked,
// so this is what bounds that window; without it the only limit is how
// much memory the caller has mapped. A batch past this is rejected whole
// with ERROR_INVALID_ARGUMENT rather than truncated, since a truncated
// batch would silently drop registrations the caller believes landed.
#define KPOLL_MAX_EVENTS 256

err_t kpoll(int od, struct kevent *events, size_t nevents, size_t *nchanges,
            i32 timeout);

// Mints a fresh kpoll od - see SYS_KPOLL_CREATE's comment
// (include/syscalls.h) for why this exists: kpoll() itself has had
// no reachable way to obtain one of these ods at all until this.
err_t sa_kpoll_create(int *out_od);
// kpoll_create() with the allocator named explicitly, for a caller funding
// one on somebody else's behalf. The plain form uses this process's own.
err_t sa_kpoll_create_from(int allocator, int *out_od);
int kpoll_create(void);

#ifdef KERNEL
#include <list.h>
#include <lock.h>
#include <sv.h>

// Plain forward declaration, not a reliance on object.h having fully
// defined this by this point - struct object's own definition
// (object.h) embeds both a struct list_listener_ctx *and* a whole
// struct kpoll by value, so it needs *this* file's DEFINE_LIST_STRUCT
// and struct kpoll definitions below to have already run - the
// #include <object.h> has to come after both, not before, which means
// struct object can only ever be forward-declared this far up. A
// pointer member/parameter doesn't need more.
struct object;
struct task;
struct task_anchor;
struct process;

// Cheap double-teardown guard, kept permanently (not just for this
// investigation): kpoll_teardown_listener() (kpoll.c) is the single
// place a struct listener is ever kfree()'d, and every call site
// reaches it by first pulling a raw pointer out of some list
// (kpoll->list, kpoll->updates, obj->listeners) - a bug anywhere that
// causes the same listener to reach teardown twice would otherwise be
// a silent double-free/use-after-free with no useful signal at the
// fault site. Set LISTENER_MAGIC_LIVE at KEVENT_ADD_OD time,
// LISTENER_MAGIC_DEAD right before the kfree() - a mismatch there logs
// a readable diagnostic and safely no-ops instead of corrupting
// whatever reused the freed allocation.
#define LISTENER_MAGIC_LIVE 0x1115745e4154a11eULL
#define LISTENER_MAGIC_DEAD 0xdeaddeaddeaddeadULL

struct listener {
  lock_t lock;
  int od;
  // Set at ADD_OD/ADD_ONESHOT_OD time from the caller's own
  // ev->identifier, never changed after - see struct kevent's own doc
  // comment on this field. MOD_OD/DEL_OD match od *and* this
  // together (kpoll.c), not od alone.
  u64 identifier;
  void *object;

  // NOTE: These pointers shall be NULL before they are freed. As a
  // result a simple lock on this structure ensures that the pointers
  // remain accesible while the lock is acquired.
  struct kpoll *poll;
  struct object *obj;

  // The task that registered this listener, credited with its wake hints.
  // A reference held, since a listener can outlive the task.
  struct task_anchor *owner;
  // The process whose od table `od` indexes. Compared, never dereferenced.
  struct process *registrant;

  u8 flags;

  bool has_sent_update;
  u8 object_type;

  // Set at KEVENT_ADD_ONESHOT_OD registration time, never changed
  // after. kpoll_final() (kpoll.c) checks this at the point it's about
  // to deliver this listener's event and, if set, tears it down right
  // there instead of leaving it LIVE in kpoll->list for a future od
  // reuse to re-trigger - see KEVENT_ADD_ONESHOT_OD's own comment.
  bool oneshot;

  u64 magic;
};

DEFINE_LIST_STRUCT(list_listener, struct listener *)

struct kpoll {
  lock_t lock;
  // Deliberately a separate lock from `lock` above.
  // object_notify_listeners()/object_invalidate_listeners() acquire
  // listener->lock before touching a listener's owning poll's updates list,
  // while kpoll()/kpoll_final() hold `lock` for the whole syscall body and
  // take listener->lock deep inside it - the opposite order on the same
  // lock. Splitting updates out means anything needing both takes
  // listener->lock first and this one second, consistently.
  lock_t updates_lock;
  // TODO: Make this into a better data structure to find the file
  // descriptor the caller is looking for.(Currently it is O(n))
  struct list_listener_ctx list;
  struct list_listener_ctx updates;
  // Index in `updates` the next kpoll_final() scan starts from.
  u64 updates_cursor;
  // Pays for every registration, the watched object's share included; held
  // until the kpoll is released.
  struct object *payer;

  // Which task to credit a wake hint to. Not "whichever task is inside
  // kpoll() on this poll right now": most of a task's time is spent on
  // per-event work outside kpoll(), so that window misses most real
  // notifications. See struct listener's owner, set once at ADD_OD
  // time, plus task_add_wake_hint()'s accumulating per-task counter.
};

// Only safe to include down here: object.h's own struct object embeds
// a struct kpoll by value (see its union), which needs the
// DEFINE_LIST_STRUCT/struct kpoll above to have already run first -
// including this any earlier left struct object's definition, reached
// via object.h's own #include <sys/kpoll.h> whenever this header is
// the first thing a given .c file includes rather than object.h, with
// an incomplete struct kpoll.
#include <object.h>

// Populates an already-allocated object as a kpoll object, so
// task_kpoll_create() can reuse it directly. Cannot fail: struct kpoll
// lives inline in the object's union, with nothing to allocate.
// `alloc` pays for this kpoll's watch lists and for every struct
// listener added to them.
void kpoll_open(struct object *obj, struct object *alloc);

// Fully unregisters `listener` from whatever external object it's
// watching and frees it - the same teardown kpoll()'s own KEVENT_DEL_OD
// handling does for one listener a caller explicitly asked to stop
// watching (kpoll.c), reused by object_release()'s OBJECT_TYPE_KPOLL case
// to do the same for *every* listener still in kpoll->list when the
// kpoll od itself is closed (object.c). Caller must have already
// removed `listener` from kpoll->list (if it's still there) and must
// not be holding kpoll->lock - see kpoll.c's own KEVENT_DEL_OD comment
// on why that lock has to be released before this runs.
void kpoll_teardown_listener(struct kpoll *kpoll, struct listener *listener);

// Tears down every listener any of `task`'s own open kpoll objects
// has registered against `od` - call this from wherever a single od
// actually closes (task_od_close()/task_exit(), task.c), *before* the
// matching object_release() on that od, so a listener's teardown always
// happens while the task's own reference to the watched object is
// still open. See kpoll.c's own doc comment on this function for why
// that ordering is what makes it safe without reference-counting the
// listener itself.
void kpoll_close_listeners_for_od(struct process *p, int od,
                                  struct object *obj);
#endif // KERNEL
#ifdef __cplusplus
}
#endif
#endif // KPOLL_H
