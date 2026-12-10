// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc_control.h>
#include <sys/mman.h>
#include <syscall.h>
#include <time.h>
#include <unistd.h>

#include "ipc_test.h"

TEST(roundtrip) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  const char msg[] = "hello";
  CHECK_OK(sa_ipc_send(w, msg, sizeof(msg), NULL, 0, NULL, 0));
  char buf[16];
  u64 len = 0;
  CHECK_OK(sa_ipc_recv(r, buf, sizeof(buf), &len, NULL, 0, NULL, 0));
  CHECK_EQ(len, sizeof(msg));
  CHECK_STR_EQ(buf, msg);
  close(r);
  close(w);
}

TEST(message_boundaries_preserved) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  static const u64 sizes[] = {1, 100, 0, 5000, 3, IPC_MAX_MSG_SIZE - 9000};
  static u8 out[IPC_MAX_MSG_SIZE], in[IPC_MAX_MSG_SIZE];
  for (u64 i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    fill_pattern(out, sizes[i], i);
    u64 sent = 0;
    CHECK_OK(sa_ipc_send(w, out, sizes[i], NULL, 0, &sent, 0));
    CHECK_EQ(sent, sizes[i]);
  }
  for (u64 i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    u64 len = ~(u64)0;
    CHECK_OK(sa_ipc_recv(r, in, sizeof(in), &len, NULL, 0, NULL, 0));
    CHECK_EQ(len, sizes[i]);
    CHECK_MSG(check_pattern(in, len, i), "message %llu corrupted",
              (unsigned long long)i);
  }
  CHECK(probe_recv(r, ERROR_READ_WOULD_BLOCK));
  close(r);
  close(w);
}

TEST(zero_length_message_is_not_eof) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_OK(sa_ipc_send(w, NULL, 0, NULL, 0, NULL, 0));
  close(w);
  char buf[8];
  u64 len = 99;
  CHECK_OK(sa_ipc_recv(r, buf, sizeof(buf), &len, NULL, 0, NULL, 0));
  CHECK_EQ(len, 0);
  CHECK(probe_recv(r, ERROR_IPC_CHANNEL_CLOSED));
  close(r);
}

TEST(max_message_size) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  static u8 out[IPC_MAX_MSG_SIZE + 1], in[IPC_MAX_MSG_SIZE + 1];
  fill_pattern(out, sizeof(out), 5);
  CHECK_ERR(sa_ipc_send(w, out, IPC_MAX_MSG_SIZE + 1, NULL, 0, NULL, 0),
            ERROR_IPC_MESSAGE_TOO_LARGE);
  CHECK(probe_recv(r, ERROR_READ_WOULD_BLOCK));
  CHECK_OK(sa_ipc_send(w, out, IPC_MAX_MSG_SIZE, NULL, 0, NULL, 0));
  u64 len = 0;
  CHECK_OK(sa_ipc_recv(r, in, sizeof(in), &len, NULL, 0, NULL, 0));
  CHECK_EQ(len, IPC_MAX_MSG_SIZE);
  CHECK_MEM_EQ(in, out, IPC_MAX_MSG_SIZE);
  close(r);
  close(w);
}

TEST(queue_capacity_counts_headers) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  u64 empty = fill_queue(w, 0);
  CHECK_GT(empty, 0);
  CHECK_LE(empty, IPC_QUEUE_CAPACITY / 8);
  CHECK_EQ(drain_queue(r), empty);

  CHECK_EQ(fill_queue(w, IPC_MAX_MSG_SIZE), 1);
  CHECK_EQ(drain_queue(r), 1);

  u64 kib = fill_queue(w, 1024);
  CHECK_LT(kib, IPC_QUEUE_CAPACITY / 1024);
  CHECK_GE(kib, IPC_QUEUE_CAPACITY / 1024 - 4);
  static char buf[1024];
  u64 sent = 99;
  CHECK_ERR(sa_ipc_send(w, buf, sizeof(buf), NULL, 0, &sent, 0),
            ERROR_WRITE_WOULD_BLOCK);
  CHECK_EQ(sent, 0);
  CHECK_OK(sa_ipc_recv(r, buf, sizeof(buf), NULL, NULL, 0, NULL, 0));
  CHECK_OK(sa_ipc_send(w, buf, sizeof(buf), NULL, 0, NULL, 0));
  CHECK_ERR(sa_ipc_send(w, buf, sizeof(buf), NULL, 0, NULL, 0),
            ERROR_WRITE_WOULD_BLOCK);
  CHECK_EQ(drain_queue(r), kib);
  close(r);
  close(w);
}

TEST(buffer_too_small_keeps_message) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  u8 out[100], in[100];
  fill_pattern(out, sizeof(out), 9);
  CHECK_OK(sa_ipc_send(w, out, sizeof(out), NULL, 0, NULL, 0));
  CHECK_ERR(sa_ipc_recv(r, in, 99, NULL, NULL, 0, NULL, TIMEOUT_IPC_FOREVER),
            ERROR_BUFFER_TOO_SMALL);
  CHECK_ERR(sa_ipc_recv(r, NULL, 0, NULL, NULL, 0, NULL, 0),
            ERROR_BUFFER_TOO_SMALL);
  u64 len = 0;
  CHECK_OK(sa_ipc_recv(r, in, sizeof(in), &len, NULL, 0, NULL, 0));
  CHECK_EQ(len, sizeof(out));
  CHECK_MEM_EQ(in, out, sizeof(out));
  close(r);
  close(w);
}

TEST(queued_data_drains_before_closed) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  for (u64 i = 0; i < 3; i++) {
    CHECK_OK(sa_ipc_send(w, &i, sizeof(i), NULL, 0, NULL, 0));
  }
  close(w);
  for (u64 i = 0; i < 3; i++) {
    u64 v = 99;
    CHECK_OK(sa_ipc_recv(r, &v, sizeof(v), NULL, NULL, 0, NULL,
                         TIMEOUT_IPC_FOREVER));
    CHECK_EQ(v, i);
  }
  CHECK_ERR(sa_ipc_recv(r, NULL, 0, NULL, NULL, 0, NULL, TIMEOUT_IPC_FOREVER),
            ERROR_IPC_CHANNEL_CLOSED);
  CHECK(probe_recv(r, ERROR_IPC_CHANNEL_CLOSED));
  close(r);
}

TEST(send_after_reader_closed) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_OK(sa_ipc_send(w, "x", 1, NULL, 0, NULL, 0));
  close(r);
  CHECK_ERR(sa_ipc_send(w, "y", 1, NULL, 0, NULL, TIMEOUT_IPC_FOREVER),
            ERROR_IPC_CHANNEL_CLOSED);
  CHECK_ERR(sa_ipc_send(w, NULL, 0, NULL, 0, NULL, 0),
            ERROR_IPC_CHANNEL_CLOSED);
  close(w);
}

TEST(wrong_direction_and_type) {
  int r, w, kp;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_kpoll_create(&kp));
  char buf[8];
  CHECK_ERR(sa_ipc_recv(w, buf, sizeof(buf), NULL, NULL, 0, NULL, 0),
            ERROR_OD_HAS_NO_IPC_RECV);
  CHECK_ERR(sa_ipc_send(r, "x", 1, NULL, 0, NULL, 0), ERROR_OD_HAS_NO_IPC_SEND);
  CHECK_ERR(sa_ipc_send(kp, "x", 1, NULL, 0, NULL, 0),
            ERROR_OD_HAS_NO_IPC_SEND);
  CHECK_ERR(sa_ipc_recv(kp, buf, sizeof(buf), NULL, NULL, 0, NULL, 0),
            ERROR_OD_HAS_NO_IPC_RECV);
  int alloc = sa_default_allocator();
  CHECK_ERR(sa_ipc_send(alloc, "x", 1, NULL, 0, NULL, 0),
            ERROR_OD_HAS_NO_IPC_SEND);
  CHECK_ERR(sa_ipc_recv(alloc, buf, sizeof(buf), NULL, NULL, 0, NULL, 0),
            ERROR_OD_HAS_NO_IPC_RECV);
  CHECK(probe_recv(r, ERROR_READ_WOULD_BLOCK));
  close(kp);
  close(r);
  close(w);
}

TEST(invalid_od_numbers) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int closed_r, closed_w;
  REQUIRE_OK(sa_channel(&closed_r, &closed_w));
  close(closed_r);
  close(closed_w);
  const int bad[] = {-1, INT_MIN, INT_MAX, TASK_OD_LIMIT, closed_r, closed_w};
  char buf[8];
  for (u64 i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    CHECK_ERR(sa_ipc_send(bad[i], "x", 1, NULL, 0, NULL, 0), ERROR_INVALID_OD);
    CHECK_ERR(sa_ipc_recv(bad[i], buf, sizeof(buf), NULL, NULL, 0, NULL, 0),
              ERROR_INVALID_OD);
  }
  CHECK(probe_recv(r, ERROR_READ_WOULD_BLOCK));
  CHECK_OK(sa_close(r));
  CHECK_OK(sa_close(w));
}

TEST(timeout_zero_does_not_block) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  char buf[8];
  u64 timeout = 0;
  u64 start = now_ms();
  CHECK_ERR(raw_ipc_recv(r, buf, sizeof(buf), NULL, &timeout),
            ERROR_READ_WOULD_BLOCK);
  CHECK_EQ(timeout, 0);
  static char big[1024];
  fill_queue(w, sizeof(big));
  timeout = 0;
  CHECK_ERR(raw_ipc_send(w, big, sizeof(big), NULL, 0, &timeout),
            ERROR_WRITE_WOULD_BLOCK);
  CHECK_EQ(timeout, 0);
  CHECK_LT(now_ms() - start, 2000);
  close(r);
  close(w);
}

TEST_CASE(timeout_elapses, 0, TEST_NO_STRESS) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  char buf[8];
  u64 timeout = 150;
  u64 start = test_now_ns();
  CHECK_ERR(raw_ipc_recv(r, buf, sizeof(buf), NULL, &timeout), ERROR_TIMEOUT);
  u64 ms = (test_now_ns() - start) / 1000000;
  CHECK_GE(ms, 145);
  CHECK_LE(ms, 2000);
  CHECK_EQ(timeout, 0);

  static char big[1024];
  fill_queue(w, sizeof(big));
  timeout = 150;
  start = test_now_ns();
  CHECK_ERR(raw_ipc_send(w, big, sizeof(big), NULL, 0, &timeout),
            ERROR_TIMEOUT);
  ms = (test_now_ns() - start) / 1000000;
  CHECK_GE(ms, 145);
  CHECK_LE(ms, 2000);
  CHECK_EQ(timeout, 0);
  close(r);
  close(w);
}

struct delayed_send {
  int w;
  u64 delay_ms;
};

static int delayed_sender(void *arg) {
  struct delayed_send *d = arg;
  msleep(d->delay_ms);
  u64 v = 42;
  return ERROR_SUCCESS == sa_ipc_send(d->w, &v, sizeof(v), NULL, 0, NULL,
                                      TIMEOUT_IPC_FOREVER)
             ? 0
             : 1;
}

TEST_CASE(timeout_is_written_back, 0, TEST_NO_STRESS) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  struct delayed_send d = {w, 100};
  int child = test_spawn(delayed_sender, &d);
  u64 v = 0, timeout = 3000;
  CHECK_OK(raw_ipc_recv(r, &v, sizeof(v), NULL, &timeout));
  CHECK_EQ(v, 42);
  CHECK_GT(timeout, 0);
  CHECK_LE(timeout, 3000 - 90);
  CHECK_EQ(test_wait(child, 5000), 0);

  CHECK_OK(sa_ipc_send(w, &v, sizeof(v), NULL, 0, NULL, 0));
  timeout = TIMEOUT_IPC_FOREVER;
  CHECK_OK(raw_ipc_recv(r, &v, sizeof(v), NULL, &timeout));
  CHECK_EQ(timeout, TIMEOUT_IPC_FOREVER);

  REQUIRE_EQ(ipc_control(r, IPC_CONTROL_SET_TIMEOUT,
                         &(struct timespec){.tv_nsec = 500000000}),
             0);
  CHECK_OK(sa_ipc_send(w, &v, sizeof(v), NULL, 0, NULL, 0));
  timeout = TIMEOUT_IPC_DEFAULT;
  CHECK_OK(raw_ipc_recv(r, &v, sizeof(v), NULL, &timeout));
  CHECK_NE(timeout, TIMEOUT_IPC_DEFAULT);
  CHECK_LE(timeout, 500);
  close(r);
  close(w);
}

TEST(ipc_control_nonblock) {
  int r, w, r2;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_dup(r, 0, &r2));
  CHECK_EQ(ipc_control(r, IPC_CONTROL_GETFL, 0), 0);
  CHECK_EQ(ipc_control(r, IPC_CONTROL_SETFL, O_NONBLOCK), 0);
  CHECK_EQ(ipc_control(r, IPC_CONTROL_GETFL, 0), O_NONBLOCK);
  CHECK_EQ(ipc_control(r2, IPC_CONTROL_GETFL, 0), O_NONBLOCK);
  char buf[8];
  u64 start = now_ms();
  CHECK_ERR(sa_ipc_recv(r2, buf, sizeof(buf), NULL, NULL, 0, NULL,
                        TIMEOUT_IPC_DEFAULT),
            ERROR_READ_WOULD_BLOCK);
  CHECK_LT(now_ms() - start, 2000);
  CHECK_OK(sa_ipc_send(w, "a", 1, NULL, 0, NULL, 0));
  CHECK_OK(sa_ipc_recv(r, buf, sizeof(buf), NULL, NULL, 0, NULL,
                       TIMEOUT_IPC_DEFAULT));
  CHECK_EQ(ipc_control(r, IPC_CONTROL_SETFL, 0), 0);
  CHECK_EQ(ipc_control(r2, IPC_CONTROL_GETFL, 0), 0);
  CHECK_EQ(ipc_control(r, 12345, 0), -1);
  close(r2);
  close(r);
  close(w);
}

TEST_CASE(ipc_control_timeout_ms, 0, TEST_NO_STRESS) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_EQ(ipc_control(r, IPC_CONTROL_SET_TIMEOUT,
                         &(struct timespec){.tv_nsec = 100000000}),
             0);
  char buf[8];
  u64 start = now_ms();
  CHECK_ERR(sa_ipc_recv(r, buf, sizeof(buf), NULL, NULL, 0, NULL,
                        TIMEOUT_IPC_DEFAULT),
            ERROR_TIMEOUT);
  u64 ms = now_ms() - start;
  CHECK_GE(ms, 95);
  CHECK_LE(ms, 2000);

  static char big[1024];
  fill_queue(w, sizeof(big));
  REQUIRE_EQ(ipc_control(w, IPC_CONTROL_SET_TIMEOUT,
                         &(struct timespec){.tv_nsec = 100000000}),
             0);
  start = now_ms();
  CHECK_ERR(sa_ipc_send(w, big, sizeof(big), NULL, 0, NULL,
                        TIMEOUT_IPC_DEFAULT),
            ERROR_TIMEOUT);
  ms = now_ms() - start;
  CHECK_GE(ms, 95);
  CHECK_LE(ms, 2000);
  close(r);
  close(w);
}

TEST(ipc_control_getfl_closed_od) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  close(r);
  close(w);
  CHECK_EQ(ipc_control(r, IPC_CONTROL_GETFL, 0), -1);
}

struct bad_range {
  u64 addr;
  u64 length;
};

TEST(send_rejects_bad_user_memory) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  u8 *mapped = half_mapped_pages();
  const struct bad_range bad[] = {
      {0, 16},
      {0xffff800000000000ull, 16},
      {0x0000800000000000ull, 16},
      {0x00007ffffffff000ull, 0x2000},
      {0xfffffffffffff000ull, 0x2000},
      {(u64)mapped + PAGE, 16},
      {(u64)mapped + PAGE - 8, 16},
  };
  for (u64 i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    CHECK_ERR(sa_ipc_send(w, (const void *)bad[i].addr, bad[i].length, NULL, 0,
                          NULL, 0),
              ERROR_INVALID_USER_MEMORY);
  }
  CHECK(probe_recv(r, ERROR_READ_WOULD_BLOCK));

  CHECK_ERR(sa_ipc_send(w, "x", 1, (const int *)0xffff800000000000ull, 1, NULL,
                        0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(sa_ipc_send(w, "x", 1, (const int *)(mapped + PAGE), 1, NULL, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(raw_ipc_send_ts(w, "x", 1, NULL, 0,
                            (struct timespec *)0xffff800000000000ull),
            ERROR_INVALID_USER_MEMORY);
  CHECK(probe_recv(r, ERROR_READ_WOULD_BLOCK));

  CHECK_OK(raw_ipc_send_ts(w, "x", 1, NULL, 0, NULL));
  CHECK_OK(sa_ipc_send(w, NULL, 0, NULL, 0, NULL, 0));
  CHECK_OK(sa_ipc_send(w, mapped + PAGE - 16, 16, NULL, 0, NULL, 0));
  CHECK_EQ(drain_queue(r), 3);
  UNUSED(sa_munmap(mapped, PAGE));
  close(r);
  close(w);
}

TEST(recv_rejects_bad_user_memory) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  u8 *mapped = half_mapped_pages();
  u8 out[64];
  fill_pattern(out, sizeof(out), 3);
  CHECK_OK(sa_ipc_send(w, out, sizeof(out), NULL, 0, NULL, 0));
  const struct bad_range bad[] = {
      {0, 64},
      {0xffff800000000000ull, 64},
      {0x0000800000000000ull, 64},
      {0xfffffffffffff000ull, 0x2000},
      {(u64)mapped + PAGE, 64},
      {(u64)mapped + PAGE - 32, 64},
  };
  for (u64 i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    CHECK_ERR(sa_ipc_recv(r, (void *)bad[i].addr, bad[i].length, NULL, NULL, 0,
                          NULL, 0),
              ERROR_INVALID_USER_MEMORY);
  }
  u8 in[64];
  CHECK_ERR(sa_ipc_recv(r, in, sizeof(in), NULL,
                        (int *)0xffff800000000000ull, 1, NULL, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(raw_ipc_recv_ts(r, in, sizeof(in), NULL,
                            (struct timespec *)0xffff800000000000ull),
            ERROR_INVALID_USER_MEMORY);

  // A buffer running into the hole is fine while the message stops short.
  u8 *edge = mapped + PAGE - 128;
  u64 len = 0;
  CHECK_OK(sa_ipc_recv(r, edge, PAGE, &len, NULL, 0, NULL, 0));
  CHECK_EQ(len, sizeof(out));
  CHECK_MEM_EQ(edge, out, sizeof(out));
  UNUSED(sa_munmap(mapped, PAGE));
  close(r);
  close(w);
}

TEST(recv_into_read_only_mapping_fails) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  void *ro;
  REQUIRE_OK(sa_mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0,
                     &ro));
  u8 out[64];
  fill_pattern(out, sizeof(out), 4);
  CHECK_OK(sa_ipc_send(w, out, sizeof(out), NULL, 0, NULL, 0));
  err_t e = sa_ipc_recv(r, ro, PAGE, NULL, NULL, 0, NULL, 0);
  CHECK_MSG(ERROR_SUCCESS != e, "recv wrote into a PROT_READ mapping");
  if (ERROR_SUCCESS != e) {
    u8 in[64];
    u64 len = 0;
    CHECK_OK(sa_ipc_recv(r, in, sizeof(in), &len, NULL, 0, NULL, 0));
    CHECK_EQ(len, sizeof(out));
  }
  close(r);
  close(w);
}

struct pair {
  int r;
  int w;
  int sync_w;
  int other;
};

static int reader_waits_for_eof(void *arg) {
  struct pair *p = arg;
  close(p->w);
  UNUSED(sa_ipc_send(p->sync_w, "r", 1, NULL, 0, NULL, 0));
  char buf[8];
  err_t e =
      sa_ipc_recv(p->r, buf, sizeof(buf), NULL, NULL, 0, NULL,
                  TIMEOUT_IPC_FOREVER);
  return ERROR_IPC_CHANNEL_CLOSED == e ? 0 : 1;
}

TEST(blocked_reader_wakes_on_writer_close) {
  int sync_r;
  struct pair p;
  REQUIRE_OK(sa_channel(&p.r, &p.w));
  REQUIRE_OK(sa_channel(&sync_r, &p.sync_w));
  int child = test_spawn(reader_waits_for_eof, &p);
  char c;
  REQUIRE_OK(sa_ipc_recv(sync_r, &c, 1, NULL, NULL, 0, NULL, 5000));
  msleep(50);
  CHECK(process_running(child));
  close(p.w);
  CHECK_EQ(test_wait(child, 5000), 0);
  close(p.r);
  close(sync_r);
  close(p.sync_w);
}

static int writer_waits_for_epipe(void *arg) {
  struct pair *p = arg;
  close(p->r);
  fill_queue(p->w, 1024);
  UNUSED(sa_ipc_send(p->sync_w, "w", 1, NULL, 0, NULL, 0));
  static char buf[1024];
  err_t e =
      sa_ipc_send(p->w, buf, sizeof(buf), NULL, 0, NULL, TIMEOUT_IPC_FOREVER);
  return ERROR_IPC_CHANNEL_CLOSED == e ? 0 : 1;
}

TEST(blocked_writer_wakes_on_reader_close) {
  int sync_r;
  struct pair p;
  REQUIRE_OK(sa_channel(&p.r, &p.w));
  REQUIRE_OK(sa_channel(&sync_r, &p.sync_w));
  int child = test_spawn(writer_waits_for_epipe, &p);
  char c;
  REQUIRE_OK(sa_ipc_recv(sync_r, &c, 1, NULL, NULL, 0, NULL, 5000));
  msleep(50);
  CHECK(process_running(child));
  close(p.r);
  CHECK_EQ(test_wait(child, 5000), 0);
  close(p.w);
  close(sync_r);
  close(p.sync_w);
}

static int writer_waits_for_room(void *arg) {
  struct pair *p = arg;
  fill_queue(p->w, 1024);
  UNUSED(sa_ipc_send(p->sync_w, "w", 1, NULL, 0, NULL, 0));
  static char buf[1024];
  return ERROR_SUCCESS == sa_ipc_send(p->w, buf, sizeof(buf), NULL, 0, NULL,
                                      TIMEOUT_IPC_FOREVER)
             ? 0
             : 1;
}

TEST(blocked_writer_wakes_when_reader_drains) {
  int sync_r;
  struct pair p;
  REQUIRE_OK(sa_channel(&p.r, &p.w));
  REQUIRE_OK(sa_channel(&sync_r, &p.sync_w));
  int child = test_spawn(writer_waits_for_room, &p);
  char c;
  REQUIRE_OK(sa_ipc_recv(sync_r, &c, 1, NULL, NULL, 0, NULL, 5000));
  msleep(50);
  CHECK(process_running(child));
  static char buf[1024];
  CHECK_OK(sa_ipc_recv(p.r, buf, sizeof(buf), NULL, NULL, 0, NULL, 0));
  CHECK_EQ(test_wait(child, 5000), 0);
  CHECK_GT(drain_queue(p.r), 0);
  close(p.r);
  close(p.w);
  close(sync_r);
  close(p.sync_w);
}

struct duplex {
  int to_child_r;
  int to_child_w;
  int to_parent_r;
  int to_parent_w;
};

static int echo_child(void *arg) {
  struct duplex *d = arg;
  close(d->to_child_w);
  close(d->to_parent_r);
  static u8 buf[IPC_MAX_MSG_SIZE];
  for (;;) {
    u64 len;
    err_t e = sa_ipc_recv(d->to_child_r, buf, sizeof(buf), &len, NULL, 0, NULL,
                          TIMEOUT_IPC_FOREVER);
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      return 0;
    }
    if (ERROR_SUCCESS != e ||
        ERROR_SUCCESS != sa_ipc_send(d->to_parent_w, buf, len, NULL, 0, NULL,
                                     TIMEOUT_IPC_FOREVER)) {
      return 1;
    }
  }
}

static int spawn_echo(struct duplex *d) {
  REQUIRE_OK(sa_channel(&d->to_child_r, &d->to_child_w));
  REQUIRE_OK(sa_channel(&d->to_parent_r, &d->to_parent_w));
  int child = test_spawn(echo_child, d);
  close(d->to_child_r);
  close(d->to_parent_w);
  return child;
}

static void close_echo(struct duplex *d, int child) {
  close(d->to_child_w);
  CHECK_EQ(test_wait(child, 10000), 0);
  close(d->to_parent_r);
}

TEST(cross_process_ping_pong) {
  struct duplex d;
  int child = spawn_echo(&d);
  static u8 out[4096], in[4096];
  u64 rounds = test_scale(1000);
  for (u64 i = 0; i < rounds; i++) {
    u64 len = (i * 37) % sizeof(out) + 1;
    fill_pattern(out, len, i);
    REQUIRE_OK(sa_ipc_send(d.to_child_w, out, len, NULL, 0, NULL,
                           TIMEOUT_IPC_FOREVER));
    u64 got = 0;
    REQUIRE_OK(sa_ipc_recv(d.to_parent_r, in, sizeof(in), &got, NULL, 0, NULL,
                           5000));
    REQUIRE_EQ(got, len);
    if (!check_pattern(in, got, i)) {
      CHECK_MSG(false, "round %llu corrupted", (unsigned long long)i);
      break;
    }
  }
  close_echo(&d, child);
}

struct call_loop {
  int r;
  int w;
  u64 calls;
};

static int reply_server(void *arg) {
  struct call_loop *c = arg;
  close(c->w);
  for (;;) {
    u64 seq = 0;
    u64 count = 0;
    int reply = -1;
    err_t e = sa_ipc_recv(c->r, &seq, sizeof(seq), NULL, &reply, 1, &count,
                          TIMEOUT_IPC_FOREVER);
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      return 0;
    }
    if (ERROR_SUCCESS != e) {
      test_note("server recv: %s (%d)", error_name(e), e);
      return 1;
    }
    if (1 != count) {
      test_note("server recv: %llu ods", (unsigned long long)count);
      return 1;
    }
    e = sa_ipc_send(reply, &seq, sizeof(seq), NULL, 0, NULL, 0);
    if (ERROR_SUCCESS != e) {
      test_note("server reply %llu: %s (%d)", (unsigned long long)seq,
                error_name(e), e);
      return 2;
    }
    close(reply);
  }
}

static int reply_client(void *arg) {
  struct call_loop *c = arg;
  close(c->r);
  for (u64 i = 0; i < c->calls; i++) {
    int reply;
    err_t e = sa_ipc_call(c->w, &i, sizeof(i), NULL, 0, &reply,
                          TIMEOUT_IPC_FOREVER);
    if (ERROR_SUCCESS != e) {
      test_note("call %llu: %s (%d)", (unsigned long long)i, error_name(e), e);
      return 1;
    }
    u64 got = ~0ull;
    e = sa_ipc_recv(reply, &got, sizeof(got), NULL, NULL, 0, NULL,
                    TIMEOUT_IPC_FOREVER);
    close(reply);
    if (ERROR_SUCCESS != e) {
      test_note("reply to call %llu: %s (%d)", (unsigned long long)i,
                error_name(e), e);
      return 3;
    }
    if (got != i) {
      test_note("reply to call %llu carries %llu", (unsigned long long)i,
                (unsigned long long)got);
      return 4;
    }
  }
  return 0;
}

// The server sends before it closes, so every reply must arrive. A lost one
// is rare enough that far fewer calls stop finding it.
TEST_CASE(call_reply_sent_before_close_arrives, 180000,
          TEST_SERIAL | TEST_NO_STRESS) {
  struct call_loop c = {.calls = 2000000};
  REQUIRE_OK(sa_channel(&c.r, &c.w));
  int server = test_spawn(reply_server, &c);
  int a = test_spawn(reply_client, &c);
  int b = test_spawn(reply_client, &c);
  close(c.r);
  close(c.w);
  CHECK_EQ(test_wait(a, 180000), 0);
  CHECK_EQ(test_wait(b, 180000), 0);
  CHECK_EQ(test_wait(server, 10000), 0);
}

TEST(dup_writer_keeps_send_order) {
  int r, w, w2;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_dup(w, 0, &w2));
  for (u64 i = 0; i < 20; i++) {
    CHECK_OK(sa_ipc_send((i % 3) ? w : w2, &i, sizeof(i), NULL, 0, NULL, 0));
  }
  for (u64 i = 0; i < 20; i++) {
    u64 v = 99;
    CHECK_OK(sa_ipc_recv(r, &v, sizeof(v), NULL, NULL, 0, NULL, 0));
    CHECK_EQ(v, i);
  }
  close(w);
  CHECK(probe_recv(r, ERROR_READ_WOULD_BLOCK));
  close(w2);
  CHECK(probe_recv(r, ERROR_IPC_CHANNEL_CLOSED));
  close(r);
}

struct tagged {
  u32 writer;
  u32 seq;
  u32 length;
};

struct writer_arg {
  int r;
  int w;
  u32 index;
  u32 count;
};

static int tagged_writer(void *arg) {
  struct writer_arg *a = arg;
  close(a->r);
  static u8 buf[sizeof(struct tagged) + 4096];
  u64 state = 0x1234 + a->index;
  for (u32 i = 0; i < a->count; i++) {
    struct tagged t = {a->index, i, (u32)(test_rand(&state) % 4096)};
    memcpy(buf, &t, sizeof(t));
    fill_pattern(buf + sizeof(t), t.length, ((u64)a->index << 32) | i);
    if (ERROR_SUCCESS != sa_ipc_send(a->w, buf, sizeof(t) + t.length, NULL, 0,
                                     NULL, TIMEOUT_IPC_FOREVER)) {
      return 1;
    }
  }
  return 0;
}

TEST_CASE(forked_writers_keep_integrity_and_order, 60000, 0) {
  enum { WRITERS = 4 };
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  u32 count = (u32)test_scale(300);
  int children[WRITERS];
  struct writer_arg args[WRITERS];
  for (u32 i = 0; i < WRITERS; i++) {
    args[i] = (struct writer_arg){r, w, i, count};
    children[i] = test_spawn(tagged_writer, &args[i]);
  }
  close(w);
  u32 next[WRITERS] = {0};
  static u8 buf[sizeof(struct tagged) + 4096];
  u64 total = 0;
  for (;;) {
    u64 len;
    err_t e = sa_ipc_recv(r, buf, sizeof(buf), &len, NULL, 0, NULL, 30000);
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      break;
    }
    REQUIRE_OK(e);
    struct tagged t;
    REQUIRE_GE(len, sizeof(t));
    memcpy(&t, buf, sizeof(t));
    REQUIRE(t.writer < WRITERS);
    CHECK_EQ(t.seq, next[t.writer]);
    next[t.writer] = t.seq + 1;
    CHECK_EQ(len, sizeof(t) + t.length);
    CHECK_MSG(check_pattern(buf + sizeof(t), t.length,
                            ((u64)t.writer << 32) | t.seq),
              "writer %u message %u corrupted", t.writer, t.seq);
    total++;
    if (test_failures() > 5) {
      break;
    }
  }
  CHECK_EQ(total, (u64)WRITERS * count);
  for (u32 i = 0; i < WRITERS; i++) {
    CHECK_EQ(test_wait(children[i], 30000), 0);
  }
  close(r);
}

struct shared_reader {
  int r;
  int w;
  int result_w;
};

static int counting_reader(void *arg) {
  struct shared_reader *s = arg;
  close(s->w);
  u64 result[2] = {0, 0};
  for (;;) {
    u64 v;
    err_t e = sa_ipc_recv(s->r, &v, sizeof(v), NULL, NULL, 0, NULL,
                          TIMEOUT_IPC_FOREVER);
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      break;
    }
    if (ERROR_SUCCESS != e) {
      return 1;
    }
    result[0]++;
    result[1] += v;
  }
  return ERROR_SUCCESS == sa_ipc_send(s->result_w, result, sizeof(result),
                                      NULL, 0, NULL, TIMEOUT_IPC_FOREVER)
             ? 0
             : 1;
}

TEST_CASE(shared_reader_gets_each_message_once, 30000, 0) {
  enum { READERS = 3 };
  struct shared_reader s;
  int result_r;
  REQUIRE_OK(sa_channel(&s.r, &s.w));
  REQUIRE_OK(sa_channel(&result_r, &s.result_w));
  int children[READERS];
  for (int i = 0; i < READERS; i++) {
    children[i] = test_spawn(counting_reader, &s);
  }
  close(s.r);
  u64 n = test_scale(600);
  for (u64 v = 1; v <= n; v++) {
    REQUIRE_OK(sa_ipc_send(s.w, &v, sizeof(v), NULL, 0, NULL, 10000));
  }
  close(s.w);
  u64 count = 0, sum = 0;
  for (int i = 0; i < READERS; i++) {
    u64 result[2];
    REQUIRE_OK(sa_ipc_recv(result_r, result, sizeof(result), NULL, NULL, 0,
                           NULL, 10000));
    count += result[0];
    sum += result[1];
  }
  CHECK_EQ(count, n);
  CHECK_EQ(sum, n * (n + 1) / 2);
  for (int i = 0; i < READERS; i++) {
    CHECK_EQ(test_wait(children[i], 5000), 0);
  }
  close(result_r);
  close(s.result_w);
}

struct holder {
  int r;
  int w;
  int go_r;
  int go_w;
};

static int hold_writer_until_go(void *arg) {
  struct holder *h = arg;
  close(h->r);
  close(h->go_w);
  char c;
  return ERROR_SUCCESS == sa_ipc_recv(h->go_r, &c, 1, NULL, NULL, 0, NULL,
                                      10000)
             ? 0
             : 1;
}

TEST(eof_waits_for_every_writer_copy) {
  struct holder h;
  REQUIRE_OK(sa_channel(&h.r, &h.w));
  REQUIRE_OK(sa_channel(&h.go_r, &h.go_w));
  int child = test_spawn(hold_writer_until_go, &h);
  close(h.w);
  close(h.go_r);
  CHECK(probe_recv(h.r, ERROR_READ_WOULD_BLOCK));
  CHECK_OK(sa_ipc_send(h.go_w, "g", 1, NULL, 0, NULL, 0));
  CHECK_EQ(test_wait(child, 5000), 0);
  CHECK_ERR(sa_ipc_recv(h.r, NULL, 0, NULL, NULL, 0, NULL, 5000),
            ERROR_IPC_CHANNEL_CLOSED);
  close(h.r);
  close(h.go_w);
}

TEST(channel_funder_pays_for_queued_messages) {
  int tiny = small_allocator(6);
  int r, w;
  REQUIRE_OK(sa_channel_from(tiny, &r, &w));
  static u8 big[IPC_MAX_MSG_SIZE];
  CHECK_ERR(sa_ipc_send(w, big, sizeof(big), NULL, 0, NULL, 0),
            ERROR_NO_MEMORY);
  CHECK(probe_recv(r, ERROR_READ_WOULD_BLOCK));
  CHECK_OK(sa_ipc_send(w, "small", 6, NULL, 0, NULL, 0));
  char buf[8];
  CHECK_OK(sa_ipc_recv(r, buf, sizeof(buf), NULL, NULL, 0, NULL, 0));
  CHECK_STR_EQ(buf, "small");
  close(r);
  close(w);
  close(tiny);
}

TEST(channel_creation_runs_out_cleanly) {
  enum { MAX = 4096 };
  static int ods[MAX][2];
  int tiny = small_allocator(8);
  u64 n = 0;
  err_t e = ERROR_SUCCESS;
  for (; n < MAX; n++) {
    if (ERROR_SUCCESS != (e = sa_channel_from(tiny, &ods[n][0], &ods[n][1]))) {
      break;
    }
  }
  CHECK_ERR(e, ERROR_NO_MEMORY);
  CHECK_GT(n, 0);
  for (u64 i = 0; i < n; i++) {
    close(ods[i][0]);
    close(ods[i][1]);
  }
  // Empty slab pages go back to the allocator through a deferred ring.
  u64 start = now_ms();
  err_t sent = ERROR_NO_MEMORY;
  while (ERROR_SUCCESS != sent && now_ms() - start < 2000) {
    int r, w;
    if (ERROR_SUCCESS == (e = sa_channel_from(tiny, &r, &w))) {
      sent = sa_ipc_send(w, "ok", 3, NULL, 0, NULL, 0);
      close(r);
      close(w);
    }
    if (ERROR_SUCCESS != sent) {
      msleep(20);
    }
  }
  CHECK_MSG(ERROR_SUCCESS == sent,
            "allocator still exhausted 2s after its %llu channels closed: "
            "%s (%d)",
            (unsigned long long)n, error_name(ERROR_SUCCESS == e ? sent : e),
            ERROR_SUCCESS == e ? sent : e);
  if (ERROR_SUCCESS == sent) {
    test_note("recovered after %llums",
              (unsigned long long)(now_ms() - start));
  }
  close(tiny);
}

static int recv_once_forever(void *arg) {
  struct pair *p = arg;
  u64 v = 0;
  err_t e = sa_ipc_recv(p->r, &v, sizeof(v), NULL, NULL, 0, NULL,
                        TIMEOUT_IPC_FOREVER);
  return (ERROR_SUCCESS == e && 7 == v) ? 0 : 1;
}

TEST(close_reader_while_thread_blocked_in_recv) {
  struct pair p;
  REQUIRE_OK(sa_channel(&p.r, &p.w));
  struct test_thread t;
  thread_start(&t, recv_once_forever, &p);
  msleep(50);
  CHECK_OK(sa_close(p.r));
  msleep(20);
  u64 v = 7;
  CHECK_OK(sa_ipc_send(p.w, &v, sizeof(v), NULL, 0, NULL, 0));
  CHECK_EQ(thread_join(&t, 5000), 0);
  CHECK_ERR(sa_ipc_send(p.w, &v, sizeof(v), NULL, 0, NULL, 0),
            ERROR_IPC_CHANNEL_CLOSED);
  close(p.w);
}

static int sink(void *arg) {
  struct pair *p = arg;
  close(p->w);
  static u8 buf[IPC_MAX_MSG_SIZE];
  u64 total = 0;
  for (;;) {
    u64 len;
    err_t e = sa_ipc_recv(p->r, buf, sizeof(buf), &len, NULL, 0, NULL,
                          TIMEOUT_IPC_FOREVER);
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      break;
    }
    if (ERROR_SUCCESS != e) {
      return 1;
    }
    total += len;
  }
  return (total == (u64)p->other * IPC_MAX_MSG_SIZE) ? 0 : 2;
}

TEST_CASE(large_message_throughput, 60000, TEST_NO_STRESS) {
  struct pair p;
  REQUIRE_OK(sa_channel(&p.r, &p.w));
  p.other = 8192;
  int child = test_spawn(sink, &p);
  close(p.r);
  static u8 buf[IPC_MAX_MSG_SIZE];
  u64 start = test_now_ns();
  for (int i = 0; i < p.other; i++) {
    REQUIRE_OK(sa_ipc_send(p.w, buf, sizeof(buf), NULL, 0, NULL, 10000));
  }
  close(p.w);
  CHECK_EQ(test_wait(child, 30000), 0);
  u64 ns = test_now_ns() - start;
  u64 bytes = (u64)p.other * IPC_MAX_MSG_SIZE;
  test_metric("throughput_kib_per_s",
              (int64_t)(bytes / 1024 * 1000000000ull / (ns ? ns : 1)));
}

static int wake_reader(void *arg) {
  struct duplex *d = arg;
  close(d->to_child_w);
  close(d->to_parent_r);
  for (;;) {
    u64 v;
    if (ERROR_SUCCESS != sa_ipc_recv(d->to_child_r, &v, sizeof(v), NULL, NULL,
                                     0, NULL, TIMEOUT_IPC_FOREVER)) {
      return 0;
    }
    UNUSED(sa_ipc_send(d->to_parent_w, &v, sizeof(v), NULL, 0, NULL,
                       TIMEOUT_IPC_DEFAULT));
  }
}

// The writer spins rather than blocks, so only the send's own wakeup can
// start the reader before the next timer tick.
TEST_CASE(wake_latency_beats_timer_tick, 60000, TEST_NO_STRESS) {
  enum { ROUNDS = 2000, SLOW_US = 5000 };
  struct duplex d;
  REQUIRE_OK(sa_channel(&d.to_child_r, &d.to_child_w));
  REQUIRE_OK(sa_channel(&d.to_parent_r, &d.to_parent_w));
  int child = test_spawn(wake_reader, &d);
  close(d.to_child_r);
  close(d.to_parent_w);
  u64 slow = 0, max_us = 0;
  for (u64 i = 0; i < ROUNDS; i++) {
    u64 start = test_now_ns();
    REQUIRE_OK(sa_ipc_send(d.to_child_w, &i, sizeof(i), NULL, 0, NULL,
                           TIMEOUT_IPC_DEFAULT));
    for (;;) {
      u64 v;
      if (ERROR_SUCCESS ==
          sa_ipc_recv(d.to_parent_r, &v, sizeof(v), NULL, NULL, 0, NULL, 0)) {
        break;
      }
      if (test_now_ns() - start > 1000000000ull) {
        CHECK_MSG(false, "no answer within 1s at round %llu",
                  (unsigned long long)i);
        i = ROUNDS;
        break;
      }
    }
    u64 us = (test_now_ns() - start) / 1000;
    max_us = us > max_us ? us : max_us;
    slow += us >= SLOW_US;
  }
  close(d.to_child_w);
  CHECK_EQ(test_wait(child, 5000), 0);
  close(d.to_parent_r);
  test_metric("wake_max_us", (int64_t)max_us);
  CHECK_MSG(slow * 100 <= ROUNDS, "%llu of %d wakeups took >= %dus",
            (unsigned long long)slow, ROUNDS, SLOW_US);
}

static u64 min3(const u64 *v) {
  u64 m = v[0] < v[1] ? v[0] : v[1];
  return m < v[2] ? m : v[2];
}

TEST_CASE(channel_churn_cost_does_not_grow, 60000, TEST_NO_STRESS) {
  enum { BLOCKS = 10, PER_BLOCK = 1000 };
  u64 block_ns[BLOCKS];
  for (int b = 0; b < BLOCKS; b++) {
    u64 start = test_now_ns();
    for (int i = 0; i < PER_BLOCK; i++) {
      int r, w;
      REQUIRE_OK(sa_channel(&r, &w));
      REQUIRE_OK(sa_ipc_send(w, &i, sizeof(i), NULL, 0, NULL, 0));
      int v;
      REQUIRE_OK(sa_ipc_recv(r, &v, sizeof(v), NULL, NULL, 0, NULL, 0));
      close(w);
      close(r);
    }
    block_ns[b] = test_now_ns() - start;
  }
  u64 early = min3(block_ns), late = min3(block_ns + BLOCKS - 3);
  test_metric("channel_churn_ns", (int64_t)(early / PER_BLOCK));
  CHECK_MSG(late <= 3 * early, "late blocks %lluns vs early %lluns",
            (unsigned long long)late, (unsigned long long)early);
}
