// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/usage.h>
#include <sys/wait.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

#include "harness.h"
#include "proc.h"

#define RECORDS 128

static struct usage_process records[RECORDS];

static const struct usage_process *find(u64 pid, u64 total) {
  for (u64 i = 0; i < total && i < RECORDS; i++) {
    if (records[i].pid == pid) {
      return &records[i];
    }
  }
  return NULL;
}

static void burn_cpu_ms(u64 ms) {
  u64 end = test_now_ns() + ms * 1000000ull;
  while (test_now_ns() < end) {
  }
}

static int inspect_parent(void *arg) {
  int inspect = *(int *)arg;
  u64 total = 0;
  CHECK_OK(sa_process_snapshot(inspect, records, RECORDS, &total));
  CHECK_ERR(sa_signal_send(inspect, SIGTERM), ERROR_PERMISSION_DENIED);
  CHECK_ERR(waitod_nohang(inspect, NULL, NULL), ERROR_PERMISSION_DENIED);
  return 0;
}

TEST(usage_minted_handle_only_inspects) {
  int self;
  REQUIRE_OK(sa_process_self(&self));
  int inspect;
  REQUIRE_OK(sa_process_mint(self, PROCESS_RIGHT_INSPECT, &inspect));
  CHECK_ERR(sa_signal_send(inspect, SIGTERM), ERROR_PERMISSION_DENIED);
  CHECK_ERR(sa_process_kill(inspect), ERROR_PERMISSION_DENIED);
  CHECK_ERR(waitod_nohang(inspect, NULL, NULL), ERROR_PERMISSION_DENIED);
  CHECK_ERR(waitod(inspect, NULL, NULL), ERROR_PERMISSION_DENIED);
  u64 pid = 0;
  CHECK_OK(sa_process_pid(inspect, &pid));
  CHECK_EQ(pid, (u64)getpid());
  CHECK_EQ(test_wait(test_spawn(inspect_parent, &inspect), 5000), 0);

  int none;
  CHECK_ERR(sa_process_mint(inspect, PROCESS_RIGHT_SIGNAL, &none),
            ERROR_PERMISSION_DENIED);
  CHECK_ERR(sa_process_mint(self, PROCESS_RIGHTS_ALL + 1, &none),
            ERROR_INVALID_ARGUMENT);
  REQUIRE_OK(sa_process_mint(inspect, 0, &none));
  CHECK_ERR(sa_process_pid(none, &pid), ERROR_PERMISSION_DENIED);
  close(none);
  close(inspect);
  close(self);
}

TEST(usage_self_handle_has_every_right) {
  int self;
  REQUIRE_OK(sa_process_self(&self));
  CHECK_ERR(waitod_nohang(self, NULL, NULL), ERROR_NO_CHILD);
  CHECK_OK(sa_signal_send(self, SIGURG));
  u64 pid = 0;
  CHECK_OK(sa_process_pid(self, &pid));
  CHECK_EQ(pid, (u64)getpid());
  close(self);
}

TEST(usage_snapshot_of_self) {
  burn_cpu_ms(20);
  // cpu_us is charged when the core switches away; the sleep makes it switch.
  msleep(1);
  int self;
  REQUIRE_OK(sa_process_self(&self));
  u64 total = 0;
  REQUIRE_OK(sa_process_snapshot(self, records, RECORDS, &total));
  REQUIRE_GE(total, 1);
  const struct usage_process *me = find((u64)getpid(), total);
  REQUIRE(me);
  CHECK_GT(me->cpu_us, 0);
  CHECK_GT(me->private_frames, 0);
  CHECK_GE(me->virtual_pages, me->private_frames);
  CHECK_EQ(me->state, USAGE_STATE_RUNNING);
  CHECK_LE(me->name_length, USAGE_NAME_MAX);

  struct ready ready;
  ready_init(&ready);
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    ready_signal(&ready);
    msleep(10000);
    exit(0);
  }
  REQUIRE(ready_wait(&ready, 5000));
  u64 with_child = 0;
  CHECK_OK(sa_process_snapshot(self, records, RECORDS, &with_child));
  CHECK_EQ(with_child, total + 1);
  const struct usage_process *c = find((u64)pid, with_child);
  CHECK(c);
  if (c) {
    CHECK_EQ(c->parent_pid, (u64)getpid());
  }
  CHECK_EQ(kill_and_reap(child, 5000), TASK_KILL_EXIT_CODE);
  close(self);
  ready_close(&ready);
}

TEST(usage_snapshot_of_child_then_reaped) {
  struct ready ready;
  ready_init(&ready);
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    ready_signal(&ready);
    msleep(200);
    exit(0);
  }
  REQUIRE(ready_wait(&ready, 5000));
  u64 total = 0;
  CHECK_OK(sa_process_snapshot(child, records, RECORDS, &total));
  CHECK_EQ(total, 1);
  CHECK_EQ(records[0].pid, (u64)pid);
  CHECK_EQ(records[0].parent_pid, (u64)getpid());
  CHECK_OK(waitod(child, NULL, NULL));
  CHECK_ERR(sa_process_snapshot(child, NULL, 0, &total), ERROR_NOT_A_PROCESS);
  CHECK_ERR(sa_process_snapshot(child, records, RECORDS, &total),
            ERROR_NOT_A_PROCESS);
  close(child);
  ready_close(&ready);
}

TEST(usage_snapshot_argument_checks) {
  int self;
  REQUIRE_OK(sa_process_self(&self));
  u64 total = 0;
  CHECK_OK(sa_process_snapshot(self, NULL, 0, &total));
  CHECK_GE(total, 1);
  CHECK_ERR(sa_process_snapshot(self, records, USAGE_SNAPSHOT_MAX + 1, &total),
            ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_process_snapshot(self,
                                (struct usage_process *)0xffffff8000000000ull,
                                1, &total),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(sa_process_snapshot(self, records, 1, (u64 *)0xffffff8000000000ull),
            ERROR_INVALID_USER_MEMORY);
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_ERR(sa_process_snapshot(r, NULL, 0, &total), ERROR_NOT_A_PROCESS);
  close(r);
  close(w);
  CHECK_ERR(sa_process_snapshot(r, NULL, 0, &total), ERROR_INVALID_OD);
  close(self);
}

// The total is the whole subtree; only `capacity` records are written.
TEST(usage_snapshot_short_buffer) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int children[3];
  for (int i = 0; i < 3; i++) {
    int child = -1;
    pid_t pid = fork_handle(&child);
    REQUIRE(-1 != pid);
    if (0 == pid) {
      close(w);
      char byte;
      UNUSED(
          sa_ipc_recv(r, &byte, 1, NULL, NULL, 0, NULL, TIMEOUT_IPC_FOREVER));
      exit(0);
    }
    children[i] = child;
  }
  close(r);
  int self;
  REQUIRE_OK(sa_process_self(&self));
  memset(records, 0xEE, sizeof(records));
  u64 total = 0;
  CHECK_OK(sa_process_snapshot(self, records, 2, &total));
  CHECK_GE(total, 4);
  CHECK_NE(records[0].pid, 0xEEEEEEEEEEEEEEEEull);
  CHECK_NE(records[1].pid, 0xEEEEEEEEEEEEEEEEull);
  CHECK_EQ(records[2].pid, 0xEEEEEEEEEEEEEEEEull);
  close(self);
  close(w);
  for (int i = 0; i < 3; i++) {
    CHECK_EQ(reap_within(children[i], 5000), 0);
  }
}

static int named_child(void *arg) {
  const char *name = arg;
  u64 length = strlen(name);
  CHECK_OK(sa_process_set_name(name, length));
  int self;
  REQUIRE_OK(sa_process_self(&self));
  u64 total = 0;
  REQUIRE_OK(sa_process_snapshot(self, records, RECORDS, &total));
  const struct usage_process *me = find((u64)getpid(), total);
  REQUIRE(me);
  u64 shown = length < USAGE_NAME_MAX ? length : USAGE_NAME_MAX;
  CHECK_EQ(me->name_length, shown);
  CHECK_MEM_EQ(me->name, name, shown);
  close(self);
  return 0;
}

TEST(usage_set_name_shows_in_snapshot) {
  CHECK_EQ(test_wait(test_spawn(named_child, "proc-named"), 5000), 0);
  CHECK_EQ(test_wait(test_spawn(named_child,
                                "a-name-well-past-the-thirty-two-byte-record"),
                     5000),
           0);
}

TEST(usage_set_name_bounds) {
  static char name[PROCESS_NAME_MAX + 1];
  memset(name, 'n', sizeof(name));
  CHECK_ERR(sa_process_set_name(name, 0), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_process_set_name(name, PROCESS_NAME_MAX + 1),
            ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_process_set_name((const char *)0xffffff8000000000ull, 4),
            ERROR_INVALID_USER_MEMORY);
  CHECK_OK(sa_process_set_name(name, PROCESS_NAME_MAX));
  CHECK_OK(sa_process_set_name("proc", 4));
}

TEST(usage_set_name_is_not_inherited_backwards) {
  CHECK_OK(sa_process_set_name("proc-parent", 11));
  CHECK_EQ(test_wait(test_spawn(named_child, "proc-child"), 5000), 0);
  int self;
  REQUIRE_OK(sa_process_self(&self));
  u64 total = 0;
  REQUIRE_OK(sa_process_snapshot(self, records, RECORDS, &total));
  const struct usage_process *me = find((u64)getpid(), total);
  REQUIRE(me);
  CHECK_EQ(me->name_length, 11);
  CHECK_MEM_EQ(me->name, "proc-parent", 11);
  close(self);
}

static void exec_cat_named(void *arg) {
  int *ends = arg;
  close(ends[1]);
  if (!stdin_from(ends[0])) {
    return;
  }
  char *argv[] = {"/bin/cat", NULL};
  execv(argv[0], argv);
}

TEST(usage_exec_names_the_process_after_argv0) {
  int ends[2];
  REQUIRE_POSIX(pipe(ends));
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    exec_cat_named(ends);
    _exit(CHILD_EXEC_RETURNED);
  }
  close(ends[0]);
  bool named = false;
  struct usage_process record;
  for (int i = 0; i < 500 && !named; i++) {
    u64 total = 0;
    REQUIRE_OK(sa_process_snapshot(child, &record, 1, &total));
    named = 8 == record.name_length && 0 == memcmp(record.name, "/bin/cat", 8);
    if (!named) {
      msleep(5);
    }
  }
  CHECK_MSG(named, "exec'd child named \"%.*s\"", (int)record.name_length,
            record.name);
  close(ends[1]);
  CHECK_EQ(reap_within(child, 5000), 0);
}

TEST(usage_states_follow_the_child) {
  struct ready ready;
  ready_init(&ready);
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    close(w);
    ready_signal(&ready);
    char byte;
    UNUSED(sa_ipc_recv(r, &byte, 1, NULL, NULL, 0, NULL, TIMEOUT_IPC_FOREVER));
    exit(0);
  }
  close(r);
  REQUIRE(ready_wait(&ready, 5000));
  struct usage_process record;
  u64 total = 0;
  bool waiting = false;
  for (int i = 0; i < 500 && !waiting; i++) {
    CHECK_OK(sa_process_snapshot(child, &record, 1, &total));
    waiting = USAGE_STATE_WAITING == record.state;
    if (!waiting) {
      msleep(5);
    }
  }
  CHECK_MSG(waiting, "child blocked in recv is in state %u",
            (unsigned)record.state);
  close(w);
  bool dead = false;
  for (int i = 0; i < 500 && !dead; i++) {
    CHECK_OK(sa_process_snapshot(child, &record, 1, &total));
    dead = USAGE_STATE_DEAD == record.state;
    if (!dead) {
      msleep(5);
    }
  }
  CHECK(dead);
  CHECK_EQ(reap_within(child, 5000), 0);
  ready_close(&ready);
}

TEST(usage_reaped_cpu_is_folded_into_the_parent) {
  int self;
  REQUIRE_OK(sa_process_self(&self));
  u64 total = 0;
  REQUIRE_OK(sa_process_snapshot(self, records, RECORDS, &total));
  const struct usage_process *me = find((u64)getpid(), total);
  REQUIRE(me);
  u64 before = me->reaped_cpu_us;

  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    burn_cpu_ms(50);
    exit(0);
  }
  struct usage_process record;
  bool dead = false;
  for (int i = 0; i < 1000 && !dead; i++) {
    REQUIRE_OK(sa_process_snapshot(child, &record, 1, &total));
    dead = USAGE_STATE_DEAD == record.state;
    if (!dead) {
      msleep(5);
    }
  }
  REQUIRE(dead);
  CHECK_GT(record.cpu_us, 0);
  REQUIRE_OK(waitod(child, NULL, NULL));
  close(child);
  REQUIRE_OK(sa_process_snapshot(self, records, RECORDS, &total));
  me = find((u64)getpid(), total);
  REQUIRE(me);
  CHECK_GE(me->reaped_cpu_us - before, record.cpu_us);
  close(self);
}

// A child forking and reaping grandchildren as fast as it can while this
// snapshots them: every reap can land on a directory a walk has pinned.
TEST_CASE(usage_snapshot_races_reaping, 30000, 0) {
  u64 rounds = test_scale(200);
  int spawner = -1;
  pid_t pid = fork_handle(&spawner);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    for (u64 i = 0; i < rounds; i++) {
      int grandchild = -1;
      pid_t g = fork_handle(&grandchild);
      if (0 == g) {
        exit(0);
      }
      if (-1 != g) {
        UNUSED(waitod(grandchild, NULL, NULL));
        close(grandchild);
      }
    }
    exit(0);
  }
  int self;
  REQUIRE_OK(sa_process_self(&self));
  u64 snapshots = 0;
  u8 code = 0;
  for (;;) {
    u64 total;
    err_t e = sa_process_snapshot(self, records, RECORDS, &total);
    if (ERROR_SUCCESS != e) {
      CHECK_OK(e);
      break;
    }
    snapshots++;
    if (ERROR_SUCCESS == waitod_nohang(spawner, &code, NULL)) {
      close(spawner);
      spawner = -1;
      break;
    }
  }
  if (-1 != spawner) {
    UNUSED(kill_and_reap(spawner, 5000));
  } else {
    CHECK_EQ(code, 0);
  }
  test_note("%llu snapshots against %llu reaps", (unsigned long long)snapshots,
            (unsigned long long)rounds);
  close(self);
}

#define MANY 20

// Each child waits for `*out_w` to close, then exits.
static void park_children(int *children, pid_t *pids, int *out_w) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  for (int i = 0; i < MANY; i++) {
    int child = -1;
    pid_t pid = fork_handle(&child);
    REQUIRE(-1 != pid);
    if (0 == pid) {
      close(w);
      char byte;
      UNUSED(
          sa_ipc_recv(r, &byte, 1, NULL, NULL, 0, NULL, TIMEOUT_IPC_FOREVER));
      exit(0);
    }
    children[i] = child;
    pids[i] = pid;
  }
  close(r);
  *out_w = w;
}

static void release_children(const int *children, int w) {
  close(w);
  for (int i = 0; i < MANY; i++) {
    CHECK_EQ(reap_within(children[i], 5000), 0);
  }
}

static err_t snapshot_from(int self, struct usage_process *buf, u64 capacity,
                           u64 *total, int allocator) {
  return syscall(SYS_PROCESS_SNAPSHOT, (u64)self, (u64)buf, capacity,
                 (u64)total, (u64)allocator);
}

TEST(usage_snapshot_of_many_children) {
  int children[MANY];
  pid_t pids[MANY];
  int w;
  park_children(children, pids, &w);
  int self;
  REQUIRE_OK(sa_process_self(&self));
  u64 total = 0;
  CHECK_OK(sa_process_snapshot(self, records, RECORDS, &total));
  CHECK_GE(total, MANY + 1);
  for (int i = 0; i < MANY; i++) {
    const struct usage_process *child = find((u64)pids[i], total);
    CHECK_MSG(child, "child %d (pid %d) missing from the snapshot", i, pids[i]);
    if (child) {
      CHECK_EQ(child->parent_pid, (u64)getpid());
      CHECK_GT(child->virtual_pages, 0);
    }
  }
  close(self);
  release_children(children, w);
}

static err_t mint_resident(u64 frames, int *out) {
  return sa_alloc_mint(sa_default_allocator(), ALLOC_TIER_BEST_EFFORT,
                       1ull << 20, frames, out);
}

TEST(usage_snapshot_allocator_checks) {
  int self;
  REQUIRE_OK(sa_process_self(&self));
  u64 total = 0;
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_ERR(snapshot_from(self, NULL, 0, &total, r), ERROR_INVALID_OD);
  CHECK_ERR(snapshot_from(self, NULL, 0, &total, -1), ERROR_INVALID_OD);
  close(r);
  close(w);

  int children[MANY];
  pid_t pids[MANY];
  park_children(children, pids, &w);
  int tight = -1;
  REQUIRE_OK(mint_resident(1, &tight));
  // The records fit in one frame.
  REQUIRE_OK(sa_alloc_reduce(tight, ALLOC_NO_LIMIT, 0));
  CHECK_ERR(snapshot_from(self, records, RECORDS, &total, tight),
            ERROR_NO_MEMORY);
  total = 0;
  CHECK_OK(snapshot_from(self, NULL, 0, &total, tight));
  CHECK_GE(total, MANY + 1);
  int roomy = -1;
  REQUIRE_OK(mint_resident(64, &roomy));
  CHECK_OK(snapshot_from(self, records, RECORDS, &total, roomy));
  CHECK_OK(sa_alloc_reduce(roomy, ALLOC_NO_LIMIT, 0));
  close(tight);
  close(roomy);
  close(self);
  release_children(children, w);
}
