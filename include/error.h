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
  ERROR_OD_HAS_NO_LSEEK,
  ERROR_OD_HAS_NO_MMAP,
  ERROR_OD_HAS_NO_STAT,
  ERROR_OD_HAS_NO_KPOLL,
  ERROR_OD_NOT_CONNECTED,
  ERROR_WRITE_EXCEEDS_BOUNDS,
  ERROR_READ_EXCEEDS_BOUNDS,
  ERROR_MMAP_INVALID_FLAGS,
  ERROR_MMAP_INVALID_MAP,
  ERROR_READ_WOULD_BLOCK,
  ERROR_WRITE_WOULD_BLOCK,
  ERROR_OPEN_WOULD_BLOCK,
  ERROR_TASK_NOT_FOUND,
  ERROR_NOT_A_PROCESS,
  ERROR_BUFFER_TOO_SMALL,
  ERROR_NOT_A_DIRECTORY,
  ERROR_IPC_CONTROL_INVALID_CMD,
  ERROR_EXHAUSTED,
  ERROR_INVALID_ELF_HEADER,
  ERROR_INVALID_ARGUMENT,
  ERROR_OD_HAS_NO_IPC_SEND,
  ERROR_OD_HAS_NO_IPC_RECV,
  ERROR_IPC_MESSAGE_TOO_LARGE,
  ERROR_PERMISSION_DENIED,
  ERROR_GENERIC_TODO,
  ERROR_TIMEOUT,
  ERROR_END_OF_DIRECTORY,
  ERROR_OPERATION_NOT_SUPPORTED,
  ERROR_IPC_CHANNEL_CLOSED,
  ERROR_KPOLL_PARTIAL_FAILURE,
  ERROR_WAITOD_WOULD_BLOCK,
  ERROR_RESTART,
  ERROR_NO_ALLOCATOR,
  ERROR_NO_CHILD,
  ERROR_IS_A_DIRECTORY,
  ERROR_IPC_WOULD_CYCLE,
  ERROR_CTL_WOULD_BLOCK,
  ERROR_CONNECTION_REFUSED,
  ERROR_CONNECTION_RESET,
  ERROR_CONNECTION_ABORTED,
  ERROR_ADDRESS_IN_USE,
  ERROR_ADDRESS_NOT_AVAILABLE,
  ERROR_ALREADY_CONNECTED,
  ERROR_IN_PROGRESS,
  ERROR_ALREADY_IN_PROGRESS,
  ERROR_DESTINATION_REQUIRED,
  ERROR_NO_PROTOCOL_OPTION,
  ERROR_NOT_A_GROUP,
  ERROR_NO_GROUP,
  ERROR_OD_HAS_NO_ADJTIME,
  // The server has no room for this write. It keeps the reply channel and
  // sends one more reply on it once the write is worth sending again.
  ERROR_BACKEND_QUEUE_FULL,
  // Something went wrong after part of what was asked for had been done. The
  // reply says how much.
  ERROR_PARTIAL_PROGRESS,
  // An FS_OP_RELAY that moved nothing, by what stopped it: the od it writes
  // to, the connection it reads from, or the request itself.
  ERROR_RELAY_SINK_FAILED,
  ERROR_RELAY_SOURCE_FAILED,
  ERROR_RELAY_INIT_FAILED,
  // A libfsserver op keeps its request and completes it itself. Never sent.
  ERROR_COMPLETES_LATER,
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
  do {                                                                         \
    if (expr) {                                                                \
    }                                                                          \
  } while (0)

#define TRY(expr)                                                              \
  do {                                                                         \
    err_t macro_error;                                                         \
    if (ERROR_SUCCESS != (macro_error = (expr))) {                             \
      return macro_error;                                                      \
    }                                                                          \
  } while (0)

#define ASSIGN_PTR(ptr, value)                                                 \
  do {                                                                         \
    if (ptr) {                                                                 \
      *(ptr) = (value);                                                        \
    } else {                                                                   \
      (void)(value);                                                           \
    }                                                                          \
  } while (0)

#endif // ERROR_H
