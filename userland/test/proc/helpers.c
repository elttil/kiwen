// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <mount_table.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "harness.h"
#include "proc.h"

void ready_init(struct ready *r) {
  REQUIRE_OK(sa_channel(&r->reader, &r->writer));
}

void ready_signal(struct ready *r) {
  char byte = 1;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_ipc_send(r->writer, &byte, 1, NULL, 0, NULL, 10000))) {
    test_check_fail(__FILE__, __LINE__, "ready_signal: %s (%d)",
                    error_name(e), e);
  }
}

bool ready_wait(struct ready *r, u64 timeout_ms) {
  char byte;
  u64 len = 0;
  return ERROR_SUCCESS == sa_ipc_recv(r->reader, &byte, 1, &len, NULL, 0, NULL,
                                      timeout_ms) &&
         1 == len;
}

void ready_close(struct ready *r) {
  close(r->reader);
  close(r->writer);
}

bool od_is_open(int od) {
  int copy;
  if (ERROR_SUCCESS != sa_dup(od, 0, &copy)) {
    return false;
  }
  close(copy);
  return true;
}

int reap_within(int process, u64 timeout_ms) {
  u64 deadline = test_now_ns() + timeout_ms * 1000000ull;
  for (;;) {
    u8 code = 0;
    err_t e = waitod_nohang(process, &code, NULL);
    if (ERROR_SUCCESS == e) {
      close(process);
      return code;
    }
    if (ERROR_WAITOD_WOULD_BLOCK != e) {
      test_check_fail(__FILE__, __LINE__, "waitod_nohang: %s (%d)",
                      error_name(e), e);
      return -1;
    }
    if (test_now_ns() > deadline) {
      return -1;
    }
    msleep(1);
  }
}

int kill_and_reap(int process, u64 timeout_ms) {
  CHECK_OK(sa_process_kill(process));
  return reap_within(process, timeout_ms);
}

int signal_until_exit(int process, int signo, u64 interval_ms,
                      u64 timeout_ms) {
  u64 deadline = test_now_ns() + timeout_ms * 1000000ull;
  for (;;) {
    u8 code = 0;
    if (ERROR_SUCCESS == waitod_nohang(process, &code, NULL)) {
      close(process);
      return code;
    }
    if (test_now_ns() > deadline) {
      UNUSED(kill_and_reap(process, 5000));
      return -1;
    }
    UNUSED(sa_signal_send(process, signo));
    msleep(interval_ms);
  }
}

#define CAPTURE_MAX (1 << 20)

bool capture_run(void (*body)(void *), void *arg, struct capture *out) {
  memset(out, 0, sizeof(*out));
  out->code = -1;
  int ends[2];
  if (-1 == pipe(ends)) {
    test_check_fail(__FILE__, __LINE__, "pipe: %s (errno %d)", strerror(errno),
                    errno);
    return false;
  }
  fflush(NULL);
  int child = -1;
  pid_t pid = fork_handle(&child);
  if (-1 == pid) {
    test_check_fail(__FILE__, __LINE__, "fork_handle: %s (errno %d)",
                    strerror(errno), errno);
    close(ends[0]);
    close(ends[1]);
    return false;
  }
  if (0 == pid) {
    close(ends[0]);
    if (1 != ends[1]) {
      dup2(ends[1], 1);
      close(ends[1]);
    }
    body(arg);
    _exit(CHILD_EXEC_RETURNED);
  }
  close(ends[1]);

  out->data = malloc(CAPTURE_MAX + 1);
  REQUIRE(out->data);
  for (;;) {
    if (CAPTURE_MAX == out->length) {
      char sink[512];
      if (read(ends[0], sink, sizeof(sink)) <= 0) {
        break;
      }
      continue;
    }
    ssize_t n = read(ends[0], out->data + out->length,
                     CAPTURE_MAX - out->length);
    if (n <= 0) {
      if (n < 0) {
        test_check_fail(__FILE__, __LINE__, "read pipe: %s (errno %d)",
                        strerror(errno), errno);
      }
      break;
    }
    out->length += (size_t)n;
  }
  out->data[out->length] = '\0';
  close(ends[0]);
  out->code = reap_within(child, 20000);
  if (-1 == out->code) {
    UNUSED(kill_and_reap(child, 5000));
  }
  return true;
}

void capture_free(struct capture *c) {
  free(c->data);
  c->data = NULL;
}

static void exec_argv(void *arg) {
  char *const *argv = arg;
  execv(argv[0], argv);
}

bool capture_exec(char *const argv[], struct capture *out) {
  return capture_run(exec_argv, (void *)argv, out);
}

struct script_run {
  const char *path;
  int stdin_reader;
};

static void exec_sh(void *arg) {
  struct script_run *k = arg;
  if (!stdin_from(k->stdin_reader)) {
    return;
  }
  char *argv[] = {"/bin/sh", (char *)k->path, NULL};
  execv(argv[0], argv);
}

// sh's pipelines dup2 over od 0, so it needs a stdin there of its own.
bool capture_script(const char *script, struct capture *out) {
  char path[96];
  scratch_path(path, sizeof(path), "sh");
  if (!write_file(path, script, strlen(script))) {
    return false;
  }
  int ends[2];
  if (-1 == pipe(ends)) {
    test_check_fail(__FILE__, __LINE__, "pipe: %s (errno %d)", strerror(errno),
                    errno);
    return false;
  }
  close(ends[1]);
  struct script_run k = {path, ends[0]};
  bool ok = capture_run(exec_sh, &k, out);
  close(ends[0]);
  CHECK_POSIX(unlink(path));
  return ok;
}

void scratch_path(char *buf, size_t size, const char *tag) {
  static unsigned counter;
  snprintf(buf, size, "/proc-%d-%u-%s", (int)getpid(), counter++, tag);
}

bool write_file(const char *path, const void *data, size_t length) {
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (-1 == fd) {
    test_check_fail(__FILE__, __LINE__, "open %s: %s (errno %d)", path,
                    strerror(errno), errno);
    return false;
  }
  const char *p = data;
  size_t done = 0;
  while (done < length) {
    ssize_t n = write(fd, p + done, length - done);
    if (n <= 0) {
      test_check_fail(__FILE__, __LINE__, "write %s: %s (errno %d)", path,
                      strerror(errno), errno);
      close(fd);
      return false;
    }
    done += (size_t)n;
  }
  close(fd);
  return true;
}

char *read_file(const char *path, size_t *out_length) {
  int fd = open(path, O_RDONLY, 0);
  if (-1 == fd) {
    test_check_fail(__FILE__, __LINE__, "open %s: %s (errno %d)", path,
                    strerror(errno), errno);
    return NULL;
  }
  size_t cap = 65536, length = 0;
  char *buf = malloc(cap + 1);
  for (;;) {
    if (length == cap) {
      cap *= 2;
      buf = realloc(buf, cap + 1);
    }
    ssize_t n = read(fd, buf + length, cap - length);
    if (n < 0) {
      test_check_fail(__FILE__, __LINE__, "read %s: %s (errno %d)", path,
                      strerror(errno), errno);
      free(buf);
      close(fd);
      return NULL;
    }
    if (0 == n) {
      break;
    }
    length += (size_t)n;
  }
  close(fd);
  buf[length] = '\0';
  *out_length = length;
  return buf;
}

bool stdin_from(int od) {
  struct mount_entry table[MOUNT_TABLE_MAX_ENTRIES];
  size_t n = mount_table_count();
  int moved = -1;
  for (size_t i = 0; i < n; i++) {
    table[i] = *mount_table_entry_at(i);
    if (0 == table[i].fd) {
      if (-1 == moved && ERROR_SUCCESS != sa_dup(0, 0, &moved)) {
        return false;
      }
      table[i].fd = moved;
    }
  }
  if (-1 != moved) {
    if (-1 == mount_table_replace(table, n)) {
      return false;
    }
    sa_adopt_default_allocator();
  }
  if (od != 0) {
    if (-1 == dup2(od, 0)) {
      return false;
    }
    close(od);
  }
  return true;
}
