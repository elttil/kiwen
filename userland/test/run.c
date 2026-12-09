// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uptime.h>
#include <sys/usage.h>
#include <sys/wait.h>
#include <unistd.h>

#include "report.h"

#define MAX_BINARIES 64
#define MAX_IN_FLIGHT 16
#define IDLE_LIMIT_MS 120000

// Each binary's budget, minted from the runner's own allocator.
#define BINARY_VIRTUAL_LIMIT ((u64)8 << 30)
#define BINARY_RESIDENT_FRAMES (((u64)1 << 30) / 4096)

struct binary {
  char name[256];
  char path[320];
  int reader;
  int process;
  bool started;
  bool done;
  u64 last_message_ms;
  char in_flight[MAX_IN_FLIGHT][96];
  int in_flight_count;
  bool ended;
};

static struct binary binaries[MAX_BINARIES];
static int binary_count;
static struct test_counts totals;

static const char *dir = "/test";
static const char **pass_args;
static int pass_count;
static const char **filters;
static int filter_count;
static bool parallel;
static bool stressing;
static u64 idle_limit_ms = IDLE_LIMIT_MS;

// Every line printed, kept for the replay at the end.
static char *record;
static size_t record_length;
static size_t record_capacity;

static void emit_line(const char *line, size_t n) {
  UNUSED(write(1, line, n));
  if (record_length + n > record_capacity) {
    size_t capacity = record_capacity ? record_capacity * 2 : 65536;
    while (capacity < record_length + n) {
      capacity *= 2;
    }
    char *grown = realloc(record, capacity);
    if (!grown) {
      return;
    }
    record = grown;
    record_capacity = capacity;
  }
  memcpy(record + record_length, line, n);
  record_length += n;
}

static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  if (n <= 0) {
    return;
  }
  if (n >= (int)sizeof(line)) {
    n = sizeof(line) - 1;
  }
  emit_line(line, (size_t)n);
}

static void print_report(const struct test_report *r) {
  char line[512];
  size_t n = test_report_format(r, line, sizeof(line));
  emit_line(line, n);
}

// The kernel's own console output interleaves with ours byte by byte, so
// the live lines can be garbled; by now nothing is left running to fault.
static void replay(void) {
  UNUSED(write(1, "=== RESULTS BEGIN ===\n", 22));
  size_t start = 0;
  for (size_t i = 0; i < record_length; i++) {
    if ('\n' == record[i]) {
      UNUSED(write(1, record + start, i + 1 - start));
      start = i + 1;
    }
  }
  UNUSED(write(1, "=== RESULTS END ===\n", 20));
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

// A filter names a binary by everything before its first '.'.
static bool binary_selected(const char *name) {
  if (0 == filter_count) {
    return true;
  }
  for (int i = 0; i < filter_count; i++) {
    char head[64];
    const char *dot = strchr(filters[i], '.');
    size_t len = dot ? (size_t)(dot - filters[i]) : strlen(filters[i]);
    if (len >= sizeof(head)) {
      continue;
    }
    memcpy(head, filters[i], len);
    head[len] = '\0';
    if (glob_match(head, name)) {
      return true;
    }
  }
  return false;
}

static int name_order(const void *a, const void *b) {
  return strcmp(((const struct binary *)a)->name,
                ((const struct binary *)b)->name);
}

static bool discover(void) {
  DIR *d = opendir(dir);
  if (!d) {
    out("NOTE    run cannot open %s: %s (errno %d)\n", dir, strerror(errno),
        errno);
    return false;
  }
  struct dirent *e;
  while ((e = readdir(d)) && binary_count < MAX_BINARIES) {
    if ('.' == e->d_name[0] || 0 == strcmp(e->d_name, "run") ||
        0 == strcmp(e->d_name, "unit")) {
      continue;
    }
    if (!binary_selected(e->d_name)) {
      continue;
    }
    struct binary *b = &binaries[binary_count++];
    memset(b, 0, sizeof(*b));
    snprintf(b->name, sizeof(b->name), "%s", e->d_name);
    snprintf(b->path, sizeof(b->path), "%s/%s", dir, e->d_name);
    b->reader = -1;
    b->process = -1;
  }
  closedir(d);
  qsort(binaries, (size_t)binary_count, sizeof(binaries[0]), name_order);
  return true;
}

__attribute__((noreturn)) static void exec_binary(struct binary *b,
                                                  int writer, int allocator) {
  if (TEST_REPORT_OD != writer) {
    if (-1 == dup2(writer, TEST_REPORT_OD)) {
      out("NOTE    run %s: dup2 failed: %s (errno %d)\n", b->name,
          strerror(errno), errno);
      exit(1);
    }
    close(writer);
  }

  struct sandbox sandbox;
  sandbox_init(&sandbox);
  sandbox_add_mount(&sandbox, "/mem/self", allocator, O_RDWR);
  int root_fs;
  if (0 == mount_table_resolve("/", &root_fs, NULL)) {
    sandbox_add_mount(&sandbox, "/", root_fs, O_RDWR);
  }
  for (size_t i = 0; i < mount_table_count(); i++) {
    const struct mount_entry *m = mount_table_entry_at(i);
    if (0 == strncmp(m->prefix, "/ipc/", 5)) {
      sandbox_add_mount(&sandbox, m->prefix, m->fd, m->flags);
    }
  }
  const struct mount_entry *dev = mount_table_resolve_entry("/dev/", NULL);
  if (dev && 0 == strcmp(dev->prefix, "/dev/")) {
    sandbox_add_mount(&sandbox, "/dev/", dev->fd, O_RDWR);
  }
  sandbox_keep_od(&sandbox, 1);
  sandbox_keep_od(&sandbox, 2);
  sandbox_keep_od(&sandbox, TEST_REPORT_OD);
  sandbox_keep_mount(&sandbox, "/sys/usage");

  char **argv = calloc(pass_count + filter_count + 4, sizeof(char *));
  if (!argv) {
    out("NOTE    run %s: no memory for its arguments\n", b->name);
    exit(1);
  }
  int argc = 0;
  argv[argc++] = b->name;
  argv[argc++] = "--report";
  if (parallel) {
    argv[argc++] = "--no-leak";
  }
  for (int i = 0; i < pass_count; i++) {
    argv[argc++] = (char *)pass_args[i];
  }
  for (int i = 0; i < filter_count; i++) {
    argv[argc++] = (char *)filters[i];
  }
  argv[argc] = NULL;
  execv_sandboxed(b->path, argv, &sandbox);
  out("NOTE    run %s: exec failed: %s (errno %d)\n", b->name, strerror(errno),
      errno);
  exit(1);
}

static bool start(struct binary *b) {
  int allocator;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_alloc_mint(sa_default_allocator(), ALLOC_TIER_BEST_EFFORT,
                         BINARY_VIRTUAL_LIMIT, BINARY_RESIDENT_FRAMES,
                         &allocator))) {
    out("CRASH   %s.- allocator mint failed: %s (%d)\n", b->name,
        error_name(e), e);
    return false;
  }
  int reader, writer;
  if (ERROR_SUCCESS != (e = sa_channel(&reader, &writer))) {
    out("CRASH   %s.- channel failed: %s (%d)\n", b->name, error_name(e), e);
    close(allocator);
    return false;
  }
  int process = -1;
  pid_t pid = fork_handle(&process);
  if (-1 == pid) {
    out("NOTE    run %s: fork failed: %s (errno %d)\n", b->name,
        strerror(errno), errno);
    close(reader);
    close(writer);
    close(allocator);
    return false;
  }
  if (0 == pid) {
    close(reader);
    exec_binary(b, writer, allocator);
  }
  close(writer);
  close(allocator);
  b->reader = reader;
  b->process = process;
  b->started = true;
  b->last_message_ms = uptime_ms();
  out("RUN     %s\n", b->path);
  return true;
}

static void in_flight_add(struct binary *b, const char *test) {
  if (b->in_flight_count < MAX_IN_FLIGHT) {
    snprintf(b->in_flight[b->in_flight_count++], sizeof(b->in_flight[0]), "%s",
             test);
  }
}

static void in_flight_remove(struct binary *b, const char *test) {
  for (int i = 0; i < b->in_flight_count; i++) {
    if (0 == strcmp(b->in_flight[i], test)) {
      b->in_flight[i][0] = '\0';
      memmove(b->in_flight[i], b->in_flight[i + 1],
              sizeof(b->in_flight[0]) *
                  (size_t)(b->in_flight_count - i - 1));
      b->in_flight_count--;
      return;
    }
  }
}

static void handle(struct binary *b, const struct test_report *r) {
  b->last_message_ms = uptime_ms();
  if (TEST_REPORT_BEGIN == r->kind) {
    in_flight_add(b, r->test);
  } else if (TEST_REPORT_RESULT == r->kind) {
    in_flight_remove(b, r->test);
  } else if (TEST_REPORT_END == r->kind) {
    b->ended = true;
  }
  test_counts_add(&totals, r);
  print_report(r);
}

// Returns whether anything arrived.
static bool drain(struct binary *b) {
  bool any = false;
  for (;;) {
    struct test_report r;
    u64 len = 0;
    err_t e = sa_ipc_recv(b->reader, &r, sizeof(r), &len, NULL, 0, NULL, 0);
    if (ERROR_SUCCESS != e) {
      return any;
    }
    any = true;
    if (sizeof(r) != len) {
      out("NOTE    run %s: short report (%lu bytes)\n", b->name,
          (unsigned long)len);
      continue;
    }
    r.test[sizeof(r.test) - 1] = '\0';
    r.key[sizeof(r.key) - 1] = '\0';
    r.text[sizeof(r.text) - 1] = '\0';
    handle(b, &r);
  }
}

// Whatever was still running when the binary went away gets the blame.
static void blame_in_flight(struct binary *b, uint32_t status, int code,
                            const char *why) {
  while (b->in_flight_count > 0) {
    struct test_report r;
    memset(&r, 0, sizeof(r));
    r.kind = TEST_REPORT_RESULT;
    r.status = status;
    r.code = code;
    snprintf(r.test, sizeof(r.test), "%s", b->in_flight[0]);
    snprintf(r.text, sizeof(r.text), "%s", why);
    handle(b, &r);
  }
}

static void finish(struct binary *b, int code) {
  drain(b);
  if (b->in_flight_count > 0) {
    blame_in_flight(b, TEST_STATUS_CRASH, code, "test binary died");
  } else if (!b->ended) {
    out("CRASH   %s.- exit=%d binary ended without a summary\n", b->name, code);
    totals.crash++;
  }
  close(b->reader);
  close(b->process);
  b->done = true;
  out("END     %s exit=%d\n", b->name, code);
}

static void poll_binary(struct binary *b) {
  drain(b);
  u8 code = 0;
  err_t e = waitod_nohang(b->process, &code, NULL);
  if (ERROR_WAITOD_WOULD_BLOCK != e) {
    finish(b, ERROR_SUCCESS == e ? code : 255);
    return;
  }
  if (uptime_ms() - b->last_message_ms > idle_limit_ms) {
    out("NOTE    run %s: silent for %lums, killing it\n", b->name,
        (unsigned long)idle_limit_ms);
    UNUSED(sa_process_kill(b->process));
    for (int i = 0; i < 1500; i++) {
      if (ERROR_WAITOD_WOULD_BLOCK != waitod_nohang(b->process, &code, NULL)) {
        break;
      }
      msleep(2);
    }
    drain(b);
    blame_in_flight(b, TEST_STATUS_TIMEOUT, 137, "binary went silent");
    finish(b, 137);
  }
}

struct usage_sample {
  bool valid;
  struct usage_system u;
};

static void sample(struct usage_sample *s) {
  int system_info;
  const char *remainder;
  s->valid = 0 == mount_table_resolve("/sys/usage", &system_info, &remainder) &&
             '\0' == *remainder &&
             ERROR_SUCCESS == sa_system_usage(system_info, &s->u);
}

// Boot is still finishing when the runner starts, and teardown is partly
// deferred when it ends: wait until the counts hold still.
static void sample_settled(struct usage_sample *s) {
  struct usage_sample prev;
  sample(&prev);
  for (int i = 0; i < 60 && prev.valid; i++) {
    msleep(50);
    sample(s);
    if (s->valid && s->u.live_objects == prev.u.live_objects &&
        s->u.task_count == prev.u.task_count) {
      return;
    }
    prev = *s;
  }
  *s = prev;
}

static void report_system(const struct usage_sample *a,
                          const struct usage_sample *b) {
  if (!a->valid || !b->valid) {
    return;
  }
  out("NOTE    run free_frames %lu -> %lu, kheap_pages %lu -> %lu, "
      "live_objects %lu -> %lu, tasks %lu -> %lu\n",
      (unsigned long)a->u.free_frames, (unsigned long)b->u.free_frames,
      (unsigned long)a->u.kheap_pages, (unsigned long)b->u.kheap_pages,
      (unsigned long)a->u.live_objects, (unsigned long)b->u.live_objects,
      (unsigned long)a->u.task_count, (unsigned long)b->u.task_count);
  if (b->u.live_objects > a->u.live_objects) {
    out("LEAK    run live_objects=+%lu\n",
        (unsigned long)(b->u.live_objects - a->u.live_objects));
    totals.leak++;
  }
  if (b->u.task_count > a->u.task_count) {
    out("LEAK    run task_count=+%lu\n",
        (unsigned long)(b->u.task_count - a->u.task_count));
    totals.leak++;
  }
}

int main(int argc, char **argv) {
  pass_args = calloc(argc, sizeof(char *));
  filters = calloc(argc, sizeof(char *));
  if (!pass_args || !filters) {
    out("NOTE    run: no memory for %d arguments\n", argc);
    return 1;
  }
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (0 == strncmp(a, "--dir=", 6)) {
      dir = a + 6;
    } else if (0 == strcmp(a, "--parallel")) {
      parallel = true;
    } else if (0 == strncmp(a, "--idle-limit=", 13)) {
      idle_limit_ms = strtoull(a + 13, NULL, 10);
    } else if ('-' == a[0]) {
      if (0 == strncmp(a, "--stress", 8)) {
        stressing = true;
      }
      pass_args[pass_count++] = a;
    } else {
      filters[filter_count++] = a;
    }
  }
  if (stressing) {
    parallel = true;
    idle_limit_ms *= 4;
  }

  struct usage_sample before, after;
  sample_settled(&before);
  u64 started_ms = uptime_ms();

  if (!discover()) {
    out("DONE    pass=0 fail=0 crash=1 timeout=0 skip=0 leak=0 ms=0\n");
    replay();
    return 1;
  }

  int next = 0;
  for (;;) {
    int active = 0;
    for (int i = 0; i < binary_count; i++) {
      active += binaries[i].started && !binaries[i].done;
    }
    while (next < binary_count && (parallel || 0 == active)) {
      if (start(&binaries[next])) {
        active++;
      } else {
        binaries[next].done = true;
        totals.crash++;
      }
      next++;
    }
    if (0 == active && next >= binary_count) {
      break;
    }
    bool any = false;
    for (int i = 0; i < binary_count; i++) {
      struct binary *b = &binaries[i];
      if (b->started && !b->done) {
        any |= drain(b);
        poll_binary(b);
      }
    }
    if (!any) {
      msleep(2);
    }
  }

  // The VM is killed once the replay is out, before any writeback timer.
  sync();
  sample_settled(&after);
  report_system(&before, &after);
  out("DONE    pass=%u fail=%u crash=%u timeout=%u skip=%u leak=%u ms=%lu\n",
      totals.pass, totals.fail, totals.crash, totals.timeout, totals.skip,
      totals.leak, (unsigned long)(uptime_ms() - started_ms));
  replay();
  return (totals.fail || totals.crash || totals.timeout) ? 1 : 0;
}
