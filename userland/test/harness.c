// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "harness.h"
#include <errno.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __salsola__
#include <signal.h>
#include <sys/tsc.h>
#include <sys/usage.h>
#include <sys/wait.h>
#else
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#endif

extern const struct test_case __start_test_cases[];
extern const struct test_case __stop_test_cases[];

#define TEST_EXIT_FAILED 1
#define TEST_EXIT_SKIPPED 77
#define MAX_JOBS 16

static const char *suite = "test";
static bool use_report_od;
static bool no_fork;
static bool no_leak;
static bool stressing;
static uint64_t stress_factor = 10;
static uint32_t jobs = 1;
static uint32_t timeout_scale = 1;
static uint64_t global_seed;
static const char **filters;
static int filter_count;

// Per test, in whichever process runs the body.
static const struct test_case *current;
static uint32_t failures;
static uint32_t instance;
static uint64_t seed;
static jmp_buf abort_jump;
static bool abort_armed;
static bool in_spawned_child;

static void full_name(const struct test_case *c, char *buf, size_t size) {
  snprintf(buf, size, "%s.%s", suite, c ? c->name : "-");
}

static void emit(struct test_report *r) {
#ifdef __salsola__
  if (use_report_od) {
    err_t e = sa_ipc_send(TEST_REPORT_OD, r, sizeof(*r), NULL, 0, NULL,
                          TIMEOUT_IPC_FOREVER);
    if (ERROR_SUCCESS == e) {
      return;
    }
  }
#endif
  char line[512];
  size_t n = test_report_format(r, line, sizeof(line));
  // One write per line, so concurrent tests interleave only whole lines.
  ssize_t unused = write(1, line, n);
  (void)unused;
}

static void report_init(struct test_report *r, uint32_t kind) {
  memset(r, 0, sizeof(*r));
  r->kind = kind;
  full_name(current, r->test, sizeof(r->test));
}

static const char *short_file(const char *file) {
  const char *slash = strrchr(file, '/');
  return slash ? slash + 1 : file;
}

void test_check_fail(const char *file, int line, const char *fmt, ...) {
  failures++;
  struct test_report r;
  report_init(&r, TEST_REPORT_CHECK);
  snprintf(r.key, sizeof(r.key), "%s", short_file(file));
  r.line = (uint32_t)line;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(r.text, sizeof(r.text), fmt, ap);
  va_end(ap);
  emit(&r);
}

uint32_t test_failures(void) {
  return failures;
}

void test_abort(void) {
  if (in_spawned_child) {
    exit(TEST_CHILD_FAILED);
  }
  if (abort_armed) {
    longjmp(abort_jump, 1);
  }
  exit(TEST_EXIT_FAILED);
}

void test_note(const char *fmt, ...) {
  struct test_report r;
  report_init(&r, TEST_REPORT_NOTE);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(r.text, sizeof(r.text), fmt, ap);
  va_end(ap);
  emit(&r);
}

void test_skip(const char *fmt, ...) {
  struct test_report r;
  report_init(&r, TEST_REPORT_NOTE);
  int n = snprintf(r.text, sizeof(r.text), "skipped: ");
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(r.text + n, sizeof(r.text) - (size_t)n, fmt, ap);
  va_end(ap);
  emit(&r);
  if (in_spawned_child) {
    exit(TEST_CHILD_FAILED);
  }
  if (abort_armed) {
    longjmp(abort_jump, 2);
  }
  exit(TEST_EXIT_SKIPPED);
}

void test_metric(const char *key, int64_t value) {
  if (stressing || instance != 0) {
    return;
  }
  struct test_report r;
  report_init(&r, TEST_REPORT_METRIC);
  snprintf(r.key, sizeof(r.key), "%s", key);
  r.value = value;
  emit(&r);
}

uint64_t test_now_ns(void) {
#ifdef __salsola__
  static uint64_t mhz;
  if (0 == mhz) {
    mhz = tsc_mhz_cached();
    if (0 == mhz) {
      mhz = 1;
    }
  }
  uint64_t c = rdtsc_cycles();
  // Split so the multiply cannot overflow for any realistic uptime.
  return (c / mhz) * 1000 + ((c % mhz) * 1000) / mhz;
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

uint64_t test_scale(uint64_t normal) {
  return stressing ? normal * stress_factor : normal;
}

bool test_stressing(void) {
  return stressing;
}

uint32_t test_instance(void) {
  return instance;
}

uint64_t test_seed(void) {
  return seed;
}

uint64_t test_rand(uint64_t *state) {
  // splitmix64
  uint64_t z = (*state += 0x9e3779b97f4a7c15ull);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
  return z ^ (z >> 31);
}

static uint64_t hash_name(uint64_t h, const char *s) {
  for (; *s; s++) {
    h = (h ^ (uint8_t)*s) * 0x100000001b3ull;
  }
  return h;
}

#ifdef __salsola__
static int mounted_od(const char *prefix) {
  int od;
  const char *remainder;
  if (-1 == mount_table_resolve(prefix, &od, &remainder) ||
      '\0' != *remainder) {
    return -1;
  }
  return od;
}

int test_system_info_od(void) {
  return mounted_od("/sys/usage");
}
#endif

// --- processes, behind the one difference between Salsola and the host ---

struct child {
  bool live;
  int code;
#ifdef __salsola__
  int od;
#else
  pid_t pid;
#endif
};

static void sleep_ms(uint64_t ms) {
#ifdef __salsola__
  msleep(ms);
#else
  usleep((useconds_t)(ms * 1000));
#endif
}

static bool child_start(struct child *ch, uint32_t which);

static bool child_poll(struct child *ch) {
#ifdef __salsola__
  uint8_t code = 0;
  err_t e = waitod_nohang(ch->od, &code, NULL);
  if (ERROR_WAITOD_WOULD_BLOCK == e) {
    return false;
  }
  ch->code = (ERROR_SUCCESS == e) ? code : 255;
  close(ch->od);
#else
  int status = 0;
  pid_t r = waitpid(ch->pid, &status, WNOHANG);
  if (0 == r) {
    return false;
  }
  if (r < 0) {
    ch->code = 255;
  } else if (WIFEXITED(status)) {
    ch->code = WEXITSTATUS(status);
  } else {
    ch->code = 128 + WTERMSIG(status);
  }
#endif
  ch->live = false;
  return true;
}

#define KILL_GRACE_MS 3000

// False if the child outlived its kill and was abandoned; a blocking wait
// on it would hang the harness with it.
static bool child_kill(struct child *ch) {
#ifdef __salsola__
  UNUSED(sa_process_kill(ch->od));
#else
  kill(ch->pid, SIGKILL);
#endif
  uint64_t deadline = test_now_ns() + KILL_GRACE_MS * 1000000ull;
  while (!child_poll(ch)) {
    if (test_now_ns() > deadline) {
#ifdef __salsola__
      close(ch->od);
#endif
      ch->live = false;
      return false;
    }
    sleep_ms(1);
  }
  return true;
}

static void run_body(const struct test_case *c, uint32_t which) {
  current = c;
  failures = 0;
  instance = which;
  seed = hash_name(global_seed ^ (0x51ed * (uint64_t)(which + 1)), c->name);
  abort_armed = false;
}

__attribute__((noreturn)) static void child_main(const struct test_case *c,
                                                 uint32_t which) {
  run_body(c, which);
  c->fn();
  exit(failures ? TEST_EXIT_FAILED : 0);
}

static bool child_start(struct child *ch, uint32_t which) {
  fflush(NULL);
#ifdef __salsola__
  int od = -1;
  pid_t pid = fork_handle(&od);
  if (-1 == pid) {
    return false;
  }
  if (0 == pid) {
    child_main(current, which);
  }
  ch->od = od;
#else
  pid_t pid = fork();
  if (-1 == pid) {
    return false;
  }
  if (0 == pid) {
    child_main(current, which);
  }
  ch->pid = pid;
#endif
  ch->live = true;
  ch->code = 0;
  return true;
}

int test_spawn(int (*fn)(void *), void *arg) {
  fflush(NULL);
#ifdef __salsola__
  int od = -1;
  pid_t pid = fork_handle(&od);
#else
  pid_t pid = fork();
  int od = pid;
#endif
  if (-1 == pid) {
    test_check_fail(__FILE__, __LINE__,
                    "test_spawn: fork failed: %s (errno %d)", strerror(errno),
                    errno);
    test_abort();
  }
  if (0 == pid) {
    in_spawned_child = true;
    abort_armed = false;
    uint32_t before = failures;
    int code = fn(arg);
    exit(failures > before ? TEST_CHILD_FAILED : code);
  }
  return od;
}

int test_wait(int process, uint64_t timeout_ms) {
  struct child ch;
  ch.live = true;
  ch.code = 0;
#ifdef __salsola__
  ch.od = process;
#else
  ch.pid = process;
#endif
  uint64_t deadline = test_now_ns() + timeout_ms * 1000000ull;
  while (!child_poll(&ch)) {
    if (test_now_ns() > deadline) {
      if (!child_kill(&ch)) {
        test_note("test_wait: child outlived SIGKILL by %ums, abandoned",
                  KILL_GRACE_MS);
      }
      return -1;
    }
    sleep_ms(1);
  }
  // Its own CHECK lines are already out; this makes the parent fail too.
  if (TEST_CHILD_FAILED == ch.code) {
    failures++;
  }
  return ch.code;
}

// --- leak sampling ---

struct usage_sample {
  bool valid;
  int64_t free_frames;
  int64_t kheap_pages;
  int64_t live_objects;
  int64_t task_count;
};

static bool leak_sampling(void) {
#ifdef __salsola__
  return !no_leak && 1 == jobs && test_system_info_od() >= 0;
#else
  return false;
#endif
}

static void sample(struct usage_sample *s) {
  s->valid = false;
#ifdef __salsola__
  struct usage_system u;
  if (ERROR_SUCCESS != sa_system_usage(test_system_info_od(), &u)) {
    return;
  }
  s->valid = true;
  // The page-table pool caches released tables' frames for reuse.
  s->free_frames = (int64_t)(u.free_frames + u.page_table_bytes / 4096);
  s->kheap_pages = (int64_t)u.kheap_pages;
  s->live_objects = (int64_t)u.live_objects;
  s->task_count = (int64_t)u.task_count;
#endif
}

// Slack for what the rest of the system does meanwhile: filesystem caches
// and slab growth that is kept.
#define LEAK_FRAME_SLACK 64
#define LEAK_KHEAP_SLACK 16

static bool leaked(const struct usage_sample *a, const struct usage_sample *b) {
  return b->live_objects > a->live_objects || b->task_count > a->task_count ||
         a->free_frames - b->free_frames > LEAK_FRAME_SLACK ||
         b->kheap_pages - a->kheap_pages > LEAK_KHEAP_SLACK;
}

static void report_leak(const char *key, int64_t delta) {
  struct test_report r;
  report_init(&r, TEST_REPORT_LEAK);
  snprintf(r.key, sizeof(r.key), "%s", key);
  r.value = delta;
  emit(&r);
}

static uint32_t check_leaks(const struct usage_sample *before) {
  struct usage_sample after;
  // Teardown is partly deferred (reaping, TLB retirement), so give it time.
  for (int attempt = 0; attempt < 5; attempt++) {
    sample(&after);
    if (!after.valid || !leaked(before, &after)) {
      return 0;
    }
    sleep_ms(20 << attempt);
  }
  uint32_t n = 0;
  if (after.live_objects > before->live_objects) {
    report_leak("live_objects", after.live_objects - before->live_objects);
    n++;
  }
  if (after.task_count > before->task_count) {
    report_leak("task_count", after.task_count - before->task_count);
    n++;
  }
  if (before->free_frames - after.free_frames > LEAK_FRAME_SLACK) {
    report_leak("frames", before->free_frames - after.free_frames);
    n++;
  }
  if (after.kheap_pages - before->kheap_pages > LEAK_KHEAP_SLACK) {
    report_leak("kheap_pages", after.kheap_pages - before->kheap_pages);
    n++;
  }
  return n;
}

// --- running ---

static struct test_counts totals;

static uint32_t status_from_code(int code) {
  if (0 == code) {
    return TEST_STATUS_PASS;
  }
  if (TEST_EXIT_FAILED == code) {
    return TEST_STATUS_FAIL;
  }
  if (TEST_EXIT_SKIPPED == code) {
    return TEST_STATUS_SKIP;
  }
  return TEST_STATUS_CRASH;
}

// Worse statuses win when instances disagree.
static uint32_t status_rank(uint32_t s) {
  switch (s) {
  case TEST_STATUS_SKIP:
    return 0;
  case TEST_STATUS_PASS:
    return 1;
  case TEST_STATUS_FAIL:
    return 2;
  case TEST_STATUS_CRASH:
    return 3;
  case TEST_STATUS_TIMEOUT:
    return 4;
  }
  return 5;
}

static void run_in_process(const struct test_case *c, uint32_t *status) {
  run_body(c, 0);
  abort_armed = true;
  int jumped = setjmp(abort_jump);
  if (0 == jumped) {
    c->fn();
  }
  abort_armed = false;
  if (2 == jumped) {
    *status = TEST_STATUS_SKIP;
  } else {
    *status = failures ? TEST_STATUS_FAIL : TEST_STATUS_PASS;
  }
}

static void run_case(const struct test_case *c) {
  current = c;
  struct test_report r;
  report_init(&r, TEST_REPORT_BEGIN);
  emit(&r);

  struct usage_sample before = {0};
  bool sampling = leak_sampling() && !no_fork;
  if (sampling) {
    sample(&before);
  }

  uint32_t status = TEST_STATUS_PASS;
  int worst_code = 0;
  const char *why = "";
  uint64_t start = test_now_ns();

  if (no_fork) {
    run_in_process(c, &status);
  } else {
    uint32_t n = (c->flags & TEST_SERIAL) ? 1 : jobs;
    struct child children[MAX_JOBS];
    uint32_t started = 0;
    for (; started < n; started++) {
      if (!child_start(&children[started], started)) {
        status = TEST_STATUS_CRASH;
        worst_code = 255;
        why = "fork failed";
        break;
      }
    }
    uint64_t timeout_ms =
        (c->timeout_ms ? c->timeout_ms : TEST_DEFAULT_TIMEOUT_MS) *
        timeout_scale * (stressing ? stress_factor : 1);
    uint64_t deadline = start + timeout_ms * 1000000ull;
    bool timed_out = false;
    for (;;) {
      bool any_live = false;
      for (uint32_t i = 0; i < started; i++) {
        if (children[i].live && !child_poll(&children[i])) {
          any_live = true;
        }
      }
      if (!any_live) {
        break;
      }
      if (test_now_ns() > deadline) {
        timed_out = true;
        for (uint32_t i = 0; i < started; i++) {
          if (children[i].live && !child_kill(&children[i])) {
            why = "outlived SIGKILL, abandoned";
          }
        }
        break;
      }
      sleep_ms(1);
    }
    if (timed_out) {
      status = TEST_STATUS_TIMEOUT;
    } else {
      for (uint32_t i = 0; i < started; i++) {
        uint32_t s = status_from_code(children[i].code);
        if (status_rank(s) > status_rank(status) ||
            (0 == i && TEST_STATUS_SKIP == s)) {
          status = s;
          worst_code = children[i].code;
        }
      }
    }
  }

  uint64_t elapsed = test_now_ns() - start;
  current = c;
  if (sampling && before.valid && TEST_STATUS_PASS == status) {
    totals.leak += check_leaks(&before);
  }

  report_init(&r, TEST_REPORT_RESULT);
  r.status = status;
  r.code = worst_code;
  r.value = (int64_t)elapsed;
  snprintf(r.text, sizeof(r.text), "%s", why);
  emit(&r);
  test_counts_add(&totals, &r);
}

static bool glob_match(const char *p, const char *s) {
  if ('\0' == *p) {
    return '\0' == *s;
  }
  if ('*' == *p) {
    for (;; s++) {
      if (glob_match(p + 1, s)) {
        return true;
      }
      if ('\0' == *s) {
        return false;
      }
    }
  }
  return *p == *s && glob_match(p + 1, s + 1);
}

static bool selected(const struct test_case *c) {
  char name[128];
  full_name(c, name, sizeof(name));
  if (c->flags & TEST_EXPLICIT) {
    for (int i = 0; i < filter_count; i++) {
      if (0 == strcmp(filters[i], name)) {
        return true;
      }
    }
    return false;
  }
  if ((c->flags & TEST_STRESS_ONLY) && !stressing) {
    return false;
  }
  if ((c->flags & TEST_NO_STRESS) && stressing) {
    return false;
  }
  if (0 == filter_count) {
    return true;
  }
  for (int i = 0; i < filter_count; i++) {
    if (0 == strcmp(filters[i], suite) || glob_match(filters[i], name)) {
      return true;
    }
  }
  return false;
}

static int case_order(const void *a, const void *b) {
  const struct test_case *x = *(const struct test_case *const *)a;
  const struct test_case *y = *(const struct test_case *const *)b;
  int f = strcmp(x->file, y->file);
  return f ? f : x->line - y->line;
}

static void usage(void) {
  fprintf(stderr,
          "usage: %s [--stress[=factor]] [--jobs=n] [--seed=n] [--no-fork] "
          "[--no-leak] [--timeout-scale=n] [--list] [filter...]\n",
          suite);
}

int main(int argc, char **argv) {
  const char *slash = strrchr(argv[0], '/');
  suite = slash ? slash + 1 : argv[0];
  bool list = false;
  bool seeded = false;
  filters = calloc(argc, sizeof(*filters));
  if (!filters) {
    return 2;
  }
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (0 == strcmp(a, "--report")) {
      use_report_od = true;
    } else if (0 == strcmp(a, "--stress")) {
      stressing = true;
    } else if (0 == strncmp(a, "--stress=", 9)) {
      stressing = true;
      stress_factor = strtoull(a + 9, NULL, 10);
      stress_factor = stress_factor ? stress_factor : 1;
    } else if (0 == strncmp(a, "--jobs=", 7)) {
      jobs = (uint32_t)strtoul(a + 7, NULL, 10);
      jobs = jobs < 1 ? 1 : jobs > MAX_JOBS ? MAX_JOBS : jobs;
    } else if (0 == strncmp(a, "--seed=", 7)) {
      global_seed = strtoull(a + 7, NULL, 0);
      seeded = true;
    } else if (0 == strncmp(a, "--timeout-scale=", 16)) {
      timeout_scale = (uint32_t)strtoul(a + 16, NULL, 10);
      timeout_scale = timeout_scale ? timeout_scale : 1;
    } else if (0 == strcmp(a, "--no-fork")) {
      no_fork = true;
    } else if (0 == strcmp(a, "--no-leak")) {
      no_leak = true;
    } else if (0 == strcmp(a, "--list")) {
      list = true;
    } else if ('-' == a[0]) {
      usage();
      return 2;
    } else {
      filters[filter_count++] = a;
    }
  }
  if (!seeded) {
    global_seed = test_now_ns();
  }

  size_t count = (size_t)(__stop_test_cases - __start_test_cases);
  const struct test_case **cases = malloc((count + 1) * sizeof(*cases));
  if (!cases) {
    return 2;
  }
  for (size_t i = 0; i < count; i++) {
    cases[i] = &__start_test_cases[i];
  }
  qsort(cases, count, sizeof(*cases), case_order);

  if (list) {
    for (size_t i = 0; i < count; i++) {
      printf("%s.%s\n", suite, cases[i]->name);
    }
    return 0;
  }

  current = NULL;
  test_note("seed=0x%llx jobs=%u%s", (unsigned long long)global_seed,
            (unsigned)jobs, stressing ? " stress" : "");

  for (size_t i = 0; i < count; i++) {
    if (selected(cases[i])) {
      run_case(cases[i]);
    }
  }

  current = NULL;
  struct test_report r;
  report_init(&r, TEST_REPORT_END);
  snprintf(r.test, sizeof(r.test), "%s", suite);
  snprintf(r.text, sizeof(r.text),
           "pass=%u fail=%u crash=%u timeout=%u skip=%u leak=%u", totals.pass,
           totals.fail, totals.crash, totals.timeout, totals.skip, totals.leak);
  emit(&r);
  free(cases);
  return (totals.fail || totals.crash || totals.timeout) ? 1 : 0;
}
