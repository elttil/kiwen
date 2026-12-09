// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef TEST_REPORT_H
#define TEST_REPORT_H
#include <stddef.h>
#include <stdint.h>

// Fixed od in every test binary that /test/run starts. High so that tests
// probing the lowest-free-od rule see the low numbers unused.
#define TEST_REPORT_OD 50

enum test_report_kind {
  TEST_REPORT_BEGIN = 1,
  TEST_REPORT_CHECK,
  TEST_REPORT_NOTE,
  TEST_REPORT_METRIC,
  TEST_REPORT_LEAK,
  TEST_REPORT_RESULT,
  TEST_REPORT_END,
};

enum test_status {
  TEST_STATUS_PASS = 1,
  TEST_STATUS_FAIL,
  TEST_STATUS_SKIP,
  TEST_STATUS_CRASH,
  TEST_STATUS_TIMEOUT,
};

// The wire format between a test binary and /test/run; both are built from
// this header in the same tree.
struct test_report {
  uint32_t kind;
  uint32_t status;
  int32_t code;
  uint32_t line;
  int64_t value;
  char test[96];
  char key[48];
  char text[192];
};

struct test_counts {
  uint32_t pass;
  uint32_t fail;
  uint32_t skip;
  uint32_t crash;
  uint32_t timeout;
  uint32_t leak;
};

const char *test_status_word(uint32_t status);

// One line, newline included, of the protocol test.sh parses.
size_t test_report_format(const struct test_report *r, char *buf,
                          size_t size);

void test_counts_add(struct test_counts *counts, const struct test_report *r);

#endif // TEST_REPORT_H
