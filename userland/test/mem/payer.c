// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <string.h>
#include <sys/kpoll.h>
#include <sys/thread.h>
#include <sys/wait.h>
#include <tls.h>
#include <unistd.h>

#include "mem.h"

static int payer(void) {
  return mem_mint(ALLOC_TIER_BEST_EFFORT, 64 * MIB, 4096);
}

// Made before the payer closes, so no new struct object can reuse its slot.
static int watcher(void) {
  int kp = -1;
  REQUIRE_OK(sa_kpoll_create(&kp));
  return kp;
}

static void watch(int kp, int od) {
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = od;
  ev.mod = KEVENT_ADD_OD;
  ev.flags = KEVENT_CAN_READ;
  CHECK_OK(kpoll(kp, &ev, 1, NULL, 0));
  CHECK_EQ(ev.mod, KEVENT_KERNEL_RETURN);
}

static void release_payer(int s) {
  REQUIRE_OK(sa_close(s));
}

TEST(payer_closed_under_process_self_handle) {
  int kp = watcher();
  int s = payer();
  int self = -1;
  REQUIRE_OK(syscall(SYS_PROCESS_SELF, (u64)s, (u64)&self, 0, 0, 0));
  release_payer(s);
  watch(kp, self);
  u64 pid = 0;
  CHECK_OK(sa_process_pid(self, &pid));
  close(self);
  close(kp);
}

TEST(payer_closed_under_fork_handle) {
  int kp = watcher();
  int s = payer();
  pid_t pid = -1;
  int child = -1;
  REQUIRE_OK(syscall(SYS_FORK, (u64)&pid, (u64)&child,
                     (u64)sa_default_allocator(), (u64)s, 0));
  if (0 == pid) {
    mem_raw_exit(0);
  }
  u8 code = 0xff;
  REQUIRE_OK(waitod(child, &code, NULL));
  CHECK_EQ(code, 0);
  release_payer(s);
  watch(kp, child);
  close(child);
  close(kp);
}

#define THREAD_STACK (64 * 1024)

static void exit_at_once(void *arg) {
  (void)arg;
  syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
}

TEST(payer_closed_under_thread_handle) {
  int kp = watcher();
  int s = payer();
  void *stack = mem_map(THREAD_STACK);
  u64 *top = (u64 *)((u8 *)stack + THREAD_STACK);
  top[-1] = 0;
  struct thread_start start = {
      .entry = (u64)exit_at_once,
      .arg = 0,
      .stack = (u64)&top[-1],
      .fsbase = (u64)tls_self(),
  };
  int handle = -1;
  u64 tid = 0;
  REQUIRE_OK(syscall(SYS_THREAD_CREATE, (u64)&start,
                     (u64)sa_default_allocator(), (u64)s, (u64)&handle,
                     (u64)&tid));
  REQUIRE_OK(waitod(handle, NULL, NULL));
  release_payer(s);
  watch(kp, handle);
  close(handle);
  close(kp);
  UNUSED(sa_munmap(stack, THREAD_STACK));
}

TEST(payer_closed_under_kpoll) {
  int s = payer();
  int kp = -1;
  REQUIRE_OK(sa_kpoll_create_from(s, &kp));
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  release_payer(s);
  watch(kp, r);
  close(r);
  close(w);
  close(kp);
}

TEST(payer_closed_under_child_allocator) {
  int kp = watcher();
  int s = payer();
  int c = -1;
  REQUIRE_OK(sa_alloc_mint(s, ALLOC_TIER_BEST_EFFORT, 16 * MIB, 1024, &c));
  release_payer(s);
  watch(kp, c);
  void *p = NULL;
  CHECK_OK(sa_mmap_from(c, NULL, PAGE, MEM_RW, MEM_ANON, -1, 0, &p));
  if (p) {
    CHECK_OK(sa_munmap(p, PAGE));
  }
  close(c);
  close(kp);
}

// A channel holds its payer, so this one has to keep working.
TEST(payer_closed_under_channel) {
  int kp = watcher();
  int s = payer();
  int r, w;
  REQUIRE_OK(sa_channel_from(s, &r, &w));
  release_payer(s);
  watch(kp, r);
  const char msg[] = "still paid for";
  CHECK_OK(sa_ipc_send(w, msg, sizeof(msg), NULL, 0, NULL, 0));
  struct kevent ev;
  size_t n = 0;
  memset(&ev, 0, sizeof(ev));
  CHECK_OK(kpoll(kp, &ev, 1, &n, 1000));
  CHECK_EQ(n, 1);
  CHECK_EQ(ev.od, r);
  char buf[32];
  u64 len = 0;
  CHECK_OK(sa_ipc_recv(r, buf, sizeof(buf), &len, NULL, 0, NULL, 0));
  CHECK_EQ(len, sizeof(msg));
  close(r);
  close(w);
  close(kp);
}
