// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <unistd.h>

#include "ipc_test.h"

static int count_id(const struct kevent *ev, size_t n, u64 identifier) {
  int c = 0;
  for (size_t i = 0; i < n; i++) {
    c += ev[i].identifier == identifier;
  }
  return c;
}

TEST(kpoll_reader_is_level_triggered) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  struct kevent ev = kev(r, KEVENT_ADD_OD, KEVENT_CAN_READ, 0x77);
  ev.object = (void *)0x1234;
  ev.object_type = 9;
  CHECK_OK(kpoll(kp, &ev, 1, NULL, 0));
  CHECK_EQ(ev.mod, KEVENT_KERNEL_RETURN);
  struct kevent out[4];
  CHECK_EQ(kpoll_wait(kp, out, 4, 10), 0);
  CHECK_OK(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0));
  REQUIRE_EQ(kpoll_wait(kp, out, 4, 1000), 1);
  CHECK_EQ(out[0].od, r);
  CHECK_EQ(out[0].identifier, 0x77);
  CHECK(out[0].object == (void *)0x1234);
  CHECK_EQ(out[0].object_type, 9);
  CHECK_EQ(out[0].mod, KEVENT_KERNEL_RETURN);
  CHECK(out[0].flags & KEVENT_CAN_READ);
  CHECK_EQ(kpoll_wait(kp, out, 4, 1000), 1);
  CHECK(probe_recv(r, ERROR_SUCCESS));
  CHECK_EQ(kpoll_wait(kp, out, 4, 10), 0);
  close(kp);
  close(r);
  close(w);
}

TEST(kpoll_writer_writable_again_after_drain) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  kpoll_add(kp, w, KEVENT_ADD_OD, KEVENT_CAN_WRITE, 1);
  struct kevent out[4];
  REQUIRE_EQ(kpoll_wait(kp, out, 4, 1000), 1);
  CHECK(out[0].flags & KEVENT_CAN_WRITE);
  u64 n = fill_queue(w, 0);
  CHECK_EQ(kpoll_wait(kp, out, 4, 10), 0);
  CHECK(probe_recv(r, ERROR_SUCCESS));
  REQUIRE_EQ(kpoll_wait(kp, out, 4, 1000), 1);
  CHECK_EQ(out[0].od, w);
  CHECK(out[0].flags & KEVENT_CAN_WRITE);
  CHECK_EQ(drain_queue(r), n - 1);
  close(kp);
  close(r);
  close(w);
}

TEST(kpoll_edge_triggered_once_per_arrival) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ | KEVENT_EDGE_TRIGGERED, 2);
  struct kevent out[4];
  CHECK_OK(sa_ipc_send(w, "a", 1, NULL, 0, NULL, 0));
  CHECK_EQ(kpoll_wait(kp, out, 4, 1000), 1);
  CHECK_EQ(kpoll_wait(kp, out, 4, 10), 0);
  CHECK_OK(sa_ipc_send(w, "b", 1, NULL, 0, NULL, 0));
  CHECK_EQ(kpoll_wait(kp, out, 4, 1000), 1);
  CHECK_EQ(kpoll_wait(kp, out, 4, 10), 0);
  CHECK_EQ(drain_queue(r), 2);
  CHECK_EQ(kpoll_wait(kp, out, 4, 10), 0);
  close(kp);
  close(r);
  close(w);
}

TEST(kpoll_oneshot_fires_once) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  kpoll_add(kp, r, KEVENT_ADD_ONESHOT_OD, KEVENT_CAN_READ, 3);
  struct kevent out[4];
  CHECK_OK(sa_ipc_send(w, "a", 1, NULL, 0, NULL, 0));
  REQUIRE_EQ(kpoll_wait(kp, out, 4, 1000), 1);
  CHECK_EQ(out[0].identifier, 3);
  CHECK_EQ(kpoll_wait(kp, out, 4, 10), 0);
  CHECK(probe_recv(r, ERROR_SUCCESS));
  CHECK_OK(sa_ipc_send(w, "b", 1, NULL, 0, NULL, 0));
  CHECK_EQ(kpoll_wait(kp, out, 4, 20), 0);
  kpoll_add(kp, r, KEVENT_DEL_OD, 0, 3);
  kpoll_add(kp, r, KEVENT_ADD_ONESHOT_OD, KEVENT_CAN_READ, 3);
  CHECK_EQ(kpoll_wait(kp, out, 4, 1000), 1);
  CHECK_EQ(kpoll_wait(kp, out, 4, 10), 0);
  close(kp);
  close(r);
  close(w);
}

TEST(kpoll_identifiers_select_registrations) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 1);
  kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 2);
  CHECK_OK(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0));
  struct kevent out[8];
  size_t n = kpoll_wait(kp, out, 8, 1000);
  CHECK_EQ(n, 2);
  CHECK_EQ(count_id(out, n, 1), 1);
  CHECK_EQ(count_id(out, n, 2), 1);

  kpoll_add(kp, r, KEVENT_MOD_OD, KEVENT_CAN_WRITE, 1);
  n = kpoll_wait(kp, out, 8, 1000);
  CHECK_EQ(n, 1);
  CHECK_EQ(count_id(out, n, 2), 1);

  kpoll_add(kp, r, KEVENT_DEL_OD, 0, 2);
  CHECK_EQ(kpoll_wait(kp, out, 8, 10), 0);

  kpoll_add(kp, r, KEVENT_MOD_OD, KEVENT_CAN_READ, 1);
  n = kpoll_wait(kp, out, 8, 1000);
  CHECK_EQ(n, 1);
  CHECK_EQ(count_id(out, n, 1), 1);

  kpoll_add(kp, r, KEVENT_MOD_OD, KEVENT_CAN_READ, 99);
  kpoll_add(kp, r, KEVENT_DEL_OD, 0, 99);
  kpoll_add(kp, w, KEVENT_DEL_OD, 0, 1);
  CHECK_EQ(kpoll_wait(kp, out, 8, 1000), 1);
  kpoll_add(kp, r, KEVENT_DEL_OD, 0, 1);
  CHECK_EQ(kpoll_wait(kp, out, 8, 10), 0);
  close(kp);
  close(r);
  close(w);
}

TEST(kpoll_duplicate_registration_reports_twice) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 4);
  kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 4);
  CHECK_OK(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0));
  struct kevent out[8];
  size_t n = kpoll_wait(kp, out, 8, 1000);
  CHECK_EQ(n, 2);
  CHECK_EQ(count_id(out, n, 4), 2);
  kpoll_add(kp, r, KEVENT_DEL_OD, 0, 4);
  CHECK_EQ(kpoll_wait(kp, out, 8, 10), 0);
  close(kp);
  close(r);
  close(w);
}

TEST(kpoll_timeout_zero_only_registers) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  CHECK_OK(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0));
  struct kevent evs[2] = {
      kev(r, KEVENT_ADD_OD, KEVENT_CAN_READ | KEVENT_EDGE_TRIGGERED, 6),
      kev(0, KEVENT_NOP_OD, 0, 0)};
  size_t n = 777;
  CHECK_OK(kpoll(kp, evs, 2, &n, 0));
  CHECK_EQ(evs[0].mod, KEVENT_KERNEL_RETURN);
  CHECK_EQ(evs[1].mod, KEVENT_NOP_OD);
  CHECK_EQ(evs[1].identifier, 0);
  struct kevent out[4];
  REQUIRE_EQ(kpoll_wait(kp, out, 4, 1), 1);
  CHECK_EQ(out[0].identifier, 6);
  close(kp);
  close(r);
  close(w);
}

TEST(kpoll_add_after_peer_closed_reports_at_once) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  close(w);
  kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 8);
  struct kevent out[4];
  REQUIRE_EQ(kpoll_wait(kp, out, 4, 1000), 1);
  CHECK(out[0].flags & KEVENT_CAN_READ);
  CHECK(probe_recv(r, ERROR_IPC_CHANNEL_CLOSED));
  close(kp);
  close(r);
}

TEST_CASE(kpoll_timeout_elapses, 0, TEST_NO_STRESS) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 0);
  struct kevent out[4];
  u64 start = now_ms();
  CHECK_EQ(kpoll_wait(kp, out, 4, 100), 0);
  u64 ms = now_ms() - start;
  CHECK_GE(ms, 95);
  CHECK_LE(ms, 2000);
  close(kp);
  close(r);
  close(w);
}

struct later {
  int od;
  int other;
  u64 delay_ms;
};

static int send_later(void *arg) {
  struct later *l = arg;
  if (-1 != l->other) {
    close(l->other);
  }
  msleep(l->delay_ms);
  return ERROR_SUCCESS == sa_ipc_send(l->od, "x", 1, NULL, 0, NULL,
                                      TIMEOUT_IPC_FOREVER)
             ? 0
             : 1;
}

static int close_later(void *arg) {
  struct later *l = arg;
  close(l->other);
  msleep(l->delay_ms);
  close(l->od);
  return 0;
}

TEST(kpoll_infinite_timeout_wakes_on_event) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 0);
  struct later l = {w, -1, 50};
  int child = test_spawn(send_later, &l);
  struct kevent out[4];
  CHECK_EQ(kpoll_wait(kp, out, 4, -1), 1);
  CHECK_EQ(test_wait(child, 5000), 0);
  close(kp);
  close(r);
  close(w);
}

TEST(kpoll_peer_close_wakes_waiter) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 1);
  struct later l = {w, r, 50};
  int child = test_spawn(close_later, &l);
  close(w);
  struct kevent out[4];
  REQUIRE_EQ(kpoll_wait(kp, out, 4, -1), 1);
  CHECK(out[0].flags & KEVENT_CAN_READ);
  CHECK(probe_recv(r, ERROR_IPC_CHANNEL_CLOSED));
  CHECK_EQ(test_wait(child, 5000), 0);
  close(r);

  REQUIRE_OK(sa_channel(&r, &w));
  fill_queue(w, 0);
  kpoll_add(kp, w, KEVENT_ADD_OD, KEVENT_CAN_WRITE, 2);
  CHECK_EQ(kpoll_wait(kp, out, 4, 10), 0);
  l = (struct later){r, w, 50};
  child = test_spawn(close_later, &l);
  close(r);
  REQUIRE_EQ(kpoll_wait(kp, out, 4, -1), 1);
  CHECK_EQ(out[0].identifier, 2);
  CHECK(out[0].flags & KEVENT_CAN_WRITE);
  CHECK_ERR(sa_ipc_send(w, NULL, 0, NULL, 0, NULL, 0),
            ERROR_IPC_CHANNEL_CLOSED);
  CHECK_EQ(test_wait(child, 5000), 0);
  close(w);
  close(kp);
}

TEST(kpoll_partial_failure_marks_the_bad_event) {
  int r1, w1, r2, w2, gone_r, gone_w, kp;
  REQUIRE_OK(sa_channel(&r1, &w1));
  REQUIRE_OK(sa_channel(&r2, &w2));
  REQUIRE_OK(sa_kpoll_create(&kp));
  REQUIRE_OK(sa_channel(&gone_r, &gone_w));
  close(gone_r);
  close(gone_w);
  struct kevent evs[3] = {kev(r1, KEVENT_ADD_OD, KEVENT_CAN_READ, 1),
                          kev(gone_r, KEVENT_ADD_OD, KEVENT_CAN_READ, 2),
                          kev(r2, KEVENT_ADD_OD, KEVENT_CAN_READ, 3)};
  CHECK_ERR(kpoll(kp, evs, 3, NULL, 0), ERROR_KPOLL_PARTIAL_FAILURE);
  CHECK_EQ(evs[0].mod, KEVENT_KERNEL_RETURN);
  CHECK_EQ(evs[1].mod, KEVENT_KERNEL_RETURN_INVALID_OD);
  CHECK_EQ(evs[2].mod, KEVENT_KERNEL_RETURN);
  CHECK_OK(sa_ipc_send(w1, "a", 1, NULL, 0, NULL, 0));
  CHECK_OK(sa_ipc_send(w2, "b", 1, NULL, 0, NULL, 0));
  struct kevent out[4];
  size_t n = kpoll_wait(kp, out, 4, 1000);
  CHECK_EQ(n, 2);
  CHECK_EQ(count_id(out, n, 1), 1);
  CHECK_EQ(count_id(out, n, 3), 1);
  close(kp);
  close(r1);
  close(w1);
  close(r2);
  close(w2);
}

TEST(kpoll_rejects_bad_arguments) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  static struct kevent evs[KPOLL_MAX_EVENTS + 1];
  size_t n = 0;
  CHECK_ERR(kpoll(kp, evs, KPOLL_MAX_EVENTS + 1, &n, 1),
            ERROR_INVALID_ARGUMENT);
  CHECK_OK(kpoll(kp, evs, KPOLL_MAX_EVENTS, &n, 1));
  CHECK_ERR(kpoll(r, evs, 1, NULL, 0), ERROR_OD_HAS_NO_KPOLL);
  CHECK_ERR(kpoll(-1, evs, 1, NULL, 0), ERROR_INVALID_OD);
  CHECK_ERR(kpoll(kp, (struct kevent *)0xffff800000000000ull, 1, &n, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(kpoll(kp, evs, 1, (size_t *)0xffff800000000000ull, 1),
            ERROR_INVALID_USER_MEMORY);
  u8 *mapped = half_mapped_pages();
  CHECK_ERR(kpoll(kp, (struct kevent *)(mapped + PAGE), 1, &n, 1),
            ERROR_INVALID_USER_MEMORY);
  struct kevent *edge = (struct kevent *)(mapped + PAGE - sizeof(*edge));
  *edge = kev(r, KEVENT_ADD_OD, KEVENT_CAN_READ, 5);
  CHECK_ERR(kpoll(kp, edge, 2, NULL, 0), ERROR_INVALID_USER_MEMORY);
  CHECK_OK(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0));
  struct kevent out[4];
  CHECK_EQ(kpoll_wait(kp, out, 4, 10), 0);
  UNUSED(sa_munmap(mapped, PAGE));
  close(kp);
  close(r);
  close(w);
}

TEST(kpoll_refuses_a_read_only_events_buffer) {
  int r, w, kp, shm;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  REQUIRE_OK(sa_shm_create(PAGE, &shm));
  void *rw = NULL, *ro = NULL;
  REQUIRE_OK(
      sa_mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0, &rw));
  REQUIRE_OK(sa_mmap(NULL, PAGE, PROT_READ, MAP_SHARED, shm, 0, &ro));
  *(struct kevent *)rw = kev(r, KEVENT_ADD_OD, KEVENT_CAN_READ, 5);
  CHECK_ERR(kpoll(kp, (struct kevent *)ro, 1, NULL, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_OK(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0));
  struct kevent out[4];
  CHECK_EQ(kpoll_wait(kp, out, 4, 10), 0);
  UNUSED(sa_munmap(ro, PAGE));
  UNUSED(sa_munmap(rw, PAGE));
  close(shm);
  close(kp);
  close(r);
  close(w);
}

TEST(kpoll_more_ready_than_fit_are_all_reported) {
  enum { N = 300 };
  static int rs[N], ws[N];
  int kp;
  REQUIRE_OK(sa_kpoll_create(&kp));
  int min_od = 1 << 30;
  for (int i = 0; i < N; i++) {
    REQUIRE_OK(sa_channel(&rs[i], &ws[i]));
    kpoll_add(kp, rs[i], KEVENT_ADD_OD, KEVENT_CAN_READ, (u64)i);
    REQUIRE_OK(sa_ipc_send(ws[i], "x", 1, NULL, 0, NULL, 0));
    min_od = rs[i] < min_od ? rs[i] : min_od;
  }
  static bool seen[N];
  static struct kevent out[KPOLL_MAX_EVENTS];
  for (int round = 0; round < 2; round++) {
    size_t n = kpoll_wait(kp, out, KPOLL_MAX_EVENTS, 1000);
    CHECK_EQ(n, KPOLL_MAX_EVENTS);
    for (size_t i = 0; i < n; i++) {
      if (out[i].identifier < N && rs[out[i].identifier] == out[i].od) {
        seen[out[i].identifier] = true;
      } else {
        CHECK_MSG(false, "event for od %d id %llu", out[i].od,
                  (unsigned long long)out[i].identifier);
      }
    }
  }
  int missing = 0;
  for (int i = 0; i < N; i++) {
    missing += !seen[i];
  }
  CHECK_MSG(0 == missing, "%d of %d ready ods never reported in two calls",
            missing, N);
  close(kp);
  for (int i = 0; i < N; i++) {
    close(rs[i]);
    close(ws[i]);
  }
}

TEST(kpoll_reused_od_gets_no_stale_event) {
  int r, w, kp;
  REQUIRE_OK(sa_kpoll_create(&kp));
  REQUIRE_OK(sa_channel(&r, &w));
  kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 7);
  CHECK_OK(sa_ipc_send(w, "old", 4, NULL, 0, NULL, 0));
  int old = r;
  close(r);
  int r2, w2;
  REQUIRE_OK(sa_channel(&r2, &w2));
  REQUIRE_EQ(r2, old);
  struct kevent out[4];
  size_t n = kpoll_wait(kp, out, 4, 20);
  CHECK_MSG(0 == n, "%zu events after the watched od closed; id %llu", n,
            n ? (unsigned long long)out[0].identifier : 0ull);
  kpoll_add(kp, r2, KEVENT_ADD_OD, KEVENT_CAN_READ, 8);
  CHECK_EQ(kpoll_wait(kp, out, 4, 10), 0);
  CHECK_OK(sa_ipc_send(w2, "new", 4, NULL, 0, NULL, 0));
  n = kpoll_wait(kp, out, 4, 1000);
  CHECK_EQ(n, 1);
  CHECK_EQ(count_id(out, n, 8), 1);
  close(kp);
  close(w);
  close(r2);
  close(w2);
}

static int stale_in_child(void *arg) {
  int kp = *(int *)arg;
  int r, w;
  if (ERROR_SUCCESS != sa_channel(&r, &w)) {
    return 1;
  }
  kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 7);
  int keep;
  if (ERROR_SUCCESS != sa_dup(r, 0, &keep)) {
    return 2;
  }
  int old = r;
  close(r);
  int r2, w2;
  if (ERROR_SUCCESS != sa_channel(&r2, &w2) || r2 != old) {
    return 3;
  }
  UNUSED(sa_ipc_send(w, "old", 4, NULL, 0, NULL, 0));
  struct kevent out[4];
  size_t n = kpoll_wait(kp, out, 4, 50);
  CHECK_MSG(0 == n,
            "%zu events for od %d after it closed in a process that did not "
            "create the kpoll",
            n, old);
  return 0;
}

TEST(kpoll_close_in_inheritor_ends_watch) {
  int kp;
  REQUIRE_OK(sa_kpoll_create(&kp));
  CHECK_EQ(test_wait(test_spawn(stale_in_child, &kp), 5000), 0);
  close(kp);
}

TEST(kpoll_watch_survives_other_copy_closing) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 1);
  struct later l = {w, r, 50};
  int child = test_spawn(send_later, &l);
  struct kevent out[4];
  CHECK_EQ(kpoll_wait(kp, out, 4, 5000), 1);
  CHECK(probe_recv(r, ERROR_SUCCESS));
  CHECK_EQ(test_wait(child, 5000), 0);
  close(w);
  CHECK_EQ(kpoll_wait(kp, out, 4, 1000), 1);
  CHECK(probe_recv(r, ERROR_IPC_CHANNEL_CLOSED));
  close(kp);
  close(r);
}

TEST(kpoll_close_with_live_registrations) {
  int64_t before = live_objects();
  int r[3], w[3], kp;
  REQUIRE_OK(sa_kpoll_create(&kp));
  for (int i = 0; i < 3; i++) {
    REQUIRE_OK(sa_channel(&r[i], &w[i]));
    kpoll_add(kp, r[i], KEVENT_ADD_OD, KEVENT_CAN_READ, (u64)i);
    kpoll_add(kp, w[i], KEVENT_ADD_OD, KEVENT_CAN_WRITE, (u64)i + 10);
  }
  CHECK_OK(sa_ipc_send(w[0], "a", 1, NULL, 0, NULL, 0));
  CHECK_OK(sa_ipc_send(w[1], "b", 1, NULL, 0, NULL, 0));
  CHECK_OK(sa_close(kp));
  CHECK_OK(sa_ipc_send(w[2], "c", 1, NULL, 0, NULL, 0));
  int kp2;
  REQUIRE_OK(sa_kpoll_create(&kp2));
  for (int i = 0; i < 3; i++) {
    kpoll_add(kp2, r[i], KEVENT_ADD_OD, KEVENT_CAN_READ, (u64)i + 20);
  }
  struct kevent out[8];
  size_t n = kpoll_wait(kp2, out, 8, 1000);
  CHECK_EQ(n, 3);
  for (int i = 0; i < 3; i++) {
    CHECK(probe_recv(r[i], ERROR_SUCCESS));
    close(w[i]);
  }
  CHECK_OK(sa_close(kp2));
  for (int i = 0; i < 3; i++) {
    CHECK(probe_recv(r[i], ERROR_IPC_CHANNEL_CLOSED));
    close(r[i]);
  }
  if (-1 != before && !test_stressing()) {
    msleep(20);
    CHECK_LE(live_objects(), before + 4);
  }
}

struct kpoll_waiter {
  int kp;
  int r;
  i32 timeout;
  size_t got;
  int od;
};

static int kpoll_in_thread(void *arg) {
  struct kpoll_waiter *k = arg;
  struct kevent out[4];
  memset(out, 0, sizeof(out));
  size_t n = 0;
  err_t e = kpoll(k->kp, out, 4, &n, k->timeout);
  k->got = n;
  k->od = n ? out[0].od : -1;
  return ERROR_SUCCESS == e ? 0 : 1;
}

TEST(kpoll_close_kpoll_while_thread_waits) {
  int r, w;
  struct kpoll_waiter k = {.timeout = 5000};
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&k.kp));
  kpoll_add(k.kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 1);
  struct test_thread t;
  thread_start(&t, kpoll_in_thread, &k);
  msleep(50);
  CHECK_OK(sa_close(k.kp));
  msleep(20);
  CHECK_OK(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0));
  CHECK_EQ(thread_join(&t, 10000), 0);
  CHECK_EQ(k.got, 1);
  CHECK_EQ(k.od, r);
  CHECK(probe_recv(r, ERROR_SUCCESS));
  close(r);
  close(w);
}

TEST(kpoll_close_watched_od_while_thread_waits) {
  int r, w;
  struct kpoll_waiter k = {.timeout = 500};
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&k.kp));
  kpoll_add(k.kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 1);
  struct test_thread t;
  thread_start(&t, kpoll_in_thread, &k);
  msleep(50);
  CHECK_OK(sa_close(r));
  int r2, w2;
  REQUIRE_OK(sa_channel(&r2, &w2));
  CHECK_OK(sa_ipc_send(w2, "x", 1, NULL, 0, NULL, 0));
  CHECK_ERR(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0),
            ERROR_IPC_CHANNEL_CLOSED);
  CHECK_EQ(thread_join(&t, 10000), 0);
  CHECK_EQ(k.got, 0);
  close(k.kp);
  close(w);
  close(r2);
  close(w2);
}

TEST(kpoll_registration_oom_is_reported) {
  int tiny = small_allocator(16);
  int kp, r, w;
  REQUIRE_OK(sa_kpoll_create_from(tiny, &kp));
  REQUIRE_OK(sa_channel(&r, &w));
  enum { BATCH = 64, MAX = 50000 };
  static struct kevent evs[BATCH];
  u64 added = 0;
  bool oom = false;
  while (!oom && added < MAX) {
    for (int i = 0; i < BATCH; i++) {
      evs[i] = kev(r, KEVENT_ADD_OD, KEVENT_CAN_READ, added + (u64)i);
    }
    err_t e = kpoll(kp, evs, BATCH, NULL, 0);
    for (int i = 0; i < BATCH; i++) {
      if (KEVENT_KERNEL_RETURN == evs[i].mod) {
        added++;
      } else {
        CHECK_EQ(evs[i].mod, KEVENT_KERNEL_RETURN_OOM);
        oom = true;
      }
    }
    if (oom) {
      CHECK_ERR(e, ERROR_KPOLL_PARTIAL_FAILURE);
    } else {
      REQUIRE_OK(e);
    }
  }
  CHECK(oom);
  CHECK_GT(added, 0);
  test_note("%llu registrations before the allocator ran out",
            (unsigned long long)added);
  CHECK_OK(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0));
  static struct kevent out[KPOLL_MAX_EVENTS];
  size_t n = kpoll_wait(kp, out, KPOLL_MAX_EVENTS, 1000);
  CHECK_EQ(n, added < KPOLL_MAX_EVENTS ? added : KPOLL_MAX_EVENTS);
  CHECK_OK(sa_close(kp));
  REQUIRE_OK(sa_kpoll_create_from(tiny, &kp));
  kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, 1);
  CHECK_EQ(kpoll_wait(kp, out, 4, 1000), 1);
  close(kp);
  close(r);
  close(w);
  close(tiny);
}

static u64 min3(const u64 *v) {
  u64 m = v[0] < v[1] ? v[0] : v[1];
  return m < v[2] ? m : v[2];
}

TEST_CASE(kpoll_churn_cost_does_not_grow, 60000, TEST_NO_STRESS) {
  enum { BLOCKS = 10, PER_BLOCK = 500 };
  int kp;
  REQUIRE_OK(sa_kpoll_create(&kp));
  u64 block_ns[BLOCKS];
  struct kevent out[4];
  for (int b = 0; b < BLOCKS; b++) {
    u64 start = test_now_ns();
    for (int i = 0; i < PER_BLOCK; i++) {
      int r, w;
      REQUIRE_OK(sa_channel(&r, &w));
      kpoll_add(kp, r, KEVENT_ADD_OD, KEVENT_CAN_READ, (u64)i);
      REQUIRE_OK(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0));
      REQUIRE_EQ(kpoll_wait(kp, out, 4, 1000), 1);
      if (i & 1) {
        kpoll_add(kp, r, KEVENT_DEL_OD, 0, (u64)i);
      }
      close(r);
      close(w);
    }
    block_ns[b] = test_now_ns() - start;
  }
  u64 early = min3(block_ns), late = min3(block_ns + BLOCKS - 3);
  test_metric("kpoll_churn_ns", (int64_t)(early / PER_BLOCK));
  CHECK_MSG(late <= 3 * early, "late blocks %lluns vs early %lluns",
            (unsigned long long)late, (unsigned long long)early);
  close(kp);
}
