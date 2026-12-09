// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <unistd.h>


// default is for an error.h addition that has no case here yet.
int error_to_errno(err_t error) {
  switch (error) {
  case ERROR_SUCCESS:
    return 0;
  case ERROR_NO_MEMORY:
    return ENOMEM;
  case ERROR_NO_FILE:
    return ENOENT;
  case ERROR_FILE_ALREADY_EXISTS:
    return EEXIST;
  case ERROR_INVALID_FORMAT:
  case ERROR_INVALID_WHENCE:
  case ERROR_MMAP_INVALID_FLAGS:
  case ERROR_MMAP_INVALID_MAP:
  case ERROR_IPC_CONTROL_INVALID_CMD:
  case ERROR_INVALID_ARGUMENT:
    return EINVAL;
  case ERROR_INVALID_USER_MEMORY:
    return EFAULT;
  case ERROR_INVALID_OD:
    return EBADF;
  case ERROR_OD_HAS_NO_WRITE:
  case ERROR_OD_HAS_NO_READ:
  case ERROR_OD_HAS_NO_GETDENT:
  case ERROR_OD_HAS_NO_TRUNCATE:
  case ERROR_OD_HAS_NO_STAT:
  case ERROR_OD_HAS_NO_KPOLL:
  case ERROR_OD_HAS_NO_SENDOD:
  case ERROR_OD_HAS_NO_RECVOD:
  case ERROR_OD_HAS_NO_IPC_SEND:
  case ERROR_OD_HAS_NO_IPC_RECV:
  case ERROR_OPERATION_NOT_SUPPORTED:
    return ENOSYS;
  // POSIX: lseek() on something unseekable is ESPIPE, not ENOSYS.
  case ERROR_OD_HAS_NO_LSEEK:
    return ESPIPE;
  // POSIX: mmap() of something unmappable is ENODEV.
  case ERROR_OD_HAS_NO_MMAP:
  case ERROR_MMAP_NOT_SUPPORTED:
    return ENODEV;
  case ERROR_OD_NOT_CONNECTED:
    return ENOTCONN;
  case ERROR_WRITE_EXCEEDS_BOUNDS:
  case ERROR_READ_EXCEEDS_BOUNDS:
    return EFBIG;
  case ERROR_READ_WOULD_BLOCK:
  case ERROR_WRITE_WOULD_BLOCK:
  case ERROR_OPEN_WOULD_BLOCK:
  case ERROR_RECVOD_WOULD_BLOCK:
  case ERROR_SENDOD_WOULD_BLOCK:
    return EWOULDBLOCK;
  case ERROR_TASK_NOT_FOUND:
  case ERROR_NOT_A_PROCESS:
  case ERROR_NOT_A_GROUP:
  case ERROR_NO_GROUP:
    return ESRCH;
  case ERROR_BUFFER_TOO_SMALL:
    return ENOBUFS;
  case ERROR_NOT_A_DIRECTORY:
    return ENOTDIR;
  // A fixed internal table is full; EMFILE would mean this process's limit.
  case ERROR_EXHAUSTED:
    return ENFILE;
  case ERROR_INVALID_ELF_HEADER:
    return ENOEXEC;
  case ERROR_MASTER_INCOMING_CONNECTIONS_FULL:
    return ECONNREFUSED;
  case ERROR_IPC_MESSAGE_TOO_LARGE:
    return EMSGSIZE;
  case ERROR_PERMISSION_DENIED:
    return EPERM;
  case ERROR_TIMEOUT:
    return ETIMEDOUT;
  case ERROR_END_OF_DIRECTORY:
    return ENOENT;
  case ERROR_IPC_CHANNEL_CLOSED:
    return EPIPE;
  case ERROR_GENERIC_TODO:
    return EIO;
  // Which events failed is in their events[].mod, not in errno.
  case ERROR_KPOLL_PARTIAL_FAILURE:
    return EIO;
  case ERROR_WAITOD_WOULD_BLOCK:
    return EAGAIN;
  case ERROR_NO_ALLOCATOR:
    return ENOMEM;
  case ERROR_NO_CHILD:
    return ECHILD;
  case ERROR_IS_A_DIRECTORY:
    return EISDIR;
  case ERROR_IPC_WOULD_CYCLE:
    return EINVAL;
  case ERROR_CTL_WOULD_BLOCK:
    return EAGAIN;
  case ERROR_CONNECTION_REFUSED:
    return ECONNREFUSED;
  case ERROR_CONNECTION_RESET:
    return ECONNRESET;
  case ERROR_CONNECTION_ABORTED:
    return ECONNABORTED;
  case ERROR_ADDRESS_IN_USE:
    return EADDRINUSE;
  case ERROR_ADDRESS_NOT_AVAILABLE:
    return EADDRNOTAVAIL;
  case ERROR_ALREADY_CONNECTED:
    return EISCONN;
  case ERROR_IN_PROGRESS:
    return EINPROGRESS;
  case ERROR_ALREADY_IN_PROGRESS:
    return EALREADY;
  case ERROR_DESTINATION_REQUIRED:
    return EDESTADDRREQ;
  case ERROR_NO_PROTOCOL_OPTION:
    return ENOPROTOOPT;
  default:
    return EIO;
  }
}
