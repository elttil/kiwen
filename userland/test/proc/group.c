// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <signal.h>
#include <sys/usage.h>
#include <unistd.h>

#include "harness.h"
#include "proc.h"

static int park(void *arg) {
  ready_signal(arg);
  for (;;) {
    msleep(50);
  }
  return 0;
}

static int spawn_parked(void) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(park, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  ready_close(&ready);
  return child;
}

TEST(group_signal_reaches_every_member) {
  int group;
  REQUIRE_OK(sa_group_create(&group));
  int children[3];
  for (int i = 0; i < 3; i++) {
    children[i] = spawn_parked();
    CHECK_OK(sa_group_attach(group, children[i]));
  }
  CHECK_OK(sa_signal_send(group, 0));
  CHECK_OK(sa_signal_send(group, SIGKILL));
  for (int i = 0; i < 3; i++) {
    CHECK_EQ(reap_within(children[i], 10000), TASK_KILL_EXIT_CODE);
  }
  CHECK_ERR(sa_signal_send(group, 0), ERROR_TASK_NOT_FOUND);
  close(group);
}

TEST(group_with_no_members_cannot_be_signalled) {
  int group;
  REQUIRE_OK(sa_group_create(&group));
  CHECK_ERR(sa_signal_send(group, SIGTERM), ERROR_TASK_NOT_FOUND);
  CHECK_ERR(sa_signal_send(group, 0), ERROR_TASK_NOT_FOUND);
  close(group);
}

TEST(group_detach_leaves_the_process_unreached) {
  int group;
  REQUIRE_OK(sa_group_create(&group));
  int child = spawn_parked();
  CHECK_OK(sa_group_attach(group, child));
  CHECK_OK(sa_group_detach(child));
  CHECK_OK(sa_group_detach(child));
  CHECK_ERR(sa_signal_send(group, SIGKILL), ERROR_TASK_NOT_FOUND);
  CHECK_OK(sa_signal_send(child, 0));
  CHECK_EQ(kill_and_reap(child, 10000), TASK_KILL_EXIT_CODE);
  close(group);
}

TEST(group_attach_moves_between_groups) {
  int first, second;
  REQUIRE_OK(sa_group_create(&first));
  REQUIRE_OK(sa_group_create(&second));
  int child = spawn_parked();
  CHECK_OK(sa_group_attach(first, child));
  CHECK_OK(sa_group_attach(second, child));
  CHECK_ERR(sa_signal_send(first, 0), ERROR_TASK_NOT_FOUND);
  CHECK_OK(sa_signal_send(second, SIGKILL));
  CHECK_EQ(reap_within(child, 10000), TASK_KILL_EXIT_CODE);
  close(first);
  close(second);
}

TEST(group_rights) {
  int group;
  REQUIRE_OK(sa_group_create(&group));
  int child = spawn_parked();
  int signal_only, grouping_only;
  REQUIRE_OK(sa_process_mint(child, PROCESS_RIGHT_SIGNAL, &signal_only));
  REQUIRE_OK(sa_process_mint(child, PROCESS_RIGHT_GROUPING, &grouping_only));
  CHECK_ERR(sa_group_attach(group, signal_only), ERROR_PERMISSION_DENIED);
  CHECK_ERR(sa_group_attach(group, grouping_only), ERROR_PERMISSION_DENIED);
  CHECK_ERR(sa_signal_send(group, 0), ERROR_TASK_NOT_FOUND);
  CHECK_OK(sa_group_attach(group, child));
  CHECK_ERR(sa_group_detach(signal_only), ERROR_PERMISSION_DENIED);
  CHECK_OK(sa_signal_send(group, 0));
  CHECK_OK(sa_group_detach(grouping_only));
  CHECK_ERR(sa_signal_send(group, 0), ERROR_TASK_NOT_FOUND);
  close(signal_only);
  close(grouping_only);
  CHECK_EQ(kill_and_reap(child, 10000), TASK_KILL_EXIT_CODE);
  close(group);
}

TEST(group_validation) {
  int group;
  REQUIRE_OK(sa_group_create(&group));
  int child = spawn_parked();
  CHECK_ERR(sa_group_attach(child, child), ERROR_NOT_A_GROUP);
  CHECK_ERR(sa_group_attach(group, group), ERROR_NOT_A_PROCESS);
  CHECK_ERR(sa_group_detach(group), ERROR_NOT_A_PROCESS);
  CHECK_ERR(sa_group_attach(group, 4000), ERROR_INVALID_OD);
  CHECK_EQ(kill_and_reap(child, 10000), TASK_KILL_EXIT_CODE);
  close(group);
}

static int exit_at_once(void *arg) {
  (void)arg;
  return CHILD_OK;
}

TEST(group_refuses_an_exited_process) {
  int group;
  REQUIRE_OK(sa_group_create(&group));
  int child = test_spawn(exit_at_once, NULL);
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
  CHECK_ERR(sa_group_attach(group, child), ERROR_TASK_NOT_FOUND);
  CHECK_ERR(sa_signal_send(group, 0), ERROR_TASK_NOT_FOUND);
  CHECK_EQ(reap_within(child, 5000), CHILD_OK);
  close(group);
}

static int join_and_exit(void *arg) {
  int group = *(int *)arg;
  CHECK_OK(sa_group_attach(group, OD_SELF));
  return CHILD_OK;
}

TEST(group_members_leave_when_they_exit) {
  int group;
  REQUIRE_OK(sa_group_create(&group));
  for (u64 i = 0; i < test_scale(64); i++) {
    CHECK_EQ(test_wait(test_spawn(join_and_exit, &group), 10000), CHILD_OK);
  }
  CHECK_ERR(sa_signal_send(group, 0), ERROR_TASK_NOT_FOUND);
  close(group);
}

static int self_without_a_group(void *arg) {
  (void)arg;
  int od;
  CHECK_ERR(sa_group_self(&od), ERROR_NO_GROUP);
  return CHILD_OK;
}

TEST(group_self_without_a_group) {
  CHECK_EQ(test_wait(test_spawn(self_without_a_group, NULL), 10000), CHILD_OK);
}

struct tree {
  int group;
  // A channel end the child, and anything it forks, holds until it dies.
  int channel;
  struct ready ready;
};

static int join_and_fork(void *arg) {
  struct tree *t = arg;
  REQUIRE_OK(sa_group_attach(t->group, OD_SELF));
  int self;
  REQUIRE_OK(sa_group_self(&self));
  CHECK_OK(sa_signal_send(self, 0));
  close(self);
  pid_t pid = fork();
  REQUIRE(-1 != pid);
  if (0 == pid) {
    for (;;) {
      msleep(50);
    }
  }
  ready_signal(&t->ready);
  for (;;) {
    msleep(50);
  }
  return 0;
}

static bool closed_within(int reader, u64 timeout_ms) {
  u64 deadline = test_now_ns() + timeout_ms * 1000000;
  while (test_now_ns() < deadline) {
    char byte;
    u64 len = 0;
    err_t e = sa_ipc_recv(reader, &byte, 1, &len, NULL, 0, NULL, 100);
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      return true;
    }
  }
  return false;
}

TEST(group_is_inherited_across_fork) {
  struct tree t;
  int reader;
  REQUIRE_OK(sa_group_create(&t.group));
  REQUIRE_OK(sa_channel(&reader, &t.channel));
  ready_init(&t.ready);
  int child = test_spawn(join_and_fork, &t);
  REQUIRE(ready_wait(&t.ready, 10000));
  close(t.channel);
  CHECK_OK(sa_signal_send(t.group, SIGKILL));
  CHECK_EQ(reap_within(child, 10000), TASK_KILL_EXIT_CODE);
  CHECK(closed_within(reader, 10000));
  ready_close(&t.ready);
  close(reader);
  close(t.group);
}

#define FORK_LOOP_LIVE_MAX 4

// Forks until killed, keeping at most FORK_LOOP_LIVE_MAX children: more
// grows the kernel heap past what the leak check allows.
static int fork_forever(void *arg) {
  struct tree *t = arg;
  REQUIRE_OK(sa_group_attach(t->group, OD_SELF));
  ready_signal(&t->ready);
  int live[FORK_LOOP_LIVE_MAX];
  int count = 0;
  int oldest = 0;
  for (;;) {
    if (FORK_LOOP_LIVE_MAX == count) {
      UNUSED(kill_and_reap(live[oldest], 10000));
      count--;
    }
    int process;
    pid_t pid = fork_handle(&process);
    if (0 == pid) {
      for (;;) {
        msleep(50);
      }
    }
    if (-1 == pid) {
      msleep(1);
      continue;
    }
    live[oldest] = process;
    oldest = (oldest + 1) % FORK_LOOP_LIVE_MAX;
    count++;
  }
  return 0;
}

TEST(group_kill_during_a_fork_loop_leaves_no_survivor) {
  for (u64 round = 0; round < test_scale(8); round++) {
    struct tree t;
    int reader;
    REQUIRE_OK(sa_group_create(&t.group));
    REQUIRE_OK(sa_channel(&reader, &t.channel));
    ready_init(&t.ready);
    int child = test_spawn(fork_forever, &t);
    REQUIRE(ready_wait(&t.ready, 10000));
    close(t.channel);
    msleep(20 + round * 5);
    CHECK_OK(sa_signal_send(t.group, SIGKILL));
    CHECK_EQ(reap_within(child, 10000), TASK_KILL_EXIT_CODE);
    REQUIRE(closed_within(reader, 5000));
    ready_close(&t.ready);
    close(reader);
    close(t.group);
  }
}

static int kill_own_group(void *arg) {
  struct tree *t = arg;
  REQUIRE_OK(sa_group_attach(t->group, OD_SELF));
  ready_signal(&t->ready);
  char byte;
  UNUSED(sa_ipc_recv(t->channel, &byte, 1, NULL, NULL, 0, NULL,
                     TIMEOUT_IPC_FOREVER));
  kill(0, SIGKILL);
  return CHILD_DEFERRED;
}

TEST(group_kill_zero_reaches_the_callers_group) {
  struct tree t;
  int go;
  REQUIRE_OK(sa_group_create(&t.group));
  REQUIRE_OK(sa_channel(&t.channel, &go));
  ready_init(&t.ready);
  int sibling = spawn_parked();
  CHECK_OK(sa_group_attach(t.group, sibling));
  int child = test_spawn(kill_own_group, &t);
  REQUIRE(ready_wait(&t.ready, 10000));
  char byte = 1;
  REQUIRE_OK(sa_ipc_send(go, &byte, 1, NULL, 0, NULL, 10000));
  CHECK_EQ(reap_within(child, 10000), TASK_KILL_EXIT_CODE);
  CHECK_EQ(reap_within(sibling, 10000), TASK_KILL_EXIT_CODE);
  ready_close(&t.ready);
  close(t.channel);
  close(go);
  close(t.group);
}

static int leave_with_setsid(void *arg) {
  struct tree *t = arg;
  REQUIRE_OK(sa_group_attach(t->group, OD_SELF));
  CHECK_EQ(setsid(), getpid());
  int od;
  CHECK_ERR(sa_group_self(&od), ERROR_NO_GROUP);
  CHECK_EQ(kill(0, 0), 0);
  CHECK_EQ(setpgid(0, 0), 0);
  ready_signal(&t->ready);
  for (;;) {
    msleep(50);
  }
  return 0;
}

TEST(group_setsid_leaves_the_group) {
  struct tree t;
  REQUIRE_OK(sa_group_create(&t.group));
  ready_init(&t.ready);
  int child = test_spawn(leave_with_setsid, &t);
  REQUIRE(ready_wait(&t.ready, 10000));
  CHECK_ERR(sa_signal_send(t.group, SIGKILL), ERROR_TASK_NOT_FOUND);
  CHECK_EQ(kill_and_reap(child, 10000), TASK_KILL_EXIT_CODE);
  ready_close(&t.ready);
  close(t.group);
}

TEST(group_setpgid_on_a_child_takes_it_out) {
  int group;
  REQUIRE_OK(sa_group_create(&group));
  int child = spawn_parked();
  CHECK_OK(sa_group_attach(group, child));
  u64 pid = 0;
  REQUIRE_OK(sa_process_pid(child, &pid));
  errno = 0;
  CHECK_EQ(setpgid((pid_t)pid, getpid()), -1);
  CHECK_EQ(errno, EPERM);
  CHECK_OK(sa_signal_send(group, 0));
  CHECK_EQ(setpgid((pid_t)pid, (pid_t)pid), 0);
  CHECK_ERR(sa_signal_send(group, 0), ERROR_TASK_NOT_FOUND);
  CHECK_EQ(kill_and_reap(child, 10000), TASK_KILL_EXIT_CODE);
  close(group);
}
