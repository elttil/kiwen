// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef ERROR_H
#define ERROR_H
enum {
  ERROR_SUCCESS = 1,
  ERROR_NO_MEMORY,
  ERROR_NO_FILE,
  ERROR_FILE_ALREADY_EXISTS,
  ERROR_INVALID_FORMAT,
  ERROR_INVALID_USER_MEMORY,
  ERROR_INVALID_OD,
  ERROR_INVALID_WHENCE,
  ERROR_OD_HAS_NO_WRITE,
  ERROR_OD_HAS_NO_READ,
  ERROR_OD_HAS_NO_GETDENT,
  ERROR_OD_HAS_NO_LSEEK,
  ERROR_OD_HAS_NO_TRUNCATE,
  ERROR_OD_HAS_NO_MMAP,
  ERROR_OD_HAS_NO_STAT,
  ERROR_OD_HAS_NO_KPOLL,
  ERROR_OD_HAS_NO_SENDOD,
  ERROR_OD_HAS_NO_RECVOD,
  ERROR_OD_NOT_CONNECTED,
  ERROR_WRITE_EXCEEDS_BOUNDS, // EFBIG
  ERROR_READ_EXCEEDS_BOUNDS,  // EFBIG
  ERROR_MMAP_NOT_SUPPORTED,
  ERROR_MMAP_INVALID_FLAGS, // EINVAL
  ERROR_MMAP_INVALID_MAP,
  ERROR_READ_WOULD_BLOCK,
  ERROR_WRITE_WOULD_BLOCK,
  ERROR_OPEN_WOULD_BLOCK,
  ERROR_RECVOD_WOULD_BLOCK,
  ERROR_SENDOD_WOULD_BLOCK,
  ERROR_TASK_NOT_FOUND,
  ERROR_NOT_A_PROCESS,
  ERROR_BUFFER_TOO_SMALL,
  ERROR_NOT_A_DIRECTORY,
  ERROR_IPC_CONTROL_INVALID_CMD,
  ERROR_EXHAUSTED,
  ERROR_INVALID_ELF_HEADER,
  ERROR_INVALID_ARGUMENT,
  ERROR_MASTER_INCOMING_CONNECTIONS_FULL,
  ERROR_OD_HAS_NO_IPC_SEND,
  ERROR_OD_HAS_NO_IPC_RECV,
  ERROR_IPC_MESSAGE_TOO_LARGE,
  ERROR_PERMISSION_DENIED,
  ERROR_GENERIC_TODO,
  ERROR_TIMEOUT,
  ERROR_END_OF_DIRECTORY,
  // Generic "this server does not implement that op at all": both the
  // fsserver dispatch's per-op gaps and a genuinely unrecognized op number
  // answer the same way.
  ERROR_OPERATION_NOT_SUPPORTED,
  // A channel read/write discovering the *other* end is gone - distinct
  // from ERROR_READ_WOULD_BLOCK/ERROR_WRITE_WOULD_BLOCK, which mean
  // "nothing to do right now, the peer may still come back." This one
  // means "the peer is never coming back," and is how a caller finds
  // that out: by trying the read/write itself, not via a separate
  // out-of-band notification (see KEVENT_IS_CLOSED's own removal,
  // sys/kpoll.h). channel_ipc_recv() only returns this once its ring
  // is genuinely drained - any real queued data is always delivered
  // first, exactly like a POSIX pipe's read() keeps returning real
  // bytes until EOF rather than failing early just because the write
  // end already closed. channel_ipc_send() returns it immediately
  // (nothing left to usefully queue for), POSIX's EPIPE equivalent.
  ERROR_IPC_CHANNEL_CLOSED,
  // kpoll() processed the whole batch (every event got a real outcome
  // written back into its own .mod - see sys/kpoll.h's
  // KEVENT_KERNEL_RETURN_OOM/_INVALID_OD) but at least one of them
  // didn't succeed. Loop back over events[] and check each .mod to
  // find which one(s) - this is not a reason to assume the whole call
  // was a no-op, since every event up to this one may have taken
  // effect.
  ERROR_KPOLL_PARTIAL_FAILURE,
  // waitod() was asked not to block (WAITOD_NOHANG) and the child
  // isn't dead yet. Not an error about the child or the fd - the only
  // correct reaction is to come back later. Deliberately its own code
  // rather than one of the *_WOULD_BLOCK family above, which all mean
  // the specific fsproto "this request has been parked and will be
  // answered later" thing.
  ERROR_WAITOD_WOULD_BLOCK,
  // A blocking wait gave up partway so a signal handler could run.
  // Not an error anyone sees: the call's own timeout argument already
  // holds what is left of it, so libc re-issues the syscall verbatim
  // once the handler returns. Only reachable by a task that asked to
  // receive a signal in the first place.
  ERROR_RESTART,
  // An allocation named a channel as its payer and that channel names no
  // allocator, so there is nobody to charge. A server answering a client's
  // request gets this when the client did not fund the channel it asked
  // over. The caller's own budget is never the fallback: that is the
  // abuse this exists to refuse.
  ERROR_NO_ALLOCATOR,
  // waitod() names a process that is not the caller's child, or the caller
  // has no children: ECHILD.
  ERROR_NO_CHILD,
  // EISDIR.
  ERROR_IS_A_DIRECTORY,
  // ipc_send attached a reader to its own channel, or one with readers queued.
  ERROR_IPC_WOULD_CYCLE,
  // FS_OP_CTL's "parked, answered later", as ERROR_READ_WOULD_BLOCK is
  // FS_OP_READ's. On an O_NONBLOCK connection it is the answer: EAGAIN.
  ERROR_CTL_WOULD_BLOCK,
  ERROR_CONNECTION_REFUSED,    // ECONNREFUSED
  ERROR_CONNECTION_RESET,      // ECONNRESET
  ERROR_CONNECTION_ABORTED,    // ECONNABORTED
  ERROR_ADDRESS_IN_USE,        // EADDRINUSE
  ERROR_ADDRESS_NOT_AVAILABLE, // EADDRNOTAVAIL
  ERROR_ALREADY_CONNECTED,     // EISCONN
  ERROR_IN_PROGRESS,           // EINPROGRESS
  ERROR_ALREADY_IN_PROGRESS,   // EALREADY
  ERROR_DESTINATION_REQUIRED,  // EDESTADDRREQ
  ERROR_NO_PROTOCOL_OPTION,    // ENOPROTOOPT
  ERROR_NOT_A_GROUP,
  // The caller is in no process group.
  ERROR_NO_GROUP,
  ERROR_OD_HAS_NO_ADJTIME,
};

#define WARN_UNUSED __attribute__((warn_unused_result))

typedef int err_t;

const char *error_name(err_t error);

void sa_assert_failed(const char *kind, const char *expr, const char *file,
                      int line) __attribute__((noreturn, cold));

#define sa_assert_check(expr)                                                  \
  ((expr) ? (void)0 : sa_assert_failed("assert", #expr, __FILE__, __LINE__))

#define sa_assert_todo(expr)                                                   \
  ((expr) ? (void)0                                                            \
          : sa_assert_failed("todo assert", #expr, __FILE__, __LINE__))

#ifdef SA_ASSUME_ASSERTS
#define sa_assert_optimize(expr) ((expr) ? (void)0 : __builtin_unreachable())
#else
#define sa_assert_optimize(expr) sa_assert_check(expr)
#endif

#define UNUSED(expr)                                                           \
  if (expr) {                                                                  \
  }

#define TRY(expr)                                                              \
  {                                                                            \
    err_t macro_error;                                                         \
    if (ERROR_SUCCESS != (macro_error = (expr))) {                             \
      return macro_error;                                                      \
    }                                                                          \
  }

#define TRY_COND(expr, var, label)                                             \
  {                                                                            \
    err_t macro_error;                                                         \
    if (ERROR_SUCCESS != (macro_error = (expr))) {                             \
      var = macro_error;                                                       \
      goto label;                                                              \
    }                                                                          \
  }

#define ASSIGN_PTR(ptr, value)                                                 \
  if (ptr) {                                                                   \
    *(ptr) = (value);                                                          \
  } else {                                                                     \
    (void)(value);                                                             \
  }

#endif // ERROR_H
