// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_WAIT_H
#define SYS_WAIT_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <stdint.h>
#include <sys/types.h>

#define WNOHANG 1
#define WUNTRACED 2
#define WCONTINUED 8

// Faults and kills reach a parent as exit status 128 + the signal, so every
// child reads as exited.
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#define WTERMSIG(s) 0
#define WSTOPSIG(s) 0
#define WIFEXITED(s) 1
#define WIFSIGNALED(s) 0
#define WIFSTOPPED(s) 0
#define WIFCONTINUED(s) 0
#define WCOREDUMP(s) 0

pid_t wait(int *stat_loc);
pid_t waitpid(pid_t pid, int *stat_loc, int options);

// od -1 waits for any child, else a fork_handle() od; both out-params are
// optional. An exited child stays a dead task until waited on.
err_t waitod(int od, uint8_t *error_code, pid_t *pid);

// ERROR_WAITOD_WOULD_BLOCK instead of waiting while the child is alive.
err_t waitod_nohang(int od, uint8_t *error_code, pid_t *pid);
#ifdef __cplusplus
}
#endif
#endif // SYS_WAIT_H
