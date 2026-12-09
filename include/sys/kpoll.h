// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef SYS_KPOLL_H
#define SYS_KPOLL_H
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
  i32 od;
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
_Static_assert(offsetof(struct kevent, object) == 8, "struct kevent is ABI");
_Static_assert(offsetof(struct kevent, flags) == 16, "struct kevent is ABI");
_Static_assert(offsetof(struct kevent, mod) == 17, "struct kevent is ABI");
_Static_assert(offsetof(struct kevent, object_type) == 18,
               "struct kevent is ABI");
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

#ifdef __cplusplus
}
#endif
#endif // SYS_KPOLL_H
