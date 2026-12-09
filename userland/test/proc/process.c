// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/kpoll.h>
#include <sys/mman.h>
#include <sys/uptime.h>
#include <sys/usage.h>
#include <sys/wait.h>
#include <unistd.h>

#include "harness.h"
#include "proc.h"

static int spawn_exit(int code) {
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    exit(code);
  }
  return child;
}

TEST(fork_exit_codes_round_trip) {
  static const int codes[] = {0, 1, 2, 42, 100, 127, 128, 200, 254, 255};
  for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
    int child = -1;
    pid_t pid = fork_handle(&child);
    REQUIRE(-1 != pid);
    if (0 == pid) {
      exit(codes[i]);
    }
    u8 code = 0;
    pid_t reaped = 0;
    CHECK_OK(waitod(child, &code, &reaped));
    CHECK_EQ(code, codes[i]);
    CHECK_EQ(reaped, pid);
    close(child);
  }
  CHECK_EQ(test_wait(spawn_exit(256 + 7), 5000), 7);
}

TEST(fork_handle_child_sees_minus_one) {
  int child = 12345;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    exit(-1 == child ? 0 : 1);
  }
  CHECK_GE(child, 0);
  CHECK_GT(pid, 0);
  CHECK_NE(pid, getpid());
  CHECK_EQ(test_wait(child, 5000), 0);
}

TEST(waitod_any_reaps_every_child) {
  pid_t pids[3];
  for (int i = 0; i < 3; i++) {
    pids[i] = fork();
    REQUIRE(-1 != pids[i]);
    if (0 == pids[i]) {
      exit(11 + i);
    }
  }
  bool seen[3] = {false, false, false};
  for (int n = 0; n < 3; n++) {
    u8 code = 0;
    pid_t pid = 0;
    REQUIRE_OK(waitod(-1, &code, &pid));
    int which = -1;
    for (int i = 0; i < 3; i++) {
      if (pids[i] == pid) {
        which = i;
      }
    }
    CHECK_MSG(which >= 0, "waitod(-1) reaped pid %d, not one of ours", pid);
    if (which >= 0) {
      CHECK(!seen[which]);
      seen[which] = true;
      CHECK_EQ(code, 11 + which);
    }
  }
  CHECK_ERR(waitod_nohang(-1, NULL, NULL), ERROR_NO_CHILD);
}

TEST_CASE(waitod_without_children_is_no_child, 5000, 0) {
  CHECK_ERR(waitod(-1, NULL, NULL), ERROR_NO_CHILD);
  CHECK_ERR(waitod_nohang(-1, NULL, NULL), ERROR_NO_CHILD);
  errno = 0;
  CHECK_EQ(wait(NULL), -1);
  CHECK_EQ(errno, ECHILD);
}

TEST(waitod_nohang_live_child_would_block) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    close(w);
    char byte;
    UNUSED(sa_ipc_recv(r, &byte, 1, NULL, NULL, 0, NULL, TIMEOUT_IPC_FOREVER));
    exit(9);
  }
  close(r);
  u8 code = 0xAA;
  pid_t reaped = 0x5A5A;
  CHECK_ERR(waitod_nohang(child, &code, &reaped), ERROR_WAITOD_WOULD_BLOCK);
  CHECK_EQ(code, 0xAA);
  CHECK_EQ(reaped, 0x5A5A);
  CHECK_ERR(waitod_nohang(-1, &code, &reaped), ERROR_WAITOD_WOULD_BLOCK);
  close(w);
  CHECK_EQ(reap_within(child, 5000), 9);
}

TEST(waitod_rejects_what_is_not_a_child_handle) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_ERR(waitod(r, NULL, NULL), ERROR_NOT_A_PROCESS);
  CHECK_ERR(waitod_nohang(w, NULL, NULL), ERROR_NOT_A_PROCESS);
  int kq;
  REQUIRE_OK(sa_kpoll_create(&kq));
  CHECK_ERR(waitod(kq, NULL, NULL), ERROR_NOT_A_PROCESS);
  close(kq);
  close(r);
  close(w);
  CHECK_ERR(waitod(r, NULL, NULL), ERROR_INVALID_OD);
  CHECK_ERR(waitod(-2, NULL, NULL), ERROR_INVALID_OD);
  CHECK_ERR(waitod(INT_MAX, NULL, NULL), ERROR_INVALID_OD);
}

TEST(waitod_reaped_handle_nohang) {
  int child = spawn_exit(3);
  u8 code = 0;
  REQUIRE_OK(waitod(child, &code, NULL));
  CHECK_EQ(code, 3);
  code = 0xAA;
  CHECK_NE(waitod_nohang(child, &code, NULL), ERROR_SUCCESS);
  CHECK_EQ(code, 0xAA);
  close(child);

  child = spawn_exit(4);
  REQUIRE_OK(waitod(-1, &code, NULL));
  CHECK_EQ(code, 4);
  CHECK_NE(waitod_nohang(child, &code, NULL), ERROR_SUCCESS);
  close(child);
}

TEST_CASE(waitod_reaped_handle_blocking, 5000, 0) {
  int child = spawn_exit(3);
  REQUIRE_OK(waitod(child, NULL, NULL));
  CHECK_NE(waitod(child, NULL, NULL), ERROR_SUCCESS);
  close(child);
}

TEST(waitod_bad_out_pointer_leaves_no_zombie) {
  int child = spawn_exit(5);
  msleep(20);
  CHECK_ERR(waitod(child, (u8 *)0xffffff8000000000ull, NULL),
            ERROR_INVALID_USER_MEMORY);
  int got = reap_within(child, 2000);
  if (-1 == got) {
    // Reaped by the failed call: then the handle must say so.
    CHECK_ERR(sa_process_snapshot(child, NULL, 0, &(u64){0}),
              ERROR_NOT_A_PROCESS);
    close(child);
  } else {
    CHECK_EQ(got, 5);
  }
}

static int sibling_waits(void *arg) {
  int handle = *(int *)arg;
  u8 code = 0;
  for (int i = 0; i < 50; i++) {
    err_t e = waitod_nohang(handle, &code, NULL);
    CHECK_MSG(ERROR_SUCCESS != e,
              "reaped a process that is not its child (code %d)", code);
    if (ERROR_SUCCESS == e) {
      return 1;
    }
    msleep(5);
  }
  return 0;
}

static int sibling_waits_blocking(void *arg) {
  int handle = *(int *)arg;
  CHECK_ERR(waitod(handle, NULL, NULL), ERROR_NO_CHILD);
  CHECK_ERR(waitod_nohang(handle, NULL, NULL), ERROR_NO_CHILD);
  return 0;
}

TEST_CASE(waitod_sibling_handle_is_no_child, 10000, 0) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int target = -1;
  pid_t pid = fork_handle(&target);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    close(w);
    char byte;
    UNUSED(sa_ipc_recv(r, &byte, 1, NULL, NULL, 0, NULL, TIMEOUT_IPC_FOREVER));
    exit(22);
  }
  close(r);
  int sibling = test_spawn(sibling_waits_blocking, &target);
  CHECK_EQ(test_wait(sibling, 5000), 0);
  close(w);
  CHECK_EQ(reap_within(target, 5000), 22);
}

TEST(waitod_sibling_handle_cannot_reap) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int target = -1;
  pid_t pid = fork_handle(&target);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    close(w);
    char byte;
    UNUSED(sa_ipc_recv(r, &byte, 1, NULL, NULL, 0, NULL, TIMEOUT_IPC_FOREVER));
    exit(21);
  }
  close(r);
  int sibling = test_spawn(sibling_waits, &target);
  msleep(50);
  close(w);
  CHECK_EQ(test_wait(sibling, 10000), 0);
  CHECK_EQ(reap_within(target, 5000), 21);
}

static int global_word = 1111;

TEST(fork_memory_is_private) {
  char *heap = malloc(65536);
  REQUIRE(heap);
  memset(heap, 'p', 65536);
  volatile char stack[4096];
  memset((char *)stack, 's', sizeof(stack));
  global_word = 1111;

  struct ready to_parent, to_child;
  ready_init(&to_parent);
  ready_init(&to_child);
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    global_word = 2222;
    memset(heap, 'c', 65536);
    memset((char *)stack, 'C', sizeof(stack));
    ready_signal(&to_parent);
    if (!ready_wait(&to_child, 10000)) {
      exit(2);
    }
    bool ok = 2222 == global_word && 'c' == heap[0] && 'c' == heap[65535] &&
              'C' == stack[0] && 'C' == stack[sizeof(stack) - 1];
    exit(ok ? 0 : 1);
  }
  REQUIRE(ready_wait(&to_parent, 10000));
  CHECK_EQ(global_word, 1111);
  CHECK_EQ(heap[0], 'p');
  CHECK_EQ(heap[65535], 'p');
  CHECK_EQ(stack[0], 's');
  CHECK_EQ(stack[sizeof(stack) - 1], 's');
  global_word = 3333;
  memset(heap, 'P', 65536);
  memset((char *)stack, 'S', sizeof(stack));
  ready_signal(&to_child);
  CHECK_EQ(test_wait(child, 10000), 0);
  ready_close(&to_parent);
  ready_close(&to_child);
  free(heap);
}

TEST(fork_ods_name_the_same_objects) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    const char msg[] = "from-child";
    err_t e = sa_ipc_send(w, msg, sizeof(msg), NULL, 0, NULL, 5000);
    close(r);
    close(w);
    exit(ERROR_SUCCESS == e ? 0 : 1);
  }
  char buf[32] = {0};
  u64 len = 0;
  CHECK_OK(sa_ipc_recv(r, buf, sizeof(buf), &len, NULL, 0, NULL, 5000));
  CHECK_STR_EQ(buf, "from-child");
  CHECK_EQ(test_wait(child, 5000), 0);

  const char msg[] = "still-open";
  CHECK_OK(sa_ipc_send(w, msg, sizeof(msg), NULL, 0, NULL, 1000));
  memset(buf, 0, sizeof(buf));
  CHECK_OK(sa_ipc_recv(r, buf, sizeof(buf), &len, NULL, 0, NULL, 1000));
  CHECK_STR_EQ(buf, "still-open");
  close(r);
  close(w);
}

TEST(fork_od_table_is_a_snapshot) {
  struct ready sync;
  ready_init(&sync);
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    int later = -1;
    u64 len = 0;
    if (ERROR_SUCCESS != sa_ipc_recv(sync.reader, &later, sizeof(later), &len,
                                     NULL, 0, NULL, 10000)) {
      exit(2);
    }
    exit(od_is_open(later) ? 1 : 0);
  }
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_OK(sa_ipc_send(sync.writer, &r, sizeof(r), NULL, 0, NULL, 1000));
  CHECK_EQ(test_wait(child, 10000), 0);
  close(r);
  close(w);
  ready_close(&sync);
}

__attribute__((noreturn)) static void chain(int depth) {
  if (0 == depth) {
    exit(0);
  }
  int child = -1;
  pid_t pid = fork_handle(&child);
  if (-1 == pid) {
    exit(200);
  }
  if (0 == pid) {
    chain(depth - 1);
  }
  u8 code = 0;
  if (ERROR_SUCCESS != waitod(child, &code, NULL)) {
    exit(201);
  }
  exit(code >= 200 ? code : code + 1);
}

TEST_CASE(fork_deep_chain, 30000, 0) {
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    chain(32);
  }
  CHECK_EQ(test_wait(child, 30000), 32);
}

#define FANOUT 64

TEST_CASE(fork_wide_fanout, 30000, 0) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int children[FANOUT];
  int started = 0;
  for (; started < FANOUT; started++) {
    int child = -1;
    pid_t pid = fork_handle(&child);
    CHECK_MSG(-1 != pid, "fork %d failed: %s (errno %d)", started,
              strerror(errno), errno);
    if (-1 == pid) {
      break;
    }
    if (0 == pid) {
      close(w);
      char byte;
      err_t e =
          sa_ipc_recv(r, &byte, 1, NULL, NULL, 0, NULL, TIMEOUT_IPC_FOREVER);
      exit(ERROR_IPC_CHANNEL_CLOSED == e ? started : 255);
    }
    children[started] = child;
  }
  close(r);
  msleep(50);
  for (int i = 0; i < started; i++) {
    CHECK_ERR(waitod_nohang(children[i], NULL, NULL), ERROR_WAITOD_WOULD_BLOCK);
  }
  int self;
  REQUIRE_OK(sa_process_self(&self));
  u64 total = 0;
  CHECK_OK(sa_process_snapshot(self, NULL, 0, &total));
  CHECK_GE(total, (u64)started + 1);
  close(self);
  close(w);
  for (int i = 0; i < started; i++) {
    CHECK_EQ(reap_within(children[i], 10000), i);
  }
}

TEST(process_pid_names_the_child) {
  struct ready sync;
  ready_init(&sync);
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    u64 mine = 0;
    if (ERROR_SUCCESS != sa_process_pid(OD_SELF, &mine)) {
      exit(2);
    }
    if (ERROR_SUCCESS != sa_ipc_send(sync.writer, &mine, sizeof(mine), NULL, 0,
                                     NULL, 5000)) {
      exit(3);
    }
    exit((u64)getpid() == mine ? 0 : 1);
  }
  u64 via_handle = 0, via_child = 0, self = 0;
  CHECK_OK(sa_process_pid(child, &via_handle));
  CHECK_EQ(via_handle, (u64)pid);
  u64 len = 0;
  CHECK_OK(sa_ipc_recv(sync.reader, &via_child, sizeof(via_child), &len, NULL,
                       0, NULL, 5000));
  CHECK_EQ(via_child, (u64)pid);
  CHECK_OK(sa_process_pid(OD_SELF, &self));
  CHECK_EQ(self, (u64)getpid());
  CHECK_ERR(sa_process_pid(sync.reader, &self), ERROR_NOT_A_PROCESS);
  CHECK_EQ(test_wait(child, 5000), 0);
  ready_close(&sync);
}

static int grandchild_heartbeat(int writer) {
  for (;;) {
    char byte = 'h';
    if (ERROR_SUCCESS !=
        sa_ipc_send(writer, &byte, 1, NULL, 0, NULL, TIMEOUT_IPC_FOREVER)) {
      exit(1);
    }
    msleep(20);
  }
}

static int start_orphan(int *out_grandchild, pid_t *out_middle_pid,
                        int *out_beats) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int handoff_r, handoff_w;
  REQUIRE_OK(sa_channel(&handoff_r, &handoff_w));
  int middle = -1;
  pid_t middle_pid = fork_handle(&middle);
  REQUIRE(-1 != middle_pid);
  if (0 == middle_pid) {
    close(r);
    int grandchild = -1;
    pid_t pid = fork_handle(&grandchild);
    if (-1 == pid) {
      exit(2);
    }
    if (0 == pid) {
      grandchild_heartbeat(w);
    }
    if (ERROR_SUCCESS != sa_ipc_send(handoff_w, &pid, sizeof(pid), &grandchild,
                                     1, NULL, 5000)) {
      exit(3);
    }
    exit(0);
  }
  close(w);
  close(handoff_w);
  pid_t grandchild_pid = 0;
  int grandchild = -1;
  u64 len = 0, nods = 0;
  CHECK_OK(sa_ipc_recv(handoff_r, &grandchild_pid, sizeof(grandchild_pid),
                       &len, &grandchild, 1, &nods, 5000));
  close(handoff_r);
  CHECK_EQ(nods, 1);
  CHECK_EQ(test_wait(middle, 5000), 0);
  *out_grandchild = grandchild;
  *out_middle_pid = middle_pid;
  *out_beats = r;
  return grandchild_pid;
}

TEST_CASE(orphan_survives_and_init_reaps_it, 20000, 0) {
  int grandchild, beats;
  pid_t middle_pid;
  pid_t pid = start_orphan(&grandchild, &middle_pid, &beats);
  REQUIRE_GE(grandchild, 0);

  char byte;
  for (int i = 0; i < 3; i++) {
    CHECK_OK(sa_ipc_recv(beats, &byte, 1, NULL, NULL, 0, NULL, 5000));
  }
  struct usage_process record;
  u64 total = 0;
  CHECK_OK(sa_process_snapshot(grandchild, &record, 1, &total));
  CHECK_EQ(total, 1);
  CHECK_EQ(record.pid, (u64)pid);
  CHECK_NE(record.parent_pid, (u64)middle_pid);
  CHECK_EQ(record.parent_pid, 1);

  CHECK_ERR(waitod_nohang(grandchild, NULL, NULL), ERROR_NO_CHILD);
  CHECK_OK(sa_process_kill(grandchild));
  err_t e = ERROR_SUCCESS;
  for (int i = 0; i < 500; i++) {
    if (ERROR_NOT_A_PROCESS ==
        (e = sa_process_snapshot(grandchild, NULL, 0, &total))) {
      break;
    }
    msleep(10);
  }
  CHECK_MSG(ERROR_NOT_A_PROCESS == e, "killed orphan never reaped: %s (%d)",
            error_name(e), e);
  close(grandchild);
  close(beats);
}

TEST(fork_from_a_tiny_allocator_fails_cleanly) {
  int tiny;
  REQUIRE_OK(sa_alloc_mint(sa_default_allocator(), ALLOC_TIER_BEST_EFFORT,
                           65536, 4, &tiny));
  int self;
  REQUIRE_OK(sa_process_self(&self));
  u64 before = 0, after = 0;
  CHECK_OK(sa_process_snapshot(self, NULL, 0, &before));
  int probe_before;
  REQUIRE_OK(sa_dup(1, 0, &probe_before));
  close(probe_before);

  pid_t pid = -1;
  err_t e = sa_fork_from(tiny, &pid);
  if (ERROR_SUCCESS == e && 0 == pid) {
    _exit(0);
  }
  CHECK_MSG(ERROR_SUCCESS != e, "fork charged to a 4-frame allocator worked");
  if (ERROR_SUCCESS == e) {
    UNUSED(waitod(-1, NULL, NULL));
  }

  int child = -1;
  e = sa_fork_handle_from(tiny, &pid, &child);
  if (ERROR_SUCCESS == e && 0 == pid) {
    _exit(0);
  }
  CHECK_NE(e, ERROR_SUCCESS);
  if (ERROR_SUCCESS == e) {
    UNUSED(test_wait(child, 5000));
  }
  int probe_after;
  REQUIRE_OK(sa_dup(1, 0, &probe_after));
  close(probe_after);
  CHECK_EQ(probe_after, probe_before);
  CHECK_OK(sa_process_snapshot(self, NULL, 0, &after));
  CHECK_EQ(after, before);
  close(self);
  close(tiny);

  child = spawn_exit(17);
  CHECK_EQ(test_wait(child, 5000), 17);
}

TEST(fork_rejects_bad_out_pointers) {
  pid_t *kernel = (pid_t *)0xffffff8000000000ull;
  CHECK_ERR(sa_fork(kernel), ERROR_INVALID_USER_MEMORY);
  pid_t pid = -1;
  CHECK_ERR(sa_fork_handle(&pid, (int *)kernel), ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(waitod_nohang(-1, NULL, NULL), ERROR_NO_CHILD);
}

// --- kill ---

static int forever_msleep(void *arg) {
  struct ready *ready = arg;
  if (ready) {
    ready_signal(ready);
  }
  for (;;) {
    msleep(50);
  }
  return 0;
}

static int forever_blocked_recv(void *arg) {
  struct ready *ready = arg;
  int reader, writer;
  if (ERROR_SUCCESS != sa_channel(&reader, &writer)) {
    return 2;
  }
  ready_signal(ready);
  char buf[16];
  for (;;) {
    UNUSED(sa_ipc_recv(reader, buf, sizeof(buf), NULL, NULL, 0, NULL,
                       TIMEOUT_IPC_FOREVER));
  }
}

static int forever_spin(void *arg) {
  struct ready *ready = arg;
  ready_signal(ready);
  for (volatile u64 i = 0;; i++) {
  }
  return 0;
}

static void kill_parked(int (*body)(void *)) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(body, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  msleep(100);
  u64 pid = 0;
  CHECK_OK(sa_process_pid(child, &pid));
  CHECK_OK(sa_process_kill(child));
  u8 code = 0;
  pid_t reaped = 0;
  CHECK_OK(waitod(child, &code, &reaped));
  CHECK_EQ(code, TASK_KILL_EXIT_CODE);
  CHECK_EQ(reaped, (pid_t)pid);
  close(child);
  ready_close(&ready);
}

TEST(kill_wrong_type) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_ERR(sa_process_kill(r), ERROR_NOT_A_PROCESS);
  CHECK_EQ(process_kill(w), -1);
  close(r);
  close(w);
  CHECK_ERR(sa_process_kill(r), ERROR_INVALID_OD);
}

TEST(kill_during_msleep) {
  kill_parked(forever_msleep);
}

TEST(kill_during_blocked_recv) {
  kill_parked(forever_blocked_recv);
}

TEST(kill_spinning_without_syscalls) {
  kill_parked(forever_spin);
}

TEST(kill_dead_child_succeeds_and_keeps_code) {
  int child = spawn_exit(5);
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
  CHECK(dead);
  CHECK_OK(sa_process_kill(child));
  CHECK_OK(sa_process_kill(child));
  u8 code = 0;
  CHECK_OK(waitod(child, &code, NULL));
  CHECK_EQ(code, 5);
  CHECK_EQ(process_kill(child), 0);
  CHECK_OK(sa_process_kill(child));
  close(child);
}

TEST(kill_twice_is_one_death) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(forever_msleep, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  CHECK_OK(sa_process_kill(child));
  CHECK_OK(sa_process_kill(child));
  CHECK_EQ(reap_within(child, 5000), TASK_KILL_EXIT_CODE);
  ready_close(&ready);
}

TEST(kill_loop) {
  u64 n = test_scale(64);
  for (u64 i = 0; i < n; i++) {
    int child = -1;
    pid_t pid = fork_handle(&child);
    REQUIRE(-1 != pid);
    if (0 == pid) {
      for (;;) {
        msleep(50);
      }
    }
    REQUIRE_OK(sa_process_kill(child));
    u8 code = 0;
    REQUIRE_OK(waitod(child, &code, NULL));
    CHECK_MSG(TASK_KILL_EXIT_CODE == code, "exit %d at %llu", code,
              (unsigned long long)i);
    close(child);
  }
}

static int waits_on_its_own_child(void *arg) {
  int handoff = *(int *)arg;
  int grandchild = -1;
  pid_t pid = fork_handle(&grandchild);
  if (-1 == pid) {
    return 2;
  }
  if (0 == pid) {
    for (;;) {
      msleep(50);
    }
  }
  if (ERROR_SUCCESS !=
      sa_ipc_send(handoff, &pid, sizeof(pid), &grandchild, 1, NULL, 5000)) {
    return 3;
  }
  UNUSED(waitod(grandchild, NULL, NULL));
  return 4;
}

TEST_CASE(kill_during_waitod, 20000, 0) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int child = test_spawn(waits_on_its_own_child, &w);
  pid_t gpid = 0;
  int grandchild = -1;
  u64 nods = 0;
  REQUIRE_OK(sa_ipc_recv(r, &gpid, sizeof(gpid), NULL, &grandchild, 1, &nods,
                         10000));
  REQUIRE_EQ(nods, 1);
  msleep(100);
  CHECK_OK(sa_process_kill(child));
  int code = reap_within(child, 3000);
  CHECK_MSG(TASK_KILL_EXIT_CODE == code,
            "a child parked in waitod outlived SIGKILL (got %d)", code);
  // Ending the grandchild ends the wait, which lets any pending kill land.
  CHECK_OK(sa_process_kill(grandchild));
  if (-1 == code) {
    CHECK_EQ(reap_within(child, 10000), TASK_KILL_EXIT_CODE);
  }
  close(grandchild);
  close(r);
  close(w);
}

static volatile int handler_entered;

static void spin_in_handler(int signo) {
  handler_entered = 1;
  for (;;) {
  }
}

static int handler_that_never_returns(void *arg) {
  struct ready *ready = arg;
  handler_entered = 0;
  if (SIG_ERR == signal(SIGTERM, spin_in_handler)) {
    return CHILD_NO_HANDLER;
  }
  ready_signal(ready);
  for (;;) {
    u64 ms;
    UNUSED(sa_uptime_ms(&ms));
  }
}

TEST(kill_beats_a_handler_that_never_returns) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(handler_that_never_returns, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  CHECK_OK(sa_signal_send(child, SIGTERM));
  msleep(100);
  CHECK_ERR(waitod_nohang(child, NULL, NULL), ERROR_WAITOD_WOULD_BLOCK);
  CHECK_EQ(kill_and_reap(child, 5000), TASK_KILL_EXIT_CODE);
  ready_close(&ready);
}
