// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/ipc_control.h>
#include <sys/mman.h>
#include <syscall.h>
#include <time.h>
#include <unistd.h>

#include "ipc_test.h"

static bool od_open(int od) {
  int copy;
  if (ERROR_SUCCESS != sa_dup(od, 0, &copy)) {
    return false;
  }
  close(copy);
  return true;
}

TEST(od_lowest_free_rule) {
  int r, w, a, b, c;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_dup(r, 0, &a));
  REQUIRE_OK(sa_dup(r, 0, &b));
  CHECK_LT(a, b);
  for (int i = 0; i < a; i++) {
    CHECK_MSG(od_open(i), "od %d is free but dup gave %d", i, a);
  }
  close(a);
  REQUIRE_OK(sa_dup(r, 0, &c));
  CHECK_EQ(c, a);
  close(c);
  int r2, w2;
  REQUIRE_OK(sa_channel(&r2, &w2));
  CHECK_EQ(r2, a);
  close(r2);
  close(w2);
  close(b);
  close(r);
  close(w);
}

TEST(od_dup_from_offset) {
  int r, w, low, a, b, c;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_dup(r, 0, &low));
  close(low);
  const int base = 300;
  for (int i = base; i < base + 4; i++) {
    REQUIRE(!od_open(i));
  }
  REQUIRE_OK(sa_dup(r, base, &a));
  CHECK_EQ(a, base);
  REQUIRE_OK(sa_dup(r, base, &b));
  CHECK_EQ(b, base + 1);
  REQUIRE_OK(sa_dup(r, low, &c));
  CHECK_EQ(c, low);
  close(c);
  close(a);
  REQUIRE_OK(sa_dup(r, base, &c));
  CHECK_EQ(c, base);
  close(c);
  close(b);
  CHECK_ERR(sa_dup(r, -1, &c), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_dup(r, INT_MAX, &c), ERROR_INVALID_ARGUMENT);
  REQUIRE_OK(sa_dup(r, 0, &c));
  CHECK_EQ(c, low);
  close(c);
  close(r);
  close(w);
}

TEST(od_fcntl_dupfd) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int a = fcntl(w, F_DUPFD, 200);
  CHECK_GE(a, 200);
  CHECK_OK(sa_ipc_send(a, "x", 1, NULL, 0, NULL, 0));
  CHECK(probe_recv(r, ERROR_SUCCESS));
  CHECK_EQ(fcntl(w, F_DUPFD, -1), -1);
  CHECK_EQ(errno, EINVAL);
  CHECK_EQ(fcntl(-5, F_DUPFD, 0), -1);
  CHECK_EQ(errno, EBADF);
  close(a);
  close(r);
  close(w);
}

TEST(od_dup2_onto_itself) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_OK(sa_dup2(w, w));
  CHECK_OK(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0));
  CHECK_OK(sa_close(w));
  CHECK_ERR(sa_close(w), ERROR_INVALID_OD);
  CHECK(probe_recv(r, ERROR_SUCCESS));
  CHECK(probe_recv(r, ERROR_IPC_CHANNEL_CLOSED));
  close(r);
}

TEST(od_dup2_closed_od_onto_itself_fails) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  close(r);
  CHECK_ERR(sa_dup2(r, r), ERROR_INVALID_OD);
  CHECK(!od_open(r));
  close(w);
}

TEST(od_dup2_replaces_open_od) {
  int ra, wa, rb, wb;
  REQUIRE_OK(sa_channel(&ra, &wa));
  REQUIRE_OK(sa_channel(&rb, &wb));
  CHECK_OK(sa_dup2(wa, wb));
  CHECK(probe_recv(rb, ERROR_IPC_CHANNEL_CLOSED));
  CHECK_OK(sa_ipc_send(wb, "a", 1, NULL, 0, NULL, 0));
  CHECK(probe_recv(ra, ERROR_SUCCESS));
  close(wa);
  CHECK(probe_recv(ra, ERROR_READ_WOULD_BLOCK));
  close(wb);
  CHECK(probe_recv(ra, ERROR_IPC_CHANNEL_CLOSED));
  close(ra);
  close(rb);
}

TEST(od_dup2_refusal_closes_nothing) {
  int r, w, closed_r, closed_w;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_channel(&closed_r, &closed_w));
  close(closed_r);
  close(closed_w);
  const int bad_new[] = {-1, INT_MIN, INT_MAX, TASK_OD_LIMIT};
  for (u64 i = 0; i < sizeof(bad_new) / sizeof(bad_new[0]); i++) {
    CHECK_ERR(sa_dup2(w, bad_new[i]), ERROR_INVALID_OD);
  }
  CHECK_ERR(sa_dup2(closed_r, w), ERROR_INVALID_OD);
  CHECK_ERR(sa_dup2(-1, w), ERROR_INVALID_OD);
  CHECK(od_open(w));
  CHECK(probe_recv(r, ERROR_READ_WOULD_BLOCK));
  close(r);
  close(w);
}

TEST(od_dup2_to_highest_od) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  const int top = TASK_OD_LIMIT - 1;
  REQUIRE_OK(sa_dup2(w, top));
  CHECK_OK(sa_ipc_send(top, "t", 1, NULL, 0, NULL, 0));
  CHECK(probe_recv(r, ERROR_SUCCESS));
  int low;
  CHECK_OK(sa_dup(w, 0, &low));
  CHECK_LT(low, 1000);
  close(low);
  CHECK_OK(sa_close(top));
  close(w);
  CHECK(probe_recv(r, ERROR_IPC_CHANNEL_CLOSED));
  close(r);
}

TEST(od_recv_ods_with_highest_od_open) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_dup2(w, TASK_OD_LIMIT - 1));
  REQUIRE_OK(sa_ipc_send(w, "x", 1, &w, 1, NULL, 0));
  int got = -1;
  u64 count = 0;
  char c;
  CHECK_OK(sa_ipc_recv(r, &c, 1, NULL, &got, 1, &count, 0));
  if (1 == count) {
    close(got);
  }
  close(TASK_OD_LIMIT - 1);
  close(r);
  close(w);
}

TEST(od_close_twice_and_bogus_numbers) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_OK(sa_close(r));
  CHECK_ERR(sa_close(r), ERROR_INVALID_OD);
  const int bad[] = {-1, INT_MIN, INT_MAX, TASK_OD_LIMIT, TASK_OD_LIMIT - 1};
  for (u64 i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    CHECK_ERR(sa_close(bad[i]), ERROR_INVALID_OD);
  }
  CHECK_ERR(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0), ERROR_IPC_CHANNEL_CLOSED);
  CHECK_OK(sa_close(w));
}

TEST(od_register_upper_bits_name_no_od) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_ERR((err_t)syscall(SYS_CLOSE, ((u64)1 << 32) | (u32)r, 0, 0, 0, 0),
            ERROR_INVALID_OD);
  u64 sent = 0;
  struct timespec timeout = {0};
  CHECK_ERR((err_t)syscall_long(SYS_IPC_SEND, ((u64)1 << 32) | (u32)w,
                                (u64) "x", 1, 0, 0, (u64)&sent, (u64)&timeout,
                                0, 0, 0),
            ERROR_INVALID_OD);
  CHECK(probe_recv(r, ERROR_READ_WOULD_BLOCK));
  CHECK_OK(sa_close(r));
  CHECK_OK(sa_close(w));
}

TEST_CASE(od_table_fills_cleanly_and_recovers, 180000, TEST_SERIAL) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  // Grows the table once rather than by a step per dup.
  REQUIRE_OK(sa_dup2(w, TASK_OD_LIMIT - 1));
  u64 n = 0;
  int od = -1, last = -1;
  err_t e;
  while (ERROR_SUCCESS == (e = sa_dup(w, 0, &od))) {
    last = od;
    if (++n > TASK_OD_LIMIT) {
      break;
    }
  }
  CHECK_ERR(e, ERROR_NO_MEMORY);
  CHECK_GT(n, TASK_OD_LIMIT - 1000);
  test_note("%llu dups before the table filled", (unsigned long long)n);

  int a, b;
  CHECK_ERR(sa_channel(&a, &b), ERROR_NO_MEMORY);
  CHECK_ERR(sa_kpoll_create(&a), ERROR_NO_MEMORY);
  REQUIRE_OK(sa_ipc_send(w, "x", 1, &w, 1, NULL, 0));
  char c;
  int got;
  CHECK_ERR(sa_ipc_recv(r, &c, 1, NULL, &got, 1, NULL, 0), ERROR_NO_MEMORY);
  u64 count = 0;
  CHECK_OK(sa_ipc_recv(r, &c, 1, NULL, NULL, 0, &count, 0));
  CHECK_EQ(count, 1);

  CHECK_OK(sa_close(last));
  CHECK_OK(sa_dup(w, 0, &od));
  CHECK_EQ(od, last);
  for (int i = 0; i < 16; i++) {
    CHECK_OK(sa_close(last - i));
  }
  CHECK_OK(sa_channel(&a, &b));
  CHECK_OK(sa_ipc_send(b, "y", 1, NULL, 0, NULL, 0));
  CHECK(probe_recv(a, ERROR_SUCCESS));
}

struct strip {
  int keep_w;
  int go_r;
  int drop_w;
};

static int strip_child(void *arg) {
  struct strip *s = arg;
  int keep[] = {s->keep_w, s->go_r, TEST_REPORT_OD, s->keep_w, -5, INT_MAX};
  if (ERROR_SUCCESS !=
      sa_close_all_except(keep, sizeof(keep) / sizeof(keep[0]))) {
    return 1;
  }
  if (od_open(s->drop_w) || od_open(1) || od_open(0)) {
    return 2;
  }
  if (ERROR_SUCCESS != sa_ipc_send(s->keep_w, "k", 1, NULL, 0, NULL, 0)) {
    return 3;
  }
  char c;
  return ERROR_SUCCESS ==
                 sa_ipc_recv(s->go_r, &c, 1, NULL, NULL, 0, NULL, 10000)
             ? 0
             : 4;
}

TEST(od_close_all_except_keeps_only_those_named) {
  int keep_r, go_w, drop_r;
  struct strip s;
  REQUIRE_OK(sa_channel(&keep_r, &s.keep_w));
  REQUIRE_OK(sa_channel(&s.go_r, &go_w));
  REQUIRE_OK(sa_channel(&drop_r, &s.drop_w));
  int child = test_spawn(strip_child, &s);
  char c;
  CHECK_OK(sa_ipc_recv(keep_r, &c, 1, NULL, NULL, 0, NULL, 5000));
  close(s.drop_w);
  CHECK(probe_recv(drop_r, ERROR_IPC_CHANNEL_CLOSED));
  CHECK_OK(sa_ipc_send(go_w, "g", 1, NULL, 0, NULL, 0));
  CHECK_EQ(test_wait(child, 5000), 0);
  close(keep_r);
  close(s.keep_w);
  close(s.go_r);
  close(go_w);
  close(drop_r);
}

TEST(od_close_all_except_bad_keep_closes_nothing) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  u8 *mapped = half_mapped_pages();
  CHECK_ERR(sa_close_all_except((const int *)0xffff800000000000ull, 1),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(sa_close_all_except((const int *)(mapped + PAGE), 1),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(sa_close_all_except(&r, (u64)1 << 62), ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(sa_close_all_except(NULL, 1), ERROR_INVALID_USER_MEMORY);
  CHECK(od_open(r));
  CHECK(od_open(w));
  CHECK(od_open(TEST_REPORT_OD));
  CHECK_OK(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0));
  CHECK(probe_recv(r, ERROR_SUCCESS));
  UNUSED(sa_munmap(mapped, PAGE));
  close(r);
  close(w);
}

struct inherit {
  int r;
  int w;
};

static int inherited_user(void *arg) {
  struct inherit *in = arg;
  if (0 != ipc_control(in->r, IPC_CONTROL_SETFL, O_NONBLOCK)) {
    return 1;
  }
  close(in->r);
  return ERROR_SUCCESS == sa_ipc_send(in->w, "child", 6, NULL, 0, NULL, 0) ? 0
                                                                           : 2;
}

TEST(od_fork_inherits_the_same_objects) {
  struct inherit in;
  REQUIRE_OK(sa_channel(&in.r, &in.w));
  int child = test_spawn(inherited_user, &in);
  CHECK_EQ(test_wait(child, 5000), 0);
  char buf[8];
  CHECK_OK(sa_ipc_recv(in.r, buf, sizeof(buf), NULL, NULL, 0, NULL, 0));
  CHECK_STR_EQ(buf, "child");
  CHECK_EQ(ipc_control(in.r, IPC_CONTROL_GETFL, 0), O_NONBLOCK);
  CHECK(probe_recv(in.r, ERROR_READ_WOULD_BLOCK));
  close(in.w);
  CHECK(probe_recv(in.r, ERROR_IPC_CHANNEL_CLOSED));
  close(in.r);
}

// Sends {a_w, b_w} and receives them with room for `capacity`: an installed
// writer still reaches its reader, one past capacity is closed.
static void pass_round(u64 capacity) {
  int data_r, data_w, a_r, a_w, b_r, b_w;
  REQUIRE_OK(sa_channel(&data_r, &data_w));
  REQUIRE_OK(sa_channel(&a_r, &a_w));
  REQUIRE_OK(sa_channel(&b_r, &b_w));
  const char payload[] = "two ods";
  int attach[2] = {a_w, b_w};
  REQUIRE_OK(sa_ipc_send(data_w, payload, sizeof(payload), attach, 2, NULL, 0));
  close(a_w);
  close(b_w);
  char buf[32] = {0};
  u64 len = 0, count = 0;
  int got[IPC_MAX_ODS];
  REQUIRE_OK(
      sa_ipc_recv(data_r, buf, sizeof(buf), &len, got, capacity, &count, 0));
  CHECK_EQ(count, 2);
  CHECK_EQ(len, sizeof(payload));
  CHECK_STR_EQ(buf, payload);
  u64 installed = count < capacity ? count : capacity;
  int readers[2] = {a_r, b_r};
  for (u64 i = 0; i < 2; i++) {
    if (i < installed) {
      CHECK_OK(sa_ipc_send(got[i], &i, sizeof(i), NULL, 0, NULL, 0));
      CHECK_MSG(probe_recv(readers[i], ERROR_SUCCESS),
                "capacity %llu: installed od %llu",
                (unsigned long long)capacity, (unsigned long long)i);
      close(got[i]);
    } else {
      CHECK_MSG(probe_recv(readers[i], ERROR_IPC_CHANNEL_CLOSED),
                "capacity %llu: od %llu past capacity",
                (unsigned long long)capacity, (unsigned long long)i);
    }
  }
  close(a_r);
  close(b_r);
  close(data_r);
  close(data_w);
}

TEST(pass_ods_up_to_capacity) {
  pass_round(2);
  pass_round(1);
  pass_round(0);
  pass_round(IPC_MAX_ODS + 100);
}

TEST(pass_max_ods) {
  int r, w, r2, w2;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_channel(&r2, &w2));
  int attach[IPC_MAX_ODS + 1];
  for (int i = 0; i < IPC_MAX_ODS + 1; i++) {
    attach[i] = w2;
  }
  CHECK_ERR(sa_ipc_send(w, "x", 1, attach, IPC_MAX_ODS + 1, NULL, 0),
            ERROR_IPC_MESSAGE_TOO_LARGE);
  CHECK(probe_recv(r, ERROR_READ_WOULD_BLOCK));
  REQUIRE_OK(sa_ipc_send(w, "x", 1, attach, IPC_MAX_ODS, NULL, 0));
  close(w2);
  int got[IPC_MAX_ODS];
  u64 count = 0;
  char c;
  REQUIRE_OK(sa_ipc_recv(r, &c, 1, NULL, got, IPC_MAX_ODS, &count, 0));
  REQUIRE_EQ(count, IPC_MAX_ODS);
  for (int i = 0; i < IPC_MAX_ODS; i++) {
    for (int j = 0; j < i; j++) {
      CHECK_NE(got[i], got[j]);
    }
    CHECK_OK(sa_ipc_send(got[i], &i, sizeof(i), NULL, 0, NULL, 0));
  }
  CHECK_EQ(drain_queue(r2), IPC_MAX_ODS);
  for (int i = 0; i < IPC_MAX_ODS; i++) {
    CHECK_OK(sa_close(got[i]));
  }
  CHECK(probe_recv(r2, ERROR_IPC_CHANNEL_CLOSED));
  close(r);
  close(w);
  close(r2);
}

TEST(pass_then_close_keeps_object_alive) {
  int r, w, r2, w2;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_channel(&r2, &w2));
  REQUIRE_OK(sa_ipc_send(w, "x", 1, &w2, 1, NULL, 0));
  close(w2);
  CHECK(probe_recv(r2, ERROR_READ_WOULD_BLOCK));
  int got = -1;
  char c;
  REQUIRE_OK(sa_ipc_recv(r, &c, 1, NULL, &got, 1, NULL, 0));
  CHECK_OK(sa_ipc_send(got, "y", 1, NULL, 0, NULL, 0));
  CHECK(probe_recv(r2, ERROR_SUCCESS));
  close(got);
  CHECK(probe_recv(r2, ERROR_IPC_CHANNEL_CLOSED));
  close(r);
  close(w);
  close(r2);
}

TEST(pass_invalid_od_fails_whole_send) {
  int r, w, r2, w2, gone_r, gone_w;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_channel(&r2, &w2));
  REQUIRE_OK(sa_channel(&gone_r, &gone_w));
  close(gone_r);
  close(gone_w);
  int attach[3] = {w2, gone_r, w2};
  CHECK_ERR(sa_ipc_send(w, "x", 1, attach, 3, NULL, 0), ERROR_INVALID_OD);
  int negative[1] = {-1};
  CHECK_ERR(sa_ipc_send(w, "x", 1, negative, 1, NULL, 0), ERROR_INVALID_OD);
  CHECK(probe_recv(r, ERROR_READ_WOULD_BLOCK));
  close(w2);
  CHECK(probe_recv(r2, ERROR_IPC_CHANNEL_CLOSED));
  close(r);
  close(w);
  close(r2);
}

TEST(pass_ods_released_when_their_reader_closes) {
  int r, w, r2, w2;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_channel(&r2, &w2));
  REQUIRE_OK(sa_ipc_send(w, "x", 1, &w2, 1, NULL, 0));
  close(w2);
  close(r);
  CHECK_MSG(probe_recv(r2, ERROR_IPC_CHANNEL_CLOSED),
            "an od queued to a closed reader still holds its object");
  close(w);
  CHECK(probe_recv(r2, ERROR_IPC_CHANNEL_CLOSED));
  close(r2);
}

struct passer {
  int r;
  int w;
  int inherited;
};

static int use_passed_writer(void *arg) {
  struct passer *p = arg;
  close(p->w);
  int got = -1;
  u64 count = 0;
  char c;
  if (ERROR_SUCCESS != sa_ipc_recv(p->r, &c, 1, NULL, &got, 1, &count, 5000) ||
      1 != count) {
    return 1;
  }
  return ERROR_SUCCESS == sa_ipc_send(got, "hi", 3, NULL, 0, NULL, 0) ? 0 : 2;
}

TEST(pass_ods_across_processes) {
  struct passer p;
  REQUIRE_OK(sa_channel(&p.r, &p.w));
  int child = test_spawn(use_passed_writer, &p);
  int r2, w2;
  REQUIRE_OK(sa_channel(&r2, &w2));
  REQUIRE_OK(sa_ipc_send(p.w, "x", 1, &w2, 1, NULL, 0));
  close(w2);
  char buf[4];
  CHECK_OK(sa_ipc_recv(r2, buf, sizeof(buf), NULL, NULL, 0, NULL, 5000));
  CHECK_STR_EQ(buf, "hi");
  CHECK_EQ(test_wait(child, 5000), 0);
  CHECK(probe_recv(r2, ERROR_IPC_CHANNEL_CLOSED));
  close(r2);
  close(p.r);
  close(p.w);
}

static int use_passed_kpoll(void *arg) {
  struct passer *p = arg;
  close(p->w);
  int kp = -1;
  u64 count = 0;
  char c;
  if (ERROR_SUCCESS != sa_ipc_recv(p->r, &c, 1, NULL, &kp, 1, &count, 5000) ||
      1 != count) {
    return 1;
  }
  int cr, cw;
  if (ERROR_SUCCESS != sa_channel(&cr, &cw)) {
    return 2;
  }
  struct kevent ev = kev(cr, KEVENT_ADD_OD, KEVENT_CAN_READ, 5);
  if (ERROR_SUCCESS != kpoll(kp, &ev, 1, NULL, 0)) {
    return 3;
  }
  if (ERROR_SUCCESS != sa_ipc_send(cw, "x", 1, NULL, 0, NULL, 0)) {
    return 4;
  }
  struct kevent out[4];
  if (1 != kpoll_wait(kp, out, 4, 2000) || cr != out[0].od ||
      5 != out[0].identifier || !(out[0].flags & KEVENT_CAN_READ)) {
    return 5;
  }
  return 0;
}

TEST(pass_kpoll_od) {
  struct passer p;
  REQUIRE_OK(sa_channel(&p.r, &p.w));
  int child = test_spawn(use_passed_kpoll, &p);
  int kp;
  REQUIRE_OK(sa_kpoll_create(&kp));
  REQUIRE_OK(sa_ipc_send(p.w, "k", 1, &kp, 1, NULL, 0));
  close(kp);
  CHECK_EQ(test_wait(child, 10000), 0);
  close(p.r);
  close(p.w);
}

static int block_forever(void *arg) {
  struct passer *p = arg;
  char c;
  UNUSED(sa_ipc_recv(p->r, &c, 1, NULL, NULL, 0, NULL, TIMEOUT_IPC_FOREVER));
  return 0;
}

static int kill_passed_process(void *arg) {
  struct passer *p = arg;
  close(p->w);
  close(p->inherited);
  int victim = -1;
  u64 count = 0;
  char c;
  if (ERROR_SUCCESS !=
          sa_ipc_recv(p->r, &c, 1, NULL, &victim, 1, &count, 5000) ||
      1 != count) {
    return 1;
  }
  return ERROR_SUCCESS == sa_process_kill(victim) ? 0 : 2;
}

TEST(pass_process_od) {
  struct passer idle, ctl;
  REQUIRE_OK(sa_channel(&idle.r, &idle.w));
  int victim = test_spawn(block_forever, &idle);
  REQUIRE_OK(sa_channel(&ctl.r, &ctl.w));
  ctl.inherited = victim;
  int killer = test_spawn(kill_passed_process, &ctl);
  REQUIRE_OK(sa_ipc_send(ctl.w, "p", 1, &victim, 1, NULL, 0));
  CHECK_EQ(test_wait(killer, 5000), 0);
  CHECK_EQ(test_wait(victim, 5000), 137);
  close(idle.r);
  close(idle.w);
  close(ctl.r);
  close(ctl.w);
}

TEST(pass_channel_end_over_itself) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_ipc_send(w, "w", 1, &w, 1, NULL, 0));
  int got_w = -1;
  char c;
  REQUIRE_OK(sa_ipc_recv(r, &c, 1, NULL, &got_w, 1, NULL, 0));
  CHECK_OK(sa_ipc_send(got_w, "again", 6, NULL, 0, NULL, 0));
  char buf[8];
  CHECK_OK(sa_ipc_recv(r, buf, sizeof(buf), NULL, NULL, 0, NULL, 0));
  CHECK_STR_EQ(buf, "again");

  CHECK_EQ(sa_ipc_send(w, "r", 1, &r, 1, NULL, 0), ERROR_IPC_WOULD_CYCLE);
  CHECK(probe_recv(r, ERROR_READ_WOULD_BLOCK));
  close(got_w);
  close(w);
  CHECK(probe_recv(r, ERROR_IPC_CHANNEL_CLOSED));
  close(r);
}

TEST(reader_holding_a_reader_is_refused) {
  int r1, w1, r2, w2, r3, w3;
  REQUIRE_OK(sa_channel(&r1, &w1));
  REQUIRE_OK(sa_channel(&r2, &w2));
  REQUIRE_OK(sa_channel(&r3, &w3));
  REQUIRE_OK(sa_ipc_send(w1, "2", 1, &r2, 1, NULL, 0));
  REQUIRE_OK(sa_ipc_send(w2, "3", 1, &r3, 1, NULL, 0));
  CHECK_EQ(sa_ipc_send(w3, "1", 1, &r1, 1, NULL, 0), ERROR_IPC_WOULD_CYCLE);
  CHECK_OK(sa_ipc_send(w3, "w", 1, &w1, 1, NULL, 0));

  int got = -1;
  char c;
  REQUIRE_OK(sa_ipc_recv(r1, &c, 1, NULL, &got, 1, NULL, 0));
  CHECK_OK(sa_ipc_send(w3, "1", 1, &r1, 1, NULL, 0));
  close(got);
  close(r1);
  close(w1);
  close(r2);
  close(w2);
  close(r3);
  close(w3);
}

TEST_CASE(pass_self_referencing_message_is_freed, 0,
          TEST_NO_STRESS | TEST_SERIAL) {
  if (-1 == live_objects()) {
    test_skip("no system-info od");
  }
  enum { ROUNDS = 50 };
  int64_t before = live_objects();
  for (int i = 0; i < ROUNDS; i++) {
    int r, w;
    REQUIRE_OK(sa_channel(&r, &w));
    REQUIRE_OK(sa_ipc_send(w, "w", 1, &w, 1, NULL, 0));
    close(r);
    close(w);
  }
  for (int i = 0; i < ROUNDS; i++) {
    int r, w;
    REQUIRE_OK(sa_channel(&r, &w));
    CHECK_EQ(sa_ipc_send(w, "r", 1, &r, 1, NULL, 0), ERROR_IPC_WOULD_CYCLE);
    close(w);
    close(r);
  }
  msleep(50);
  int64_t grown = live_objects() - before;
  CHECK_MSG(grown < ROUNDS / 2,
            "%lld objects outlived %d channels closed with themselves queued",
            (long long)grown, 2 * ROUNDS);
}

TEST(call_reply_writer_is_first_od) {
  int r, w, r2, w2;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_channel(&r2, &w2));
  int reply = -1;
  REQUIRE_OK(sa_ipc_call(w, "q", 1, &w2, 1, &reply, 0));
  close(w2);
  int got[2] = {-1, -1};
  u64 count = 0;
  char c;
  REQUIRE_OK(sa_ipc_recv(r, &c, 1, NULL, got, 2, &count, 0));
  REQUIRE_EQ(count, 2);
  CHECK_OK(sa_ipc_send(got[0], "a", 1, NULL, 0, NULL, 0));
  CHECK_OK(sa_ipc_send(got[1], "b", 1, NULL, 0, NULL, 0));
  CHECK_OK(sa_ipc_recv(reply, &c, 1, NULL, NULL, 0, NULL, 0));
  CHECK_EQ(c, 'a');
  CHECK_OK(sa_ipc_recv(r2, &c, 1, NULL, NULL, 0, NULL, 0));
  CHECK_EQ(c, 'b');
  close(got[0]);
  close(got[1]);
  CHECK(probe_recv(reply, ERROR_IPC_CHANNEL_CLOSED));
  CHECK(probe_recv(r2, ERROR_IPC_CHANNEL_CLOSED));
  close(reply);
  close(r);
  close(w);
  close(r2);
}

TEST(call_failure_leaves_no_od_open) {
  int r, w, lo_r, lo_w;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_channel(&lo_r, &lo_w));
  close(lo_r);
  close(lo_w);
  int reply = -1;
  int many[IPC_MAX_ODS];
  for (int i = 0; i < IPC_MAX_ODS; i++) {
    many[i] = w;
  }
  CHECK_ERR(sa_ipc_call(w, "x", 1, many, IPC_MAX_ODS, &reply, 0),
            ERROR_IPC_MESSAGE_TOO_LARGE);
  CHECK_ERR(sa_ipc_call(lo_r, "x", 1, NULL, 0, &reply, 0), ERROR_INVALID_OD);
  CHECK(!od_open(lo_r));
  close(r);
  CHECK_ERR(sa_ipc_call(w, "x", 1, NULL, 0, &reply, 0),
            ERROR_IPC_CHANNEL_CLOSED);
  CHECK_EQ(reply, -1);
  int r3, w3;
  REQUIRE_OK(sa_channel(&r3, &w3));
  CHECK_EQ(r3, lo_r < r ? lo_r : r);
  close(r3);
  close(w3);
  close(w);
}

TEST(call_max_ods) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int extra[IPC_MAX_ODS - 1];
  for (int i = 0; i < IPC_MAX_ODS - 1; i++) {
    extra[i] = w;
  }
  int reply = -1;
  REQUIRE_OK(sa_ipc_call(w, "x", 1, extra, IPC_MAX_ODS - 1, &reply, 0));
  int got[IPC_MAX_ODS];
  u64 count = 0;
  char c;
  REQUIRE_OK(sa_ipc_recv(r, &c, 1, NULL, got, IPC_MAX_ODS, &count, 0));
  CHECK_EQ(count, IPC_MAX_ODS);
  for (u64 i = 0; i < count; i++) {
    close(got[i]);
  }
  CHECK(probe_recv(reply, ERROR_IPC_CHANNEL_CLOSED));
  close(reply);
  close(r);
  close(w);
}
