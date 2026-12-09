// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#ifndef FCNTL_H
#define FCNTL_H
#ifdef __cplusplus
extern "C" {
#endif
#define O_NONBLOCK (1 << 0)
#define O_READ (1 << 1)
#define O_WRITE (1 << 2)
#define O_CREAT (1 << 3)
#define O_TRUNC (1 << 4)
#define O_APPEND (1 << 5)
#define O_DIRECTORY (1 << 6)
#define O_EXCL (1 << 7)

#define O_RDONLY O_READ
#define O_WRONLY O_WRITE
#define O_RDWR (O_WRITE | O_READ)
#define O_ACCMODE (O_WRITE | O_READ)

#define F_DUPFD 0
#define F_GETFD 1
#define F_SETFD 2
#define F_GETFL 3
#define F_SETFL 4
#define F_GETLK 5
#define F_SETLK 6
#define F_SETLKW 7

#define FD_CLOEXEC 1

#define F_RDLCK 0
#define F_WRLCK 1
#define F_UNLCK 2

#ifndef KERNEL
#include <error.h>
#include <sys/types.h>

struct flock {
  short l_type;
  short l_whence;
  off_t l_start;
  off_t l_len;
  pid_t l_pid;
};

int open(const char *file, int flags, ...);
// F_GETFL/F_SETFL, O_NONBLOCK only. SETFL sets the object, as
// ipc_control() does, and also tells the fd's server, so a raw channel
// writer must not be passed: it receives the request as a message.
// F_GETFD/F_SETFD: libc, not the kernel, keeps FD_CLOEXEC, so only a close
// through libc clears it.
// There are no record locks: F_GETLK/F_SETLK/F_SETLKW fail with ENOLCK.
int fcntl(int fd, int cmd, ...);
int open_process(int pid);

// Retries open() every retry_ms until it succeeds or timeout_ms has
// passed - for a path that may not be openable yet. Returns the fd, or -1
// (errno set, ETIMEDOUT) after giving up. timeout_ms is a wall-clock
// budget, not an attempt count.
//
// Blocking by nature, so it is the wrong tool for anything that owes
// someone else a response while it waits - a program that already owns
// a window cannot service close or resize requests from inside this
// loop. Use open_async() with open_result_poll() there instead.
int open_retry(const char *path, int flags, int timeout_ms, int retry_ms);
#endif
#ifdef __cplusplus
}
#endif
#endif // FCNTL_H
