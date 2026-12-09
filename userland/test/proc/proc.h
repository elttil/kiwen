// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef TEST_PROC_H
#define TEST_PROC_H
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>
#include <typedefs.h>

// Exit codes the child bodies use; none collides with TEST_CHILD_FAILED,
// 128 + a signal, or the 137 a kill leaves.
enum {
  CHILD_OK = 0,
  CHILD_NO_HANDLER = 2,
  CHILD_RESULT_LOST = 3,
  CHILD_NEVER_DELIVERED = 4,
  CHILD_HANDLER_SYSCALL_FAILED = 5,
  CHILD_FAULT_WRONG = 6,
  CHILD_WAIT_FAILED = 7,
  CHILD_RESTART_LEAKED = 8,
  CHILD_NESTED = 9,
  CHILD_DEFERRED = 10,
  CHILD_EXEC_RETURNED = 11,
  CHILD_EXEC_SUCCEEDED = 12,
};

#define TASK_KILL_EXIT_CODE 137

// A channel a child reports on once it has got somewhere.
struct ready {
  int reader;
  int writer;
};
void ready_init(struct ready *r);
void ready_signal(struct ready *r);
// False if nothing arrived within timeout_ms.
bool ready_wait(struct ready *r, u64 timeout_ms);
void ready_close(struct ready *r);

bool od_is_open(int od);

// Moves whatever this process mounted at od 0 elsewhere, then makes `od` the
// stdin an exec'd program reads.
bool stdin_from(int od);

// Polls waitod_nohang, so it never blocks past timeout_ms. The exit code,
// or -1 with `process` still open if the child outlived the timeout.
int reap_within(int process, u64 timeout_ms);
// Kills, then reap_within(). -1 means the kill did not take.
int kill_and_reap(int process, u64 timeout_ms);

// Sends `signo` every interval_ms until the child exits, then reaps it.
int signal_until_exit(int process, int signo, u64 interval_ms,
                      u64 timeout_ms);

struct capture {
  char *data;
  size_t length;
  int code;
};
// Runs body(arg) in a child whose stdout is a pipe, and collects everything
// written to it until every write end is gone. body should exec; returning
// exits CHILD_EXEC_RETURNED.
bool capture_run(void (*body)(void *), void *arg, struct capture *out);
void capture_free(struct capture *c);

// argv[0] is also the path.
bool capture_exec(char *const argv[], struct capture *out);
bool capture_script(const char *script, struct capture *out);

// "/proc-<pid>-<n>-<tag>", fresh on every call.
void scratch_path(char *buf, size_t size, const char *tag);
bool write_file(const char *path, const void *data, size_t length);
// malloc()'d, NUL-terminated past *out_length.
char *read_file(const char *path, size_t *out_length);

#endif // TEST_PROC_H
