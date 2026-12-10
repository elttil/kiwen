// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// A timeout too large to add to the clock is still a long wait.
#include <sys/wait.h>
#include <unistd.h>

#include "harness.h"
#include "thread.h"

enum { BY_FUTEX, BY_MSLEEP, BY_RECV, BY_SEND };

struct long_wait {
  int how;
  u64 timeout_ms;
};

#define EXIT_RETURNED_EARLY 3

static int wait_long(void *arg) {
  struct long_wait *w = arg;
  static u32 word;
  char byte = 0;
  int reader, writer;
  switch (w->how) {
  case BY_FUTEX:
    UNUSED(futex_wait(&word, 0, FUTEX_MS(w->timeout_ms)));
    break;
  case BY_MSLEEP:
    msleep(w->timeout_ms);
    break;
  case BY_RECV:
    if (ERROR_SUCCESS != sa_channel(&reader, &writer)) {
      return 4;
    }
    UNUSED(sa_ipc_recv(reader, &byte, 1, NULL, NULL, 0, NULL, w->timeout_ms));
    break;
  case BY_SEND:
    if (ERROR_SUCCESS != sa_channel(&reader, &writer)) {
      return 4;
    }
    // Fill the queue without waiting, then wait for room nobody makes.
    while (ERROR_SUCCESS == sa_ipc_send(writer, &byte, 1, NULL, 0, NULL, 0)) {
    }
    UNUSED(sa_ipc_send(writer, &byte, 1, NULL, 0, NULL, w->timeout_ms));
    break;
  }
  return EXIT_RETURNED_EARLY;
}

TEST_CASE(huge_finite_timeouts_do_not_expire_at_once, 30000, 0) {
  static const char *const names[] = {"futex_wait", "msleep", "ipc_recv",
                                      "ipc_send"};
  static const u64 timeouts[] = {
      (u64)-2,
      (u64)-1000,
      (u64)1 << 63,
      ((u64)1 << 63) - 1,
  };
  for (int how = BY_FUTEX; how <= BY_SEND; how++) {
    for (size_t t = 0; t < sizeof(timeouts) / sizeof(timeouts[0]); t++) {
      struct long_wait w = {how, timeouts[t]};
      int code = test_wait(test_spawn(wait_long, &w), 400);
      CHECK_MSG(-1 == code,
                "%s with timeout 0x%llx returned within 400 ms (exit %d)",
                names[how], (unsigned long long)timeouts[t], code);
    }
  }
}
