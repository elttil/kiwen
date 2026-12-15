// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

#include <fcntl.h>
#include <unistd.h>

#include <syscall.h>

#include <mount_table.h>
#include <stdio.h>
#include <sys/mman.h>
#include <tls.h>

FILE *__stdin_FILE;
FILE *__stdout_FILE;
FILE *__stderr_FILE;
#define stdin __stdin_FILE
#define stdout __stdout_FILE
#define stderr __stderr_FILE

int main(int argc, char **argv, char **envp);

// The linker script defines the arrays; _init/_fini exist only when crti.o
// and crtn.o are linked, hence weak.
extern void (*__preinit_array_start[])(int, char **, char **)
    __attribute__((weak));
extern void (*__preinit_array_end[])(int, char **, char **)
    __attribute__((weak));
extern void (*__init_array_start[])(int, char **, char **)
    __attribute__((weak));
extern void (*__init_array_end[])(int, char **, char **) __attribute__((weak));
extern void (*__fini_array_start[])(void) __attribute__((weak));
extern void (*__fini_array_end[])(void) __attribute__((weak));
extern void _init(void) __attribute__((weak));
extern void _fini(void) __attribute__((weak));

static void run_fini(void) {
  size_t n = (size_t)(__fini_array_end - __fini_array_start);
  while (n > 0) {
    __fini_array_start[--n]();
  }
  if (_fini) {
    _fini();
  }
}

static void run_init(int argc, char **argv, char **envp) {
  size_t n = (size_t)(__preinit_array_end - __preinit_array_start);
  for (size_t i = 0; i < n; i++) {
    __preinit_array_start[i](argc, argv, envp);
  }
  if (_init) {
    _init();
  }
  n = (size_t)(__init_array_end - __init_array_start);
  for (size_t i = 0; i < n; i++) {
    __init_array_start[i](argc, argv, envp);
  }
  // Registered first, so it runs after every handler a constructor or main
  // registers.
  atexit(run_fini);
}

void _libc_setup(int argc, char **argv, char **envp, void *mounts,
                 u64 mounts_length) {
  // First: everything below may use __thread variables.
  __libc_tls_init();
  if (mounts && mounts_length > 0) {
    mount_table_init_from_blob(mounts, mounts_length);
  }

  // Before anything allocates; the blob parse and this lookup use only static
  // storage.
  sa_adopt_default_allocator();
  __libc_tls_init_late();

  __stdin_FILE = fdopen_assume_stat(0, "r");
  __stdout_FILE = fdopen_assume_stat(1, "w");
  // Line buffered without asking isatty(), a round trip to the server:
  // stdout is usually a terminal, where a withheld partial line reads as a
  // hang.
  if (__stdout_FILE) {
    __stdout_FILE->buffer_mode = _IOLBF;
  }
  // NULL without an fd 2, never aliased to stdout: diagnostics would land in
  // a shell pipeline's data.
  __stderr_FILE = fdopen_assume_stat(2, "w");
  // Unbuffered so a half-line survives the crash that follows it.
  if (__stderr_FILE) {
    __stderr_FILE->buffer_mode = _IONBF;
  }
  char **e = envp;
  for (; *e; e++) {
    char *d = strchr(*e, '=');
    char *n = *e;
    if ('\0' == *d) {
      // This shouldn't happen, but we can just do this
      // to avoid a crash.
      setenv(n, "", 1);
      continue;
    }
    char *v = d + 1;
    *d = '\0';
    setenv(n, v, 1);
    *d = '=';
  }

  run_init(argc, argv, envp);
  exit(main(argc, argv, envp));
  sa_assert_check(0);
}
