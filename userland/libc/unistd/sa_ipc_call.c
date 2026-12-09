// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <string.h>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>
#include <time.h>
#include <unistd.h>

err_t sa_ipc_call(int od, const void *buf, u64 length, const int *ods,
                  u64 od_count, int *out_reply, u64 timeout) {
  return sa_ipc_call_from(sa_default_allocator(), od, buf, length, ods,
                          od_count, out_reply, timeout);
}

#ifdef IPC_CALL_SYSCALL
err_t sa_ipc_call_from(int allocator, int od, const void *buf, u64 length,
                       const int *ods, u64 od_count, int *out_reply,
                       u64 timeout) {
  struct timespec left = {.tv_sec = (time_t)(timeout / 1000),
                          .tv_nsec = (long)(timeout % 1000) * 1000000};
  if (TIMEOUT_IPC_DEFAULT == timeout) {
    left = (struct timespec){.tv_sec = TIMEOUT_DEFAULT_SEC};
  }
  u64 left_addr = (TIMEOUT_IPC_FOREVER == timeout) ? 0 : (u64)&left;
  for (;;) {
    err_t err =
        syscall_long(SYS_IPC_CALL, od, (u64)buf, length, (u64)ods, od_count,
                     (u64)out_reply, left_addr, allocator, 0, 0);
    if (ERROR_RESTART != err) {
      return err;
    }
  }
}
#else
err_t sa_ipc_call_from(int allocator, int od, const void *buf, u64 length,
                       const int *ods, u64 od_count, int *out_reply,
                       u64 timeout) {
  if (od_count >= IPC_MAX_ODS) {
    return ERROR_IPC_MESSAGE_TOO_LARGE;
  }
  int reader, writer;
  TRY(sa_channel_from(allocator, &reader, &writer));
  // A new od numbered `od` means `od` was not open.
  if (od == reader || od == writer) {
    close(reader);
    close(writer);
    return ERROR_INVALID_OD;
  }
  int wire[IPC_MAX_ODS];
  wire[0] = writer;
  if (od_count > 0) {
    memcpy(&wire[1], ods, od_count * sizeof(int));
  }
  err_t e = sa_ipc_send(od, buf, length, wire, od_count + 1, NULL, timeout);
  close(writer);
  if (ERROR_SUCCESS != e) {
    close(reader);
    return e;
  }
  *out_reply = reader;
  return ERROR_SUCCESS;
}
#endif
