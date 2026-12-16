// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/kpoll.h>
#include <sys/uptime.h>
#include <sys/usage.h>
#include <sys/wait.h>
#include <unistd.h>

#include "harness.h"
#include "proc.h"

#define XSTR_(x) #x
#define XSTR(x) XSTR_(x)

static volatile int count;
static volatile int depth;
static volatile bool nested;
static volatile bool handler_syscall_ok;

static void count_handler(int signo) {
  if (++depth > 1) {
    nested = true;
  }
  u64 ms = 0;
  handler_syscall_ok = ERROR_SUCCESS == sa_uptime_ms(&ms);
  count++;
  depth--;
}

static bool install(int signo, sighandler_t handler) {
  count = 0;
  depth = 0;
  nested = false;
  handler_syscall_ok = true;
  return SIG_ERR != signal(signo, handler);
}

static int verdict(void) {
  if (nested) {
    return CHILD_NESTED;
  }
  if (0 == count) {
    return CHILD_NEVER_DELIVERED;
  }
  if (!handler_syscall_ok) {
    return CHILD_HANDLER_SYSCALL_FAILED;
  }
  return CHILD_OK;
}

static int deliver_once(int (*body)(void *), u64 settle_ms) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(body, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  msleep(settle_ms);
  CHECK_OK(sa_signal_send(child, SIGTERM));
  int code = test_wait(child, 20000);
  ready_close(&ready);
  return code;
}

static int park_forever(void *arg) {
  ready_signal(arg);
  for (;;) {
    msleep(50);
  }
  return 0;
}

TEST(signal_validation) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(park_forever, &ready);
  REQUIRE(ready_wait(&ready, 10000));

  CHECK_OK(sa_signal_send(child, 0));
  int od;
  CHECK_ERR(sa_process_from_pid(child, -1, &od), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_process_from_pid(child, 0, &od), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_signal_send(child, SIGNAL_MAX + 1), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_signal_send(child, -1), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_sigaction(SIGKILL, 1), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_sigaction(SIGKILL, 0), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_sigaction(0, 1), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_sigaction(SIGNAL_MAX + 1, 1), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_signal_dispatch((sa_dispatch_t)0xffffff8000000000ull),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(sa_signal_dispatch((sa_dispatch_t)0x1000),
            ERROR_INVALID_USER_MEMORY);
  CHECK_OK(sa_signal_dispatch(NULL));
  CHECK_OK(sa_sigaction(SIGTERM, 1));
  CHECK_OK(sa_sigaction(SIGTERM, 0));
  CHECK_OK(sa_sigaction(SIGNAL_MAX, 1));
  CHECK_OK(sa_sigaction(SIGNAL_MAX, 0));

  errno = 0;
  CHECK(SIG_ERR == signal(SIGKILL, count_handler));
  CHECK_EQ(errno, EINVAL);
  CHECK(SIG_ERR == signal(0, count_handler));
  CHECK(SIG_ERR == signal(NSIG, count_handler));

  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_ERR(sa_signal_send(r, SIGTERM), ERROR_NOT_A_PROCESS);
  CHECK_ERR(sa_signal_send(w, SIGKILL), ERROR_NOT_A_PROCESS);
  close(r);
  close(w);
  CHECK_ERR(sa_signal_send(r, SIGTERM), ERROR_INVALID_OD);

  CHECK_OK(sa_signal_send(child, SIGNAL_KILL));
  CHECK_EQ(reap_within(child, 5000), TASK_KILL_EXIT_CODE);
  ready_close(&ready);
}

static int park_grandchild(void *arg) {
  int writer = *(int *)arg;
  struct ready ready;
  ready_init(&ready);
  int grandchild = test_spawn(park_forever, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  u64 found = 0;
  REQUIRE_OK(sa_process_pid(grandchild, &found));
  pid_t pid = (pid_t)found;
  REQUIRE_OK(sa_ipc_send(writer, &pid, sizeof(pid), NULL, 0, NULL, 10000));
  int code = reap_within(grandchild, 20000);
  ready_close(&ready);
  return TASK_KILL_EXIT_CODE == code ? CHILD_OK : CHILD_NEVER_DELIVERED;
}

static err_t signal_by_pid(int root, pid_t pid, int signo) {
  int od;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_process_from_pid(root, pid, &od))) {
    return e;
  }
  e = sa_signal_send(od, signo);
  close(od);
  return e;
}

static pid_t spawn_with_grandchild(int *child) {
  int reader, writer;
  REQUIRE_OK(sa_channel(&reader, &writer));
  *child = test_spawn(park_grandchild, &writer);
  pid_t pid = 0;
  u64 len = 0;
  REQUIRE_OK(
      sa_ipc_recv(reader, &pid, sizeof(pid), &len, NULL, 0, NULL, 10000));
  REQUIRE(sizeof(pid) == len);
  close(reader);
  close(writer);
  return pid;
}

TEST(signal_by_pid_reaches_a_grandchild_through_kill) {
  int child;
  pid_t grandchild = spawn_with_grandchild(&child);
  CHECK_EQ(kill(grandchild, 0), 0);
  CHECK_OK(signal_by_pid(OD_SELF, grandchild, 0));
  CHECK_EQ(kill(grandchild, SIGKILL), 0);
  CHECK_EQ(test_wait(child, 20000), CHILD_OK);
}

TEST(signal_by_pid_reaches_a_grandchild_through_a_handle) {
  int child;
  pid_t grandchild = spawn_with_grandchild(&child);
  int inspect;
  REQUIRE_OK(sa_process_mint(child, PROCESS_RIGHT_INSPECT, &inspect));
  CHECK_ERR(signal_by_pid(inspect, grandchild, SIGKILL),
            ERROR_PERMISSION_DENIED);
  close(inspect);
  CHECK_OK(signal_by_pid(child, grandchild, SIGKILL));
  CHECK_EQ(test_wait(child, 20000), CHILD_OK);
}

static int signal_outside_subtree(void *arg) {
  pid_t sibling = *(pid_t *)arg;
  CHECK_ERR(signal_by_pid(OD_SELF, sibling, 0), ERROR_TASK_NOT_FOUND);
  CHECK_ERR(signal_by_pid(OD_SELF, getppid(), 0), ERROR_TASK_NOT_FOUND);
  errno = 0;
  CHECK_EQ(kill(sibling, SIGKILL), -1);
  CHECK_EQ(errno, ESRCH);
  CHECK_OK(signal_by_pid(OD_SELF, getpid(), 0));
  CHECK_EQ(kill(getpid(), 0), 0);
  return CHILD_OK;
}

static int exit_at_once(void *arg) {
  (void)arg;
  return CHILD_OK;
}

TEST(process_from_pid_finds_an_exited_child_until_it_is_reaped) {
  int child = test_spawn(exit_at_once, NULL);
  u64 pid = 0;
  REQUIRE_OK(sa_process_pid(child, &pid));
  struct usage_process record;
  u64 total = 0;
  bool dead = false;
  for (int i = 0; i < 500 && !dead; i++) {
    REQUIRE_OK(sa_process_snapshot(child, &record, 1, &total));
    dead = USAGE_STATE_DEAD == record.state;
    if (!dead) {
      msleep(5);
    }
  }
  REQUIRE(dead);
  int found;
  REQUIRE_OK(sa_process_from_pid(OD_SELF, (pid_t)pid, &found));
  CHECK_OK(sa_signal_send(found, SIGTERM));
  CHECK_EQ(kill((pid_t)pid, 0), 0);
  CHECK_EQ(reap_within(child, 5000), CHILD_OK);
  int od;
  CHECK_ERR(sa_process_from_pid(OD_SELF, (pid_t)pid, &od),
            ERROR_TASK_NOT_FOUND);
  errno = 0;
  CHECK_EQ(kill((pid_t)pid, 0), -1);
  CHECK_EQ(errno, ESRCH);
  close(found);
}

TEST(signal_by_pid_stays_in_the_subtree) {
  struct ready ready;
  ready_init(&ready);
  int sibling = test_spawn(park_forever, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  u64 found = 0;
  REQUIRE_OK(sa_process_pid(sibling, &found));
  pid_t sibling_pid = (pid_t)found;
  CHECK_EQ(test_wait(test_spawn(signal_outside_subtree, &sibling_pid), 10000),
           CHILD_OK);
  CHECK_OK(sa_signal_send(sibling, 0));
  CHECK_EQ(kill_and_reap(sibling, 5000), TASK_KILL_EXIT_CODE);
  ready_close(&ready);
}

#define INERT_SLEEP_MS 600
#define INERT_SLACK_MS 150

static int sleep_then_exit(void *arg) {
  ready_signal(arg);
  msleep(INERT_SLEEP_MS);
  return 7;
}

TEST_CASE(signal_unhandled_is_inert, 0, TEST_NO_STRESS) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(sleep_then_exit, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  u64 started = uptime_ms();
  msleep(100);
  CHECK_OK(sa_signal_send(child, SIGTERM));
  CHECK_OK(sa_signal_send(child, SIGTERM));
  CHECK_OK(sa_signal_send(child, SIGHUP));
  CHECK_EQ(test_wait(child, 5000), 7);
  u64 elapsed = uptime_ms() - started;
  CHECK_MSG(elapsed + INERT_SLACK_MS >= INERT_SLEEP_MS,
            "child slept %llums of %d: cut short", (unsigned long long)elapsed,
            INERT_SLEEP_MS);
  ready_close(&ready);
}

TEST_CASE(signal_unhandled_sigint_ends_the_process, 0, 0) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(park_forever, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  CHECK_OK(sa_signal_send(child, SIGINT));
  CHECK_EQ(reap_within(child, 5000), 128 + SIGINT);
  ready_close(&ready);
}

static int ignore_sigint_then_sleep(void *arg) {
  if (SIG_ERR == signal(SIGINT, SIG_IGN)) {
    return 1;
  }
  return sleep_then_exit(arg);
}

TEST_CASE(signal_ignored_sigint_is_inert, 0, TEST_NO_STRESS) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(ignore_sigint_then_sleep, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  CHECK_OK(sa_signal_send(child, SIGINT));
  CHECK_EQ(test_wait(child, 5000), 7);
  ready_close(&ready);
}

// Checks every result: losing rax across handler entry is what this catches.
static int spin_on_syscalls(void *arg) {
  if (!install(SIGTERM, count_handler)) {
    return CHILD_NO_HANDLER;
  }
  ready_signal(arg);
  u64 start = 0, last = 0;
  if (ERROR_SUCCESS != sa_uptime_ms(&start)) {
    return CHILD_RESULT_LOST;
  }
  last = start;
  while (0 == count) {
    u64 ms = 0;
    if (ERROR_SUCCESS != sa_uptime_ms(&ms) || ms < last) {
      return CHILD_RESULT_LOST;
    }
    last = ms;
    if (ms - start > 10000) {
      break;
    }
  }
  return verdict();
}

TEST(signal_delivered_while_spinning_on_syscalls) {
  CHECK_EQ(deliver_once(spin_on_syscalls, 0), CHILD_OK);
}

static int sleep_with_handler(void *arg) {
  if (!install(SIGTERM, count_handler)) {
    return CHILD_NO_HANDLER;
  }
  ready_signal(arg);
  msleep(INERT_SLEEP_MS);
  return verdict();
}

TEST(signal_delivered_during_sleep) {
  CHECK_EQ(deliver_once(sleep_with_handler, 50), CHILD_OK);
}

// No syscalls, so only the interrupt return path can deliver here.
static int spin_without_syscalls(void *arg) {
  if (!install(SIGTERM, count_handler)) {
    return CHILD_NO_HANDLER;
  }
  u64 deadline = test_now_ns() + 10000000000ull;
  ready_signal(arg);
  for (volatile u64 i = 0; 0 == count; i++) {
    if (0 == (i & 0xfffff) && test_now_ns() > deadline) {
      break;
    }
  }
  return verdict();
}

TEST(signal_delivered_without_syscalls) {
  CHECK_EQ(deliver_once(spin_without_syscalls, 0), CHILD_OK);
}

#define REPEAT_SENDS 200
#define REPEAT_WANT 20

static int count_many(void *arg) {
  if (!install(SIGTERM, count_handler)) {
    return CHILD_NO_HANDLER;
  }
  ready_signal(arg);
  u64 start = uptime_ms();
  while (count < REPEAT_WANT) {
    u64 ms = 0;
    if (ERROR_SUCCESS != sa_uptime_ms(&ms)) {
      return CHILD_RESULT_LOST;
    }
    if (ms - start > 20000) {
      return 100 + (count > 100 ? 100 : count);
    }
  }
  return verdict();
}

// Pending signals are a set, so sends coalesce and fewer are delivered.
TEST_CASE(signal_repeated_sends_coalesce, 30000, 0) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(count_many, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  for (int i = 0; i < REPEAT_SENDS; i++) {
    err_t e = sa_signal_send(child, SIGTERM);
    if (ERROR_SUCCESS != e) {
      CHECK_OK(e);
      break;
    }
    msleep(2);
  }
  int code = signal_until_exit(child, SIGTERM, 5, 20000);
  CHECK_MSG(CHILD_OK == code, "child exited %d (100+n: only n delivered)",
            code);
  ready_close(&ready);
}

static volatile int wake_writer = -1;

static void wake_handler(int signo) {
  count++;
  char byte = 1;
  if (ERROR_SUCCESS !=
      sa_ipc_send(wake_writer, &byte, 1, NULL, 0, NULL, TIMEOUT_IPC_DEFAULT)) {
    handler_syscall_ok = false;
  }
}

// The interrupted recv is retried invisibly, so only the handler's own
// write lets it return.
static int blocked_recv(void *arg) {
  int reader, writer;
  if (ERROR_SUCCESS != sa_channel(&reader, &writer)) {
    return CHILD_WAIT_FAILED;
  }
  wake_writer = writer;
  if (!install(SIGTERM, wake_handler)) {
    return CHILD_NO_HANDLER;
  }
  ready_signal(arg);
  char buf[16];
  u64 len = 0;
  err_t e = sa_ipc_recv(reader, buf, sizeof(buf), &len, NULL, 0, NULL,
                        TIMEOUT_IPC_FOREVER);
  if (ERROR_RESTART == e) {
    return CHILD_RESTART_LEAKED;
  }
  if (ERROR_SUCCESS != e || 1 != len) {
    return CHILD_WAIT_FAILED;
  }
  return verdict();
}

TEST(signal_delivered_during_blocked_recv) {
  CHECK_EQ(deliver_once(blocked_recv, 100), CHILD_OK);
}

// An interrupted kpoll() returns zero events, not an error.
static int blocked_kpoll(void *arg) {
  if (!install(SIGTERM, count_handler)) {
    return CHILD_NO_HANDLER;
  }
  int kq = kpoll_create();
  if (-1 == kq) {
    return CHILD_WAIT_FAILED;
  }
  ready_signal(arg);
  struct kevent events[4];
  for (int i = 0; i < 20 && 0 == count; i++) {
    size_t n = 0;
    err_t e = kpoll(kq, events, 4, &n, -1);
    if (ERROR_RESTART == e) {
      return CHILD_RESTART_LEAKED;
    }
    if (ERROR_SUCCESS != e || 0 != n) {
      return CHILD_WAIT_FAILED;
    }
  }
  return verdict();
}

TEST(signal_delivered_during_blocked_kpoll) {
  CHECK_EQ(deliver_once(blocked_kpoll, 100), CHILD_OK);
}

static volatile u64 handled_at_ms;

static void timestamp_handler(int signo) {
  handled_at_ms = uptime_ms();
  count++;
}

static int blocked_waitod(void *arg) {
  handled_at_ms = 0;
  if (!install(SIGTERM, timestamp_handler)) {
    return CHILD_NO_HANDLER;
  }
  int grandchild = -1;
  pid_t pid = fork_handle(&grandchild);
  if (-1 == pid) {
    return CHILD_WAIT_FAILED;
  }
  if (0 == pid) {
    msleep(1500);
    exit(3);
  }
  ready_signal(arg);
  u8 code = 0;
  err_t e = waitod(grandchild, &code, NULL);
  u64 ended_ms = uptime_ms();
  if (ERROR_RESTART == e) {
    return CHILD_RESTART_LEAKED;
  }
  if (ERROR_SUCCESS != e || 3 != code) {
    return CHILD_WAIT_FAILED;
  }
  close(grandchild);
  if (0 != count && ended_ms - handled_at_ms < 500) {
    return CHILD_DEFERRED;
  }
  return verdict();
}

TEST_CASE(signal_delivered_during_blocked_waitod, 0, TEST_NO_STRESS) {
  CHECK_EQ(deliver_once(blocked_waitod, 200), CHILD_OK);
}

#define RESUME_SLEEP_MS 900
#define RESUME_SLACK_MS 200

static int long_sleep_with_handler(void *arg) {
  if (!install(SIGTERM, count_handler)) {
    return CHILD_NO_HANDLER;
  }
  ready_signal(arg);
  msleep(RESUME_SLEEP_MS);
  return verdict();
}

// The kernel hands back what is left of an interrupted sleep and libc
// sleeps the rest, so the total must not shrink.
TEST_CASE(signal_interrupted_sleep_resumes, 0, TEST_NO_STRESS) {
  u64 started = uptime_ms();
  CHECK_EQ(deliver_once(long_sleep_with_handler, 150), CHILD_OK);
  u64 elapsed = uptime_ms() - started;
  CHECK_MSG(elapsed + RESUME_SLACK_MS >= RESUME_SLEEP_MS,
            "slept %llums of %d: not resumed", (unsigned long long)elapsed,
            RESUME_SLEEP_MS);
}

static int recv_without_handler(void *arg) {
  int reader, writer;
  if (ERROR_SUCCESS != sa_channel(&reader, &writer)) {
    return CHILD_WAIT_FAILED;
  }
  ready_signal(arg);
  char buf[16];
  err_t e = sa_ipc_recv(reader, buf, sizeof(buf), NULL, NULL, 0, NULL,
                        TIMEOUT_IPC_FOREVER);
  return ERROR_RESTART == e ? CHILD_RESTART_LEAKED : CHILD_WAIT_FAILED;
}

// A task with no handler must never have its wait interrupted.
TEST(signal_wait_without_handler_is_never_interrupted) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(recv_without_handler, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  msleep(100);
  for (int i = 0; i < 10; i++) {
    CHECK_OK(sa_signal_send(child, SIGTERM));
  }
  msleep(200);
  u8 code = 0;
  CHECK_ERR(waitod_nohang(child, &code, NULL), ERROR_WAITOD_WOULD_BLOCK);
  CHECK_EQ(kill_and_reap(child, 5000), TASK_KILL_EXIT_CODE);
  ready_close(&ready);
}

static void slow_handler(int signo) {
  if (++depth > 1) {
    nested = true;
  }
  msleep(30);
  count++;
  depth--;
}

static int handler_not_reentered(void *arg) {
  if (!install(SIGTERM, slow_handler)) {
    return CHILD_NO_HANDLER;
  }
  ready_signal(arg);
  u64 start = uptime_ms();
  while (uptime_ms() - start < 1500) {
  }
  return count >= 2 ? verdict() : CHILD_NEVER_DELIVERED;
}

TEST(signal_blocked_while_its_handler_runs) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(handler_not_reentered, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  for (int i = 0; i < 60; i++) {
    CHECK_OK(sa_signal_send(child, SIGTERM));
    msleep(5);
  }
  CHECK_EQ(test_wait(child, 10000), CHILD_OK);
  ready_close(&ready);
}

static volatile u32 seen_mask;
static volatile bool wrong_signo;

static void mask_handler(int signo) {
  if (SIGINT != signo && SIGTERM != signo && SIGHUP != signo) {
    wrong_signo = true;
  }
  seen_mask |= 1u << signo;
}

static void int_only_handler(int signo) {
  if (SIGINT != signo) {
    wrong_signo = true;
  }
  seen_mask |= 1u << signo;
}

static int three_signals(void *arg) {
  seen_mask = 0;
  wrong_signo = false;
  if (SIG_ERR == signal(SIGTERM, mask_handler) ||
      SIG_ERR == signal(SIGHUP, mask_handler) ||
      SIG_ERR == signal(SIGINT, int_only_handler)) {
    return CHILD_NO_HANDLER;
  }
  ready_signal(arg);
  u32 want = (1u << SIGINT) | (1u << SIGTERM) | (1u << SIGHUP);
  u64 start = uptime_ms();
  while (want != (seen_mask & want) && uptime_ms() - start < 10000) {
  }
  if (wrong_signo) {
    return CHILD_FAULT_WRONG;
  }
  return want == seen_mask ? CHILD_OK : CHILD_NEVER_DELIVERED;
}

TEST(signal_distinct_signals_each_delivered) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(three_signals, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  CHECK_OK(sa_signal_send(child, SIGHUP));
  CHECK_OK(sa_signal_send(child, SIGINT));
  CHECK_OK(sa_signal_send(child, SIGTERM));
  CHECK_EQ(test_wait(child, 15000), CHILD_OK);
  ready_close(&ready);
}

static int inherited_handler(void *arg) {
  ready_signal(arg);
  u64 start = uptime_ms();
  while (0 == count && uptime_ms() - start < 10000) {
  }
  return verdict();
}

TEST(signal_handler_inherited_by_fork) {
  REQUIRE(install(SIGTERM, count_handler));
  CHECK_EQ(deliver_once(inherited_handler, 0), CHILD_OK);
  CHECK_EQ(count, 0);
  signal(SIGTERM, SIG_DFL);
}

struct exec_stdin {
  int reader;
  int writer;
};

static void cat_with_handler(void *arg) {
  struct exec_stdin *in = arg;
  if (!install(SIGTERM, count_handler)) {
    _exit(CHILD_NO_HANDLER);
  }
  close(in->writer);
  if (!stdin_from(in->reader)) {
    _exit(CHILD_WAIT_FAILED);
  }
  char *argv[] = {"/bin/cat", NULL};
  execv(argv[0], argv);
  test_note("execv: %s (errno %d)", strerror(errno), errno);
}

// cat never asked for SIGTERM, so it must neither die of it nor jump into the
// old image's handler.
TEST(signal_exec_resets_the_dispatch) {
  int ends[2];
  REQUIRE_POSIX(pipe(ends));
  struct exec_stdin in = {ends[0], ends[1]};
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    cat_with_handler(&in);
    _exit(CHILD_EXEC_RETURNED);
  }
  close(ends[0]);
  msleep(300);
  for (int i = 0; i < 5; i++) {
    CHECK_OK(sa_signal_send(child, SIGTERM));
    msleep(20);
  }
  u8 early = 0;
  err_t e = waitod_nohang(child, &early, NULL);
  close(ends[1]);
  if (ERROR_SUCCESS == e) {
    CHECK_MSG(false, "cat died while being signalled: exit %d", early);
    close(child);
  } else {
    CHECK_ERR(e, ERROR_WAITOD_WOULD_BLOCK);
    CHECK_EQ(reap_within(child, 10000), 0);
  }
}

// --- faults ---

void proc_fault_segv(void);
void proc_fault_ud2(void);
void proc_fault_div(void);
void proc_fault_cli(void);
void proc_fault_int3(void);
void proc_fault_stack(void);
extern const char proc_ud2_at[], proc_div_at[], proc_cli_at[], proc_int3_at[],
    proc_int3_after[];

#define FAULT_ADDRESS 0x10

__asm__(
    ".pushsection .text\n"
    ".globl proc_fault_segv\n"
    "proc_fault_segv:\n"
    "  mov $" XSTR(
        FAULT_ADDRESS) ", %eax\n"
                       "  movl $1, (%rax)\n"
                       "  ret\n"
                       ".globl proc_fault_ud2, proc_ud2_at\n"
                       "proc_fault_ud2:\n"
                       "proc_ud2_at:\n"
                       "  ud2\n"
                       "  ret\n"
                       ".globl proc_fault_div, proc_div_at\n"
                       "proc_fault_div:\n"
                       "  mov $1, %eax\n"
                       "  xor %edx, %edx\n"
                       "  xor %ecx, %ecx\n"
                       "proc_div_at:\n"
                       "  divl %ecx\n"
                       "  ret\n"
                       ".globl proc_fault_cli, proc_cli_at\n"
                       "proc_fault_cli:\n"
                       "proc_cli_at:\n"
                       "  cli\n"
                       "  ret\n"
                       ".globl proc_fault_int3, proc_int3_at, proc_int3_after\n"
                       "proc_fault_int3:\n"
                       "proc_int3_at:\n"
                       "  int3\n"
                       "proc_int3_after:\n"
                       "  ret\n"
                       ".globl proc_fault_stack\n"
                       "proc_fault_stack:\n"
                       "  mov $0x8000000000000000, %rsp\n"
                       "  pushq $0\n"
                       "  ud2\n"
                       ".popsection\n");

static volatile unsigned long want_signo;
static volatile unsigned long want_extra;
static volatile unsigned long want_extra_alt;

// Must not return: the faulting instruction would fault again.
static void fault_dispatch(unsigned long signo, void *frame,
                           unsigned long extra) {
  if (want_signo != signo) {
    _exit(CHILD_FAULT_WRONG);
  }
  if (want_extra != extra && want_extra_alt != extra) {
    _exit(CHILD_FAULT_WRONG + 100);
  }
  _exit(CHILD_OK);
}

struct fault {
  unsigned long signo;
  void (*provoke)(void);
  unsigned long extra;
  unsigned long extra_alt;
};

static int fault_handled(void *arg) {
  const struct fault *f = arg;
  want_signo = f->signo;
  want_extra = f->extra;
  want_extra_alt = f->extra_alt ? f->extra_alt : f->extra;
  if (ERROR_SUCCESS != sa_signal_dispatch(fault_dispatch) ||
      ERROR_SUCCESS != sa_sigaction((int)f->signo, 1)) {
    return CHILD_NO_HANDLER;
  }
  f->provoke();
  return CHILD_NEVER_DELIVERED;
}

static int fault_unhandled(void *arg) {
  const struct fault *f = arg;
  f->provoke();
  return CHILD_NEVER_DELIVERED;
}

static void check_fault(const struct fault *f) {
  int handled = test_wait(test_spawn(fault_handled, (void *)f), 10000);
  CHECK_MSG(CHILD_OK == handled,
            "handled: exit %d (6: wrong signo, 106: wrong extra)", handled);
  int unhandled = test_wait(test_spawn(fault_unhandled, (void *)f), 10000);
  CHECK_EQ(unhandled, 128 + (int)f->signo);
}

TEST(fault_segv) {
  struct fault f = {SIGNAL_SEGV, proc_fault_segv, FAULT_ADDRESS, 0};
  check_fault(&f);
}

TEST(fault_ill) {
  struct fault f = {SIGNAL_ILL, proc_fault_ud2, (unsigned long)proc_ud2_at, 0};
  check_fault(&f);
}

TEST(fault_fpe) {
  struct fault f = {SIGNAL_FPE, proc_fault_div, (unsigned long)proc_div_at, 0};
  check_fault(&f);
}

TEST(fault_gp) {
  struct fault f = {SIGNAL_SEGV, proc_fault_cli, (unsigned long)proc_cli_at, 0};
  check_fault(&f);
}

TEST(fault_trap) {
  struct fault f = {SIGNAL_TRAP, proc_fault_int3,
                    (unsigned long)proc_int3_after,
                    (unsigned long)proc_int3_at};
  check_fault(&f);
}

// A handler's frame would go below this rsp, so even a handled stack fault
// can only take the default.
TEST(fault_bad_stack) {
  struct fault f = {SIGNAL_SEGV, proc_fault_stack, 0, 0};
  CHECK_EQ(test_wait(test_spawn(fault_handled, &f), 10000), 128 + SIGNAL_SEGV);
  CHECK_EQ(test_wait(test_spawn(fault_unhandled, &f), 10000),
           128 + SIGNAL_SEGV);
}

static volatile int fault_entries;

static void returning_dispatch(unsigned long signo, void *frame,
                               unsigned long extra) {
  if (++fault_entries > 1) {
    _exit(CHILD_NESTED);
  }
  sa_sigreturn(frame);
}

static int fault_then_return(void *arg) {
  fault_entries = 0;
  if (ERROR_SUCCESS != sa_signal_dispatch(returning_dispatch) ||
      ERROR_SUCCESS != sa_sigaction(SIGNAL_SEGV, 1)) {
    return CHILD_NO_HANDLER;
  }
  proc_fault_segv();
  return CHILD_NEVER_DELIVERED;
}

// One shot: the re-run fault takes the default instead of looping.
TEST(fault_handler_is_one_shot) {
  CHECK_EQ(test_wait(test_spawn(fault_then_return, NULL), 10000),
           128 + SIGNAL_SEGV);
}

// --- register state across an asynchronous delivery ---

#define REG_HITS 3

static volatile int reg_hits;

static void clobbering_handler(int signo) {
  __asm__ volatile("pcmpeqd %%xmm0, %%xmm0\n"
                   "pcmpeqd %%xmm1, %%xmm1\n"
                   "pcmpeqd %%xmm2, %%xmm2\n"
                   "pcmpeqd %%xmm3, %%xmm3\n"
                   "pcmpeqd %%xmm4, %%xmm4\n"
                   "pcmpeqd %%xmm5, %%xmm5\n"
                   "pcmpeqd %%xmm6, %%xmm6\n"
                   "pcmpeqd %%xmm7, %%xmm7\n"
                   "pcmpeqd %%xmm8, %%xmm8\n"
                   "pcmpeqd %%xmm9, %%xmm9\n"
                   "pcmpeqd %%xmm10, %%xmm10\n"
                   "pcmpeqd %%xmm11, %%xmm11\n"
                   "pcmpeqd %%xmm12, %%xmm12\n"
                   "pcmpeqd %%xmm13, %%xmm13\n"
                   "pcmpeqd %%xmm14, %%xmm14\n"
                   "pcmpeqd %%xmm15, %%xmm15\n"
                   "mov $-1, %%rcx\n"
                   "mov $-1, %%rdx\n"
                   "mov $-1, %%rsi\n"
                   "mov $-1, %%rdi\n"
                   "mov $-1, %%r8\n"
                   "mov $-1, %%r9\n"
                   "mov $-1, %%r10\n"
                   "mov $-1, %%r11\n" ::
                       : "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11",
                         "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6",
                         "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12",
                         "xmm13", "xmm14", "xmm15", "memory");
  reg_hits++;
}

static int registers_survive(void *arg) {
  reg_hits = 0;
  if (SIG_ERR == signal(SIGTERM, clobbering_handler)) {
    return CHILD_NO_HANDLER;
  }
  static u64 gp_in[13];
  static u8 xmm_in[256];
  for (int i = 0; i < 13; i++) {
    gp_in[i] = 0x0101010101010101ull * (u64)(i + 1) + 0x1234;
  }
  for (int i = 0; i < 256; i++) {
    xmm_in[i] = (u8)(i * 37 + 11);
  }
  static u64 gp_out[13];
  static u8 xmm_out[256];
  ready_signal(arg);
  __asm__ volatile("movdqu 0+%[xi], %%xmm0\n"
                   "movdqu 16+%[xi], %%xmm1\n"
                   "movdqu 32+%[xi], %%xmm2\n"
                   "movdqu 48+%[xi], %%xmm3\n"
                   "movdqu 64+%[xi], %%xmm4\n"
                   "movdqu 80+%[xi], %%xmm5\n"
                   "movdqu 96+%[xi], %%xmm6\n"
                   "movdqu 112+%[xi], %%xmm7\n"
                   "movdqu 128+%[xi], %%xmm8\n"
                   "movdqu 144+%[xi], %%xmm9\n"
                   "movdqu 160+%[xi], %%xmm10\n"
                   "movdqu 176+%[xi], %%xmm11\n"
                   "movdqu 192+%[xi], %%xmm12\n"
                   "movdqu 208+%[xi], %%xmm13\n"
                   "movdqu 224+%[xi], %%xmm14\n"
                   "movdqu 240+%[xi], %%xmm15\n"
                   "mov 0+%[gi], %%rbx\n"
                   "mov 8+%[gi], %%rcx\n"
                   "mov 16+%[gi], %%rdx\n"
                   "mov 24+%[gi], %%rsi\n"
                   "mov 32+%[gi], %%rdi\n"
                   "mov 40+%[gi], %%r8\n"
                   "mov 48+%[gi], %%r9\n"
                   "mov 56+%[gi], %%r10\n"
                   "mov 64+%[gi], %%r11\n"
                   "mov 72+%[gi], %%r12\n"
                   "mov 80+%[gi], %%r13\n"
                   "mov 88+%[gi], %%r14\n"
                   "mov 96+%[gi], %%r15\n"
                   "1:\n"
                   "cmpl $" XSTR(REG_HITS) ", %[hits]\n"
                                           "jl 1b\n"
                                           "mov %%rbx, 0+%[go]\n"
                                           "mov %%rcx, 8+%[go]\n"
                                           "mov %%rdx, 16+%[go]\n"
                                           "mov %%rsi, 24+%[go]\n"
                                           "mov %%rdi, 32+%[go]\n"
                                           "mov %%r8, 40+%[go]\n"
                                           "mov %%r9, 48+%[go]\n"
                                           "mov %%r10, 56+%[go]\n"
                                           "mov %%r11, 64+%[go]\n"
                                           "mov %%r12, 72+%[go]\n"
                                           "mov %%r13, 80+%[go]\n"
                                           "mov %%r14, 88+%[go]\n"
                                           "mov %%r15, 96+%[go]\n"
                                           "movdqu %%xmm0, 0+%[xo]\n"
                                           "movdqu %%xmm1, 16+%[xo]\n"
                                           "movdqu %%xmm2, 32+%[xo]\n"
                                           "movdqu %%xmm3, 48+%[xo]\n"
                                           "movdqu %%xmm4, 64+%[xo]\n"
                                           "movdqu %%xmm5, 80+%[xo]\n"
                                           "movdqu %%xmm6, 96+%[xo]\n"
                                           "movdqu %%xmm7, 112+%[xo]\n"
                                           "movdqu %%xmm8, 128+%[xo]\n"
                                           "movdqu %%xmm9, 144+%[xo]\n"
                                           "movdqu %%xmm10, 160+%[xo]\n"
                                           "movdqu %%xmm11, 176+%[xo]\n"
                                           "movdqu %%xmm12, 192+%[xo]\n"
                                           "movdqu %%xmm13, 208+%[xo]\n"
                                           "movdqu %%xmm14, 224+%[xo]\n"
                                           "movdqu %%xmm15, 240+%[xo]\n"
                   : [go] "=m"(gp_out), [xo] "=m"(xmm_out)
                   : [gi] "m"(gp_in), [xi] "m"(xmm_in), [hits] "m"(reg_hits)
                   : "rbx", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10",
                     "r11", "r12", "r13", "r14", "r15", "xmm0", "xmm1", "xmm2",
                     "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9",
                     "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "cc",
                     "memory");
  static const char *const names[13] = {"rbx", "rcx", "rdx", "rsi", "rdi",
                                        "r8",  "r9",  "r10", "r11", "r12",
                                        "r13", "r14", "r15"};
  for (int i = 0; i < 13; i++) {
    CHECK_MSG(gp_out[i] == gp_in[i], "%s: 0x%llx, was 0x%llx", names[i],
              (unsigned long long)gp_out[i], (unsigned long long)gp_in[i]);
  }
  for (int i = 0; i < 16; i++) {
    CHECK_MSG(0 == memcmp(xmm_out + 16 * i, xmm_in + 16 * i, 16),
              "xmm%d changed", i);
  }
  return CHILD_OK;
}

TEST(signal_async_delivery_preserves_registers) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(registers_survive, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  CHECK_EQ(signal_until_exit(child, SIGTERM, 5, 15000), CHILD_OK);
  ready_close(&ready);
}
