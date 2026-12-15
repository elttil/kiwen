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

#define KEVENT_NOP_OD 0
#define KEVENT_ADD_OD 1
#define KEVENT_MOD_OD 2
#define KEVENT_DEL_OD 3
#define KEVENT_KERNEL_RETURN 4
// As KEVENT_ADD_OD, but the registration ends once its event is delivered.
#define KEVENT_ADD_ONESHOT_OD 5
// Written back into .mod of a failed ADD_OD/ADD_ONESHOT_OD; a successful one
// gets KEVENT_KERNEL_RETURN.
#define KEVENT_KERNEL_RETURN_OOM 6
#define KEVENT_KERNEL_RETURN_INVALID_OD 7

struct kevent {
  i32 od;
  void *object;
  u8 flags;
  u8 mod;
  u8 object_type;
  // Caller-chosen and echoed back; MOD_OD/DEL_OD match (od, identifier).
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

// Most events one kpoll() call accepts; a larger batch is refused whole with
// ERROR_INVALID_ARGUMENT, since the batch runs with interrupts masked.
#define KPOLL_MAX_EVENTS 256

// `timeout` is in milliseconds; negative waits forever. A signal handler that
// runs mid-wait ends it with no events, as a timeout does.
err_t kpoll(int od, struct kevent *events, size_t nevents, size_t *nchanges,
            i32 timeout);
// kpoll() that returns ERROR_RESTART instead when a signal handler ran
// mid-wait, so the caller can tell that from a timeout.
err_t kpoll_once(int od, struct kevent *events, size_t nevents,
                 size_t *nchanges, i32 timeout);

err_t sa_kpoll_create(int *out_od);
// The allocator named explicitly, for a caller funding a kpoll on somebody
// else's behalf.
err_t sa_kpoll_create_from(int allocator, int *out_od);
int kpoll_create(void);

#ifdef __cplusplus
}
#endif
#endif // SYS_KPOLL_H
