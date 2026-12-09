// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "report.h"
#include <stdio.h>

const char *test_status_word(uint32_t status) {
  switch (status) {
  case TEST_STATUS_PASS:
    return "PASS";
  case TEST_STATUS_FAIL:
    return "FAIL";
  case TEST_STATUS_SKIP:
    return "SKIP";
  case TEST_STATUS_CRASH:
    return "CRASH";
  case TEST_STATUS_TIMEOUT:
    return "TIMEOUT";
  }
  return "UNKNOWN";
}

static const char *signal_word(int code) {
  switch (code - 128) {
  case 4:
    return "SIGILL";
  case 5:
    return "SIGTRAP";
  case 8:
    return "SIGFPE";
  case 9:
    return "SIGKILL";
  case 11:
    return "SIGSEGV";
  }
  return NULL;
}

static void format_duration(int64_t ns, char *buf, size_t size) {
  if (ns < 10000) {
    snprintf(buf, size, "%lldns", (long long)ns);
  } else if (ns < 10000000) {
    snprintf(buf, size, "%lldus", (long long)(ns / 1000));
  } else {
    snprintf(buf, size, "%lldms", (long long)(ns / 1000000));
  }
}

size_t test_report_format(const struct test_report *r, char *buf,
                          size_t size) {
  int n = 0;
  char duration[32];
  switch (r->kind) {
  case TEST_REPORT_BEGIN:
    n = snprintf(buf, size, "TEST    %s\n", r->test);
    break;
  case TEST_REPORT_CHECK:
    n = snprintf(buf, size, "CHECK   %s %s:%u: %s\n", r->test, r->key,
                 (unsigned)r->line, r->text);
    break;
  case TEST_REPORT_NOTE:
    n = snprintf(buf, size, "NOTE    %s %s\n", r->test, r->text);
    break;
  case TEST_REPORT_METRIC:
    n = snprintf(buf, size, "METRIC  %s %s=%lld%s%s\n", r->test, r->key,
                 (long long)r->value, r->text[0] ? " " : "", r->text);
    break;
  case TEST_REPORT_LEAK:
    n = snprintf(buf, size, "LEAK    %s %s=%+lld\n", r->test, r->key,
                 (long long)r->value);
    break;
  case TEST_REPORT_RESULT: {
    format_duration(r->value, duration, sizeof(duration));
    const char *word = test_status_word(r->status);
    if (TEST_STATUS_CRASH == r->status) {
      const char *sig = signal_word(r->code);
      if (sig) {
        n = snprintf(buf, size, "%-7s %s %s exit=%d %s\n", word, r->test, sig,
                     (int)r->code, duration);
      } else {
        n = snprintf(buf, size, "%-7s %s exit=%d %s%s%s\n", word, r->test,
                     (int)r->code, duration, r->text[0] ? " " : "", r->text);
      }
    } else {
      n = snprintf(buf, size, "%-7s %s %s%s%s\n", word, r->test, duration,
                   r->text[0] ? " " : "", r->text);
    }
    break;
  }
  case TEST_REPORT_END:
    n = snprintf(buf, size, "SUITE   %s %s\n", r->test, r->text);
    break;
  default:
    n = snprintf(buf, size, "NOTE    %s unknown report kind %u\n", r->test,
                 (unsigned)r->kind);
    break;
  }
  if (n < 0) {
    return 0;
  }
  if ((size_t)n >= size) {
    buf[size - 2] = '\n';
    buf[size - 1] = '\0';
    return size - 1;
  }
  return (size_t)n;
}

void test_counts_add(struct test_counts *counts, const struct test_report *r) {
  if (TEST_REPORT_LEAK == r->kind) {
    counts->leak++;
    return;
  }
  if (TEST_REPORT_RESULT != r->kind) {
    return;
  }
  switch (r->status) {
  case TEST_STATUS_PASS:
    counts->pass++;
    break;
  case TEST_STATUS_FAIL:
    counts->fail++;
    break;
  case TEST_STATUS_SKIP:
    counts->skip++;
    break;
  case TEST_STATUS_CRASH:
    counts->crash++;
    break;
  case TEST_STATUS_TIMEOUT:
    counts->timeout++;
    break;
  }
}
