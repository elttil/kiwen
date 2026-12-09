// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ipc_test.h"

#define WARMUP 200
#define ROUNDS 5000
#define ONEWAY_LIMIT_NS 1000000ull

struct link {
  int to_child_r;
  int to_child_w;
  int to_parent_r;
  int to_parent_w;
};

static void link_open(struct link *l) {
  REQUIRE_OK(sa_channel(&l->to_child_r, &l->to_child_w));
  REQUIRE_OK(sa_channel(&l->to_parent_r, &l->to_parent_w));
}

static int link_spawn(struct link *l, int (*fn)(void *)) {
  link_open(l);
  int child = test_spawn(fn, l);
  close(l->to_child_r);
  close(l->to_parent_w);
  return child;
}

static void link_close(struct link *l, int child) {
  close(l->to_child_w);
  CHECK_EQ(test_wait(child, 10000), 0);
  close(l->to_parent_r);
}

static void child_side(struct link *l) {
  close(l->to_child_w);
  close(l->to_parent_r);
}

static int i64_order(const void *a, const void *b) {
  int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
  return x < y ? -1 : x > y;
}

struct spread {
  int64_t min, median, p99, max;
};

static struct spread spread_of(int64_t *v, u64 n) {
  qsort(v, n, sizeof(v[0]), i64_order);
  return (struct spread){v[0], v[n / 2], v[n * 99 / 100], v[n - 1]};
}

static void metric_spread(const char *prefix, struct spread s) {
  char key[64];
  static const char *const names[] = {"min", "median", "p99", "max"};
  const int64_t values[] = {s.min, s.median, s.p99, s.max};
  for (int i = 0; i < 4; i++) {
    snprintf(key, sizeof(key), "%s_%s_ns", prefix, names[i]);
    test_metric(key, values[i]);
  }
}

static u64 median_of_blocks(u64 (*fn)(u64), u64 per_block) {
  enum { BLOCKS = 9 };
  int64_t ns[BLOCKS];
  for (int b = 0; b < BLOCKS; b++) {
    ns[b] = (int64_t)(fn(per_block) / per_block);
  }
  return (u64)spread_of(ns, BLOCKS).median;
}

static int empty_reader;

static u64 empty_recvs(u64 n) {
  u64 start = test_now_ns();
  for (u64 i = 0; i < n; i++) {
    u64 v;
    UNUSED(sa_ipc_recv(empty_reader, &v, sizeof(v), NULL, NULL, 0, NULL, 0));
  }
  return test_now_ns() - start;
}

TEST_CASE(bench_syscall_floor, 30000, TEST_NO_STRESS) {
  int w;
  REQUIRE_OK(sa_channel(&empty_reader, &w));
  CHECK(probe_recv(empty_reader, ERROR_READ_WOULD_BLOCK));
  test_metric("empty_recv_ns", (int64_t)median_of_blocks(empty_recvs, 10000));
  close(w);
  close(empty_reader);
}

struct stamp {
  u64 seq;
  u64 sent_ns;
};

struct verdict {
  u64 seq;
  int64_t oneway_ns;
};

static int oneway_child(void *arg) {
  struct link *l = arg;
  child_side(l);
  for (;;) {
    struct stamp s;
    err_t e = sa_ipc_recv(l->to_child_r, &s, sizeof(s), NULL, NULL, 0, NULL,
                          TIMEOUT_IPC_FOREVER);
    u64 now = test_now_ns();
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      return 0;
    }
    if (ERROR_SUCCESS != e) {
      return 1;
    }
    struct verdict v = {s.seq, (int64_t)(now - s.sent_ns)};
    if (ERROR_SUCCESS != sa_ipc_send(l->to_parent_w, &v, sizeof(v), NULL, 0,
                                     NULL, TIMEOUT_IPC_FOREVER)) {
      return 1;
    }
  }
}

// The child is always parked in recv when a message is sent, so a sample
// is send entry to the woken receiver's return, including the wakeup.
TEST_CASE(bench_oneway_latency, 60000, TEST_NO_STRESS) {
  struct link l;
  int child = link_spawn(&l, oneway_child);
  static int64_t oneway[ROUNDS], send[ROUNDS], rtt[ROUNDS];
  u64 skewed = 0;
  for (u64 i = 0; i < WARMUP + ROUNDS; i++) {
    struct stamp s = {i, test_now_ns()};
    REQUIRE_OK(sa_ipc_send(l.to_child_w, &s, sizeof(s), NULL, 0, NULL,
                           TIMEOUT_IPC_FOREVER));
    u64 sent = test_now_ns();
    struct verdict v;
    REQUIRE_OK(sa_ipc_recv(l.to_parent_r, &v, sizeof(v), NULL, NULL, 0, NULL,
                           5000));
    u64 back = test_now_ns();
    REQUIRE_EQ(v.seq, i);
    if (i < WARMUP) {
      continue;
    }
    u64 k = i - WARMUP;
    skewed += v.oneway_ns < 0;
    oneway[k] = v.oneway_ns;
    send[k] = (int64_t)(sent - s.sent_ns);
    rtt[k] = (int64_t)(back - s.sent_ns);
  }
  link_close(&l, child);

  struct spread o = spread_of(oneway, ROUNDS);
  metric_spread("oneway", o);
  metric_spread("send_syscall", spread_of(send, ROUNDS));
  metric_spread("roundtrip", spread_of(rtt, ROUNDS));
  if (skewed) {
    test_note("%llu of %d one-way samples were negative: the cores' TSCs "
              "disagree, so one-way numbers are off by the skew",
              (unsigned long long)skewed, ROUNDS);
  }
  CHECK_MSG((u64)o.median < ONEWAY_LIMIT_NS,
            "median one-way %lldns, limit %lluns", (long long)o.median,
            ONEWAY_LIMIT_NS);
}

static int echo_child(void *arg) {
  struct link *l = arg;
  child_side(l);
  static u8 buf[IPC_MAX_MSG_SIZE];
  for (;;) {
    u64 len;
    err_t e = sa_ipc_recv(l->to_child_r, buf, sizeof(buf), &len, NULL, 0, NULL,
                          TIMEOUT_IPC_FOREVER);
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      return 0;
    }
    if (ERROR_SUCCESS != e ||
        ERROR_SUCCESS != sa_ipc_send(l->to_parent_w, buf, len, NULL, 0, NULL,
                                     TIMEOUT_IPC_FOREVER)) {
      return 1;
    }
  }
}

static int64_t roundtrip_median(struct link *l, u64 size) {
  static u8 out[IPC_MAX_MSG_SIZE], in[IPC_MAX_MSG_SIZE];
  static int64_t ns[ROUNDS];
  memset(out, 0x5a, size);
  for (u64 i = 0; i < WARMUP + ROUNDS; i++) {
    u64 start = test_now_ns();
    REQUIRE_OK(sa_ipc_send(l->to_child_w, out, size, NULL, 0, NULL,
                           TIMEOUT_IPC_FOREVER));
    u64 got;
    REQUIRE_OK(sa_ipc_recv(l->to_parent_r, in, sizeof(in), &got, NULL, 0, NULL,
                           5000));
    REQUIRE_EQ(got, size);
    if (i >= WARMUP) {
      ns[i - WARMUP] = (int64_t)(test_now_ns() - start);
    }
  }
  return spread_of(ns, ROUNDS).median;
}

TEST_CASE(bench_roundtrip_by_size, 120000, TEST_NO_STRESS) {
  static const u64 sizes[] = {8, 256, 4096, IPC_MAX_MSG_SIZE};
  struct link l;
  int child = link_spawn(&l, echo_child);
  for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    char key[48];
    snprintf(key, sizeof(key), "roundtrip_%llub_median_ns",
             (unsigned long long)sizes[i]);
    test_metric(key, roundtrip_median(&l, sizes[i]));
  }
  link_close(&l, child);
}

// The shape every libzap service has: park in kpoll, then drain at timeout 0.
static int kpoll_echo_child(void *arg) {
  struct link *l = arg;
  child_side(l);
  int kp;
  if (ERROR_SUCCESS != sa_kpoll_create(&kp)) {
    return 1;
  }
  kpoll_add(kp, l->to_child_r, KEVENT_ADD_OD, KEVENT_CAN_READ, 1);
  for (;;) {
    struct kevent ev;
    if (0 == kpoll_wait(kp, &ev, 1, -1)) {
      continue;
    }
    for (;;) {
      u64 v;
      err_t e =
          sa_ipc_recv(l->to_child_r, &v, sizeof(v), NULL, NULL, 0, NULL, 0);
      if (ERROR_READ_WOULD_BLOCK == e) {
        break;
      }
      if (ERROR_IPC_CHANNEL_CLOSED == e) {
        return 0;
      }
      if (ERROR_SUCCESS != e ||
          ERROR_SUCCESS != sa_ipc_send(l->to_parent_w, &v, sizeof(v), NULL, 0,
                                       NULL, TIMEOUT_IPC_FOREVER)) {
        return 1;
      }
    }
  }
}

TEST_CASE(bench_kpoll_roundtrip, 60000, TEST_NO_STRESS) {
  struct link l;
  int child = link_spawn(&l, kpoll_echo_child);
  test_metric("kpoll_roundtrip_median_ns", roundtrip_median(&l, 8));
  link_close(&l, child);
}

#define STREAM_MSGS 200000

static int counting_sink(void *arg) {
  struct link *l = arg;
  child_side(l);
  u64 n = 0;
  for (;;) {
    u64 v;
    err_t e = sa_ipc_recv(l->to_child_r, &v, sizeof(v), NULL, NULL, 0, NULL,
                          TIMEOUT_IPC_FOREVER);
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      break;
    }
    if (ERROR_SUCCESS != e || v != n) {
      return 1;
    }
    n++;
  }
  return STREAM_MSGS == n ? 0 : 2;
}

// Many messages in flight at once, so the cost per message is the copy and
// queueing, not a wakeup per message.
TEST_CASE(bench_streaming_rate, 60000, TEST_NO_STRESS) {
  struct link l;
  int child = link_spawn(&l, counting_sink);
  u64 start = test_now_ns();
  for (u64 i = 0; i < STREAM_MSGS; i++) {
    REQUIRE_OK(sa_ipc_send(l.to_child_w, &i, sizeof(i), NULL, 0, NULL,
                           TIMEOUT_IPC_FOREVER));
  }
  close(l.to_child_w);
  CHECK_EQ(test_wait(child, 30000), 0);
  u64 ns = test_now_ns() - start;
  close(l.to_parent_r);
  test_metric("stream_8b_msgs_per_s",
              (int64_t)(STREAM_MSGS * 1000000000ull / (ns ? ns : 1)));
  test_metric("stream_8b_ns_per_msg", (int64_t)(ns / STREAM_MSGS));
}

#define CALL_BATCH 64

static int call_w, call_r;
static u64 teardown_ns, teardowns;

// Returns the time spent in calls; the drain is added to teardown_ns.
static u64 local_calls(u64 n) {
  u64 ns = 0;
  int replies[CALL_BATCH];
  for (u64 done = 0; done < n; done += CALL_BATCH) {
    u64 start = test_now_ns();
    for (int i = 0; i < CALL_BATCH; i++) {
      REQUIRE_OK(
          sa_ipc_call(call_w, &done, sizeof(done), NULL, 0, &replies[i], 0));
    }
    u64 drain = test_now_ns();
    ns += drain - start;
    for (int i = 0; i < CALL_BATCH; i++) {
      u64 v;
      int writer = -1;
      u64 count = 0;
      REQUIRE_OK(
          sa_ipc_recv(call_r, &v, sizeof(v), NULL, &writer, 1, &count, 0));
      REQUIRE_EQ(count, 1);
      close(writer);
      close(replies[i]);
    }
    teardown_ns += test_now_ns() - drain;
    teardowns += CALL_BATCH;
  }
  return ns;
}

// A call with nobody serving it: the cost to the caller of making the
// reply channel and sending, and of receiving it and closing both ends.
TEST_CASE(bench_ipc_call_local, 60000, TEST_NO_STRESS) {
  REQUIRE_OK(sa_channel(&call_r, &call_w));
  test_metric("ipc_call_ns",
              (int64_t)median_of_blocks(local_calls, 100 * CALL_BATCH));
  test_metric("ipc_call_teardown_ns", (int64_t)(teardown_ns / teardowns));
  close(call_w);
  close(call_r);
}

static int call_server(void *arg) {
  struct link *l = arg;
  child_side(l);
  for (;;) {
    u64 v;
    int reply = -1;
    u64 count = 0;
    err_t e = sa_ipc_recv(l->to_child_r, &v, sizeof(v), NULL, &reply, 1, &count,
                          TIMEOUT_IPC_FOREVER);
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      return 0;
    }
    if (ERROR_SUCCESS != e || 1 != count) {
      return 1;
    }
    e = sa_ipc_send(reply, &v, sizeof(v), NULL, 0, NULL, TIMEOUT_IPC_FOREVER);
    close(reply);
    if (ERROR_SUCCESS != e) {
      return 1;
    }
  }
}

TEST_CASE(bench_ipc_call_roundtrip, 60000, TEST_NO_STRESS) {
  struct link l;
  int child = link_spawn(&l, call_server);
  static int64_t ns[ROUNDS];
  for (u64 i = 0; i < WARMUP + ROUNDS; i++) {
    u64 start = test_now_ns();
    int reply;
    REQUIRE_OK(sa_ipc_call(l.to_child_w, &i, sizeof(i), NULL, 0, &reply,
                           TIMEOUT_IPC_FOREVER));
    u64 v;
    err_t e = sa_ipc_recv(reply, &v, sizeof(v), NULL, NULL, 0, NULL, 5000);
    close(reply);
    REQUIRE_OK(e);
    REQUIRE_EQ(v, i);
    if (i >= WARMUP) {
      ns[i - WARMUP] = (int64_t)(test_now_ns() - start);
    }
  }
  link_close(&l, child);
  metric_spread("ipc_call_roundtrip", spread_of(ns, ROUNDS));
}
