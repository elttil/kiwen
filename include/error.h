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
  ERROR_WRITE_EXCEEDS_BOUNDS,
  ERROR_READ_EXCEEDS_BOUNDS,
  ERROR_MMAP_NOT_SUPPORTED,
  ERROR_MMAP_INVALID_FLAGS,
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
