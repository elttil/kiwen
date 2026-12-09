// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <string.h>
#include <unistd.h>

#include "ipc_test.h"

struct ping_pair {
  int ab_r, ab_w, ba_r, ba_w;
  u64 rounds;
  u64 seed;
};

static int pair_echo(void *arg) {
  struct ping_pair *p = arg;
  close(p->ab_w);
  close(p->ba_r);
  static u8 buf[IPC_MAX_MSG_SIZE];
  for (;;) {
    u64 len;
    err_t e = sa_ipc_recv(p->ab_r, buf, sizeof(buf), &len, NULL, 0, NULL,
                          TIMEOUT_IPC_FOREVER);
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      return 0;
    }
    if (ERROR_SUCCESS != e || ERROR_SUCCESS != sa_ipc_send(p->ba_w, buf, len,
                                                           NULL, 0, NULL,
                                                           TIMEOUT_IPC_FOREVER)) {
      return 1;
    }
  }
}

static int pair_ping(void *arg) {
  struct ping_pair *p = arg;
  close(p->ab_r);
  close(p->ba_w);
  static u8 out[8192], in[8192];
  u64 state = p->seed;
  for (u64 i = 0; i < p->rounds; i++) {
    u64 len = test_rand(&state) % sizeof(out);
    fill_pattern(out, len, i ^ p->seed);
    if (ERROR_SUCCESS != sa_ipc_send(p->ab_w, out, len, NULL, 0, NULL,
                                     TIMEOUT_IPC_FOREVER)) {
      return 1;
    }
    u64 got = 0;
    err_t e = sa_ipc_recv(p->ba_r, in, sizeof(in), &got, NULL, 0, NULL, 20000);
    if (ERROR_SUCCESS != e) {
      CHECK_MSG(false, "round %llu: %s (%d)", (unsigned long long)i,
                error_name(e), e);
      return 2;
    }
    if (got != len || !check_pattern(in, got, i ^ p->seed)) {
      CHECK_MSG(false, "round %llu corrupted", (unsigned long long)i);
      return 3;
    }
  }
  return 0;
}

STRESS_TEST(stress_pingpong_pairs) {
  enum { PAIRS = 4 };
  int children[2 * PAIRS];
  for (int i = 0; i < PAIRS; i++) {
    struct ping_pair p = {.rounds = test_scale(2000),
                          .seed = test_seed() + (u64)i};
    REQUIRE_OK(sa_channel(&p.ab_r, &p.ab_w));
    REQUIRE_OK(sa_channel(&p.ba_r, &p.ba_w));
    children[2 * i] = test_spawn(pair_echo, &p);
    children[2 * i + 1] = test_spawn(pair_ping, &p);
    close(p.ab_r);
    close(p.ab_w);
    close(p.ba_r);
    close(p.ba_w);
  }
  for (int i = 0; i < 2 * PAIRS; i++) {
    CHECK_EQ(test_wait(children[i], 120000), 0);
  }
}

static int churn_channels_and_kpolls(void *arg) {
  u64 state = *(u64 *)arg;
  u64 rounds = test_scale(2000);
  int kp;
  if (ERROR_SUCCESS != sa_kpoll_create(&kp)) {
    return 1;
  }
  struct kevent out[8];
  for (u64 i = 0; i < rounds; i++) {
    int r, w;
    if (ERROR_SUCCESS != sa_channel(&r, &w)) {
      return 2;
    }
    u64 id = (i << 8) | 1;
    u8 flags = KEVENT_CAN_READ;
    if (test_rand(&state) & 1) {
      flags |= KEVENT_EDGE_TRIGGERED;
    }
    kpoll_add(kp, r, (test_rand(&state) & 1) ? KEVENT_ADD_OD
                                              : KEVENT_ADD_ONESHOT_OD,
              flags, id);
    if (test_rand(&state) & 1) {
      kpoll_add(kp, w, KEVENT_ADD_OD, KEVENT_CAN_WRITE, id + 1);
    }
    u64 sends = test_rand(&state) % 4;
    for (u64 s = 0; s < sends; s++) {
      UNUSED(sa_ipc_send(w, &s, sizeof(s), NULL, 0, NULL, 0));
    }
    size_t n = kpoll_wait(kp, out, 8, (int)(test_rand(&state) % 3));
    for (size_t k = 0; k < n; k++) {
      if (out[k].identifier >> 8 != i) {
        CHECK_MSG(false, "round %llu got an event for round %llu (od %d)",
                  (unsigned long long)i,
                  (unsigned long long)(out[k].identifier >> 8), out[k].od);
        return 3;
      }
    }
    switch (test_rand(&state) % 4) {
    case 0:
      close(r);
      close(w);
      break;
    case 1:
      close(w);
      kpoll_wait(kp, out, 8, 0);
      close(r);
      break;
    case 2:
      kpoll_add(kp, r, KEVENT_DEL_OD, 0, id);
      close(r);
      close(w);
      break;
    default:
      close(kp);
      if (ERROR_SUCCESS != sa_kpoll_create(&kp)) {
        return 4;
      }
      close(w);
      close(r);
      break;
    }
  }
  close(kp);
  return 0;
}

STRESS_TEST(stress_channel_kpoll_churn) {
  enum { PROCS = 3 };
  int children[PROCS];
  u64 seeds[PROCS];
  for (int i = 0; i < PROCS; i++) {
    seeds[i] = test_seed() * (u64)(i + 3);
    children[i] = test_spawn(churn_channels_and_kpolls, &seeds[i]);
  }
  for (int i = 0; i < PROCS; i++) {
    CHECK_EQ(test_wait(children[i], 120000), 0);
  }
}

struct od_courier {
  int ctl_r, ctl_w, report_r, report_w;
  u64 seed;
};

static int receive_and_use_ods(void *arg) {
  struct od_courier *c = arg;
  close(c->ctl_w);
  close(c->report_r);
  u64 state = c->seed;
  for (;;) {
    int got[IPC_MAX_ODS];
    u64 cap = test_rand(&state) % 4, count = 0;
    char byte;
    err_t e = sa_ipc_recv(c->ctl_r, &byte, 1, NULL, got, cap, &count,
                          TIMEOUT_IPC_FOREVER);
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      return 0;
    }
    if (ERROR_SUCCESS != e) {
      return 1;
    }
    u64 installed = count < cap ? count : cap;
    for (u64 i = 0; i < installed; i++) {
      UNUSED(sa_ipc_send(got[i], "u", 1, NULL, 0, NULL, 0));
      close(got[i]);
    }
    if (ERROR_SUCCESS != sa_ipc_send(c->report_w, &installed,
                                     sizeof(installed), NULL, 0, NULL,
                                     TIMEOUT_IPC_FOREVER)) {
      return 2;
    }
  }
}

STRESS_TEST(stress_od_passing_churn) {
  struct od_courier c = {.seed = test_seed()};
  REQUIRE_OK(sa_channel(&c.ctl_r, &c.ctl_w));
  REQUIRE_OK(sa_channel(&c.report_r, &c.report_w));
  int child = test_spawn(receive_and_use_ods, &c);
  close(c.ctl_r);
  close(c.report_w);
  u64 state = test_seed() ^ 0xabcdef;
  u64 rounds = test_scale(2000);
  for (u64 i = 0; i < rounds; i++) {
    int r, w;
    REQUIRE_OK(sa_channel(&r, &w));
    int attach[3] = {w, w, w};
    u64 n = 1 + test_rand(&state) % 3;
    REQUIRE_OK(sa_ipc_send(c.ctl_w, "p", 1, attach, n, NULL,
                           TIMEOUT_IPC_FOREVER));
    close(w);
    u64 installed = 0;
    REQUIRE_OK(sa_ipc_recv(c.report_r, &installed, sizeof(installed), NULL,
                           NULL, 0, NULL, 20000));
    u64 used = 0;
    err_t e;
    char byte;
    while (ERROR_SUCCESS == (e = sa_ipc_recv(r, &byte, 1, NULL, NULL, 0, NULL,
                                             5000))) {
      used++;
    }
    CHECK_ERR(e, ERROR_IPC_CHANNEL_CLOSED);
    CHECK_EQ(used, installed);
    close(r);
    if (test_failures()) {
      break;
    }
  }
  close(c.ctl_w);
  CHECK_EQ(test_wait(child, 20000), 0);
  close(c.report_r);
}

struct producer {
  int r, w;
  u64 count;
  u64 seed;
};

static int produce_random_sizes(void *arg) {
  struct producer *p = arg;
  close(p->r);
  static u8 buf[IPC_MAX_MSG_SIZE];
  u64 state = p->seed;
  for (u64 i = 0; i < p->count; i++) {
    u64 len = test_rand(&state) % (IPC_MAX_MSG_SIZE + 1);
    if (len < sizeof(i)) {
      len = sizeof(i);
    }
    memcpy(buf, &i, sizeof(i));
    fill_pattern(buf + sizeof(i), len - sizeof(i), i);
    if (ERROR_SUCCESS !=
        sa_ipc_send(p->w, buf, len, NULL, 0, NULL, TIMEOUT_IPC_FOREVER)) {
      return 1;
    }
  }
  return 0;
}

STRESS_TEST(stress_queue_full_drain) {
  struct producer p = {.count = test_scale(3000), .seed = test_seed()};
  REQUIRE_OK(sa_channel(&p.r, &p.w));
  int child = test_spawn(produce_random_sizes, &p);
  close(p.w);
  static u8 buf[IPC_MAX_MSG_SIZE];
  u64 state = test_seed() ^ 0x5555, next = 0;
  for (;;) {
    u64 cap = (test_rand(&state) & 1) ? 64 + test_rand(&state) % 2048
                                      : sizeof(buf);
    u64 len = 0;
    err_t e = sa_ipc_recv(p.r, buf, cap, &len, NULL, 0, NULL, 20000);
    if (ERROR_BUFFER_TOO_SMALL == e) {
      e = sa_ipc_recv(p.r, buf, sizeof(buf), &len, NULL, 0, NULL, 0);
    }
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      break;
    }
    REQUIRE_OK(e);
    u64 seq;
    memcpy(&seq, buf, sizeof(seq));
    CHECK_EQ(seq, next);
    CHECK(check_pattern(buf + sizeof(seq), len - sizeof(seq), seq));
    next = seq + 1;
    if (test_failures() > 3) {
      break;
    }
    if (0 == test_rand(&state) % 64) {
      msleep(1);
    }
  }
  CHECK_EQ(next, p.count);
  CHECK_EQ(test_wait(child, 60000), 0);
  close(p.r);
}

struct trickler {
  int r, w;
  u64 count;
  u64 seed;
};

static int trickle(void *arg) {
  struct trickler *t = arg;
  close(t->r);
  u64 state = t->seed;
  for (u64 i = 0; i < t->count; i++) {
    if (ERROR_SUCCESS !=
        sa_ipc_send(t->w, &i, sizeof(i), NULL, 0, NULL, TIMEOUT_IPC_FOREVER)) {
      return 1;
    }
    if (0 == test_rand(&state) % 8) {
      msleep(test_rand(&state) % 3);
    }
  }
  return 0;
}

STRESS_TEST(stress_kpoll_wakeups_are_not_lost) {
  enum { WRITERS = 4 };
  int kp;
  REQUIRE_OK(sa_kpoll_create(&kp));
  struct trickler t[WRITERS];
  int children[WRITERS];
  u64 count = test_scale(2000);
  for (int i = 0; i < WRITERS; i++) {
    t[i] = (struct trickler){.count = count, .seed = test_seed() + (u64)i};
    REQUIRE_OK(sa_channel(&t[i].r, &t[i].w));
    kpoll_add(kp, t[i].r, KEVENT_ADD_OD,
              KEVENT_CAN_READ | KEVENT_EDGE_TRIGGERED, (u64)i);
    children[i] = test_spawn(trickle, &t[i]);
    close(t[i].w);
  }
  u64 got[WRITERS] = {0};
  int open_writers = WRITERS;
  struct kevent out[WRITERS * 2];
  while (open_writers > 0) {
    size_t n = kpoll_wait(kp, out, WRITERS * 2, 10000);
    if (0 == n) {
      CHECK_MSG(false, "no event in 10s with %d writers left", open_writers);
      break;
    }
    for (size_t k = 0; k < n; k++) {
      u64 i = out[k].identifier;
      REQUIRE(i < WRITERS);
      for (;;) {
        u64 v;
        err_t e = sa_ipc_recv(t[i].r, &v, sizeof(v), NULL, NULL, 0, NULL, 0);
        if (ERROR_READ_WOULD_BLOCK == e) {
          break;
        }
        if (ERROR_IPC_CHANNEL_CLOSED == e) {
          kpoll_add(kp, t[i].r, KEVENT_DEL_OD, 0, i);
          open_writers--;
          break;
        }
        REQUIRE_OK(e);
        CHECK_EQ(v, got[i]);
        got[i] = v + 1;
      }
    }
  }
  for (int i = 0; i < WRITERS; i++) {
    CHECK_EQ(got[i], count);
    CHECK_EQ(test_wait(children[i], 20000), 0);
    close(t[i].r);
  }
  close(kp);
}
