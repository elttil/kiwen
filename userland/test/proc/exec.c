// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

#include "harness.h"
#include "proc.h"

static int run(char *const argv[]) {
  struct capture c;
  REQUIRE(capture_exec(argv, &c));
  capture_free(&c);
  return c.code;
}

TEST(exec_true_and_false) {
  char *t[] = {"/bin/true", NULL};
  char *f[] = {"/bin/false", NULL};
  CHECK_EQ(run(t), 0);
  CHECK_EQ(run(f), 1);

  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    execv(f[0], f);
    _exit(CHILD_EXEC_RETURNED);
  }
  u8 code = 0;
  pid_t reaped = 0;
  CHECK_OK(waitod(child, &code, &reaped));
  CHECK_EQ(code, 1);
  CHECK_EQ(reaped, pid);
  close(child);
}

TEST(exec_echo_argv_through_a_pipe) {
  char *argv[] = {"/bin/echo", "hello", "world", NULL};
  struct capture c;
  REQUIRE(capture_exec(argv, &c));
  CHECK_EQ(c.code, 0);
  CHECK_STR_EQ(c.data, "hello world\n");
  capture_free(&c);
}

#define MANY_ARGS 300
#define LONG_ARGS 4
#define LONG_ARG_BYTES 65536

TEST(exec_many_and_long_args_arrive_intact) {
  static char *argv[MANY_ARGS + LONG_ARGS + 2];
  static char shortbuf[MANY_ARGS][12];
  argv[0] = "/bin/echo";
  size_t want_len = 0;
  for (int i = 0; i < MANY_ARGS; i++) {
    snprintf(shortbuf[i], sizeof(shortbuf[i]), "a%d", i);
    argv[1 + i] = shortbuf[i];
    want_len += strlen(shortbuf[i]) + 1;
  }
  for (int i = 0; i < LONG_ARGS; i++) {
    char *s = malloc(LONG_ARG_BYTES + 1);
    REQUIRE(s);
    for (int j = 0; j < LONG_ARG_BYTES; j++) {
      s[j] = (char)('a' + (i * 7 + j) % 26);
    }
    s[LONG_ARG_BYTES] = '\0';
    argv[1 + MANY_ARGS + i] = s;
    want_len += LONG_ARG_BYTES + 1;
  }
  argv[1 + MANY_ARGS + LONG_ARGS] = NULL;

  char *want = malloc(want_len + 1);
  REQUIRE(want);
  size_t at = 0;
  for (int i = 1; argv[i]; i++) {
    size_t n = strlen(argv[i]);
    memcpy(want + at, argv[i], n);
    at += n;
    want[at++] = argv[i + 1] ? ' ' : '\n';
  }
  want[at] = '\0';

  struct capture c;
  REQUIRE(capture_exec(argv, &c));
  CHECK_EQ(c.code, 0);
  CHECK_EQ(c.length, at);
  CHECK(0 == strcmp(c.data, want));
  capture_free(&c);
  free(want);
  for (int i = 0; i < LONG_ARGS; i++) {
    free(argv[1 + MANY_ARGS + i]);
  }
}

static void exec_oversized_then_false(void *arg) {
  size_t half = (size_t)1 << 20;
  char *a = malloc(half), *b = malloc(half);
  if (!a || !b) {
    _exit(2);
  }
  memset(a, 'x', half - 1);
  memset(b, 'y', half - 1);
  a[half - 1] = b[half - 1] = '\0';
  char *argv[] = {"/bin/true", a, b, NULL};
  errno = 0;
  int rc = execv(argv[0], argv);
  if (-1 != rc || EINVAL != errno) {
    test_note("oversized execv: rc %d, %s (errno %d)", rc, strerror(errno),
              errno);
    _exit(3);
  }
  free(a);
  free(b);
  char *f[] = {"/bin/false", NULL};
  execv(f[0], f);
}

TEST(exec_oversized_args_fail_and_caller_carries_on) {
  struct capture c;
  REQUIRE(capture_run(exec_oversized_then_false, NULL, &c));
  CHECK_EQ(c.code, 1);
  capture_free(&c);
}

TEST(exec_missing_path) {
  char path[96];
  scratch_path(path, sizeof(path), "missing");
  char *argv[] = {path, NULL};
  errno = 0;
  CHECK_EQ(execv(path, argv), -1);
  CHECK_EQ(errno, ENOENT);
  char *argv2[] = {"/bin/does/not/exist", NULL};
  CHECK_EQ(execv(argv2[0], argv2), -1);
  CHECK_EQ(execv("/bin", argv), -1);
  char *bare[] = {"no-such-program-anywhere", NULL};
  CHECK_EQ(execvp(bare[0], bare), -1);
}

TEST(exec_non_elf_files) {
  char script[96], shebang[96];
  scratch_path(script, sizeof(script), "script.sh");
  scratch_path(shebang, sizeof(shebang), "shebang.sh");
  REQUIRE(write_file(script, "echo hi\n", 8));
  REQUIRE(write_file(shebang, "#!/bin/sh\necho hi\n", 18));
  const char *const scripts[] = {script, shebang};
  for (size_t i = 0; i < 2; i++) {
    char *argv[] = {(char *)scripts[i], NULL};
    errno = 0;
    CHECK_EQ(execv(argv[0], argv), -1);
    CHECK_MSG(ENOEXEC == errno, "%s: %s (errno %d)", scripts[i],
              strerror(errno), errno);
  }
  CHECK_POSIX(unlink(script));
  CHECK_POSIX(unlink(shebang));
}

#define E_TYPE 16
#define E_ENTRY 24
#define E_PHOFF 32
#define E_PHENTSIZE 54
#define E_PHNUM 56
#define PH_SIZE 56
#define P_TYPE 0
#define P_OFFSET 8
#define P_VADDR 16
#define P_FILESZ 32
#define P_MEMSZ 40
#define PT_LOAD 1

static u64 get64(const char *p) {
  u64 v;
  memcpy(&v, p, 8);
  return v;
}

static void put64(char *p, u64 v) {
  memcpy(p, &v, 8);
}

static void put16(char *p, u16 v) {
  memcpy(p, &v, 2);
}

static char *first_load(char *image) {
  u64 phoff = get64(image + E_PHOFF);
  u16 phnum;
  memcpy(&phnum, image + E_PHNUM, 2);
  for (u16 i = 0; i < phnum; i++) {
    char *ph = image + phoff + (u64)i * PH_SIZE;
    u32 type;
    memcpy(&type, ph + P_TYPE, 4);
    if (PT_LOAD == type) {
      return ph;
    }
  }
  return NULL;
}

// Halfway into the file bytes of the PT_LOAD that ends last, so the cut
// always lands inside a segment rather than in trailing debug sections.
static size_t inside_last_load(const char *image) {
  u64 phoff = get64(image + E_PHOFF);
  u16 phnum;
  memcpy(&phnum, image + E_PHNUM, 2);
  u64 cut = 0, end = 0;
  for (u16 i = 0; i < phnum; i++) {
    const char *ph = image + phoff + (u64)i * PH_SIZE;
    u32 type;
    memcpy(&type, ph + P_TYPE, 4);
    u64 filesz = get64(ph + P_FILESZ);
    if (PT_LOAD == type && filesz > 0 && get64(ph + P_OFFSET) + filesz > end) {
      end = get64(ph + P_OFFSET) + filesz;
      cut = get64(ph + P_OFFSET) + filesz / 2;
    }
  }
  return cut;
}

enum corruption {
  BAD_MAGIC,
  SHORTER_THAN_HEADER,
  HEADER_ONLY,
  HALF_FILE,
  WRONG_TYPE,
  WRONG_PHENTSIZE,
  PHOFF_OVERFLOW,
  PHNUM_PAST_END,
  FILESZ_OVER_MEMSZ,
  OFFSET_PAST_END,
  VADDR_IN_KERNEL,
  VADDR_WRAPS,
  ENTRY_UNMAPPED,
  NO_LOAD_SEGMENTS,
  CORRUPTION_COUNT,
};

static const char *const corruption_names[] = {
    "bad magic",
    "shorter than header",
    "header only",
    "cut inside a segment",
    "ET_REL",
    "wrong e_phentsize",
    "e_phoff overflow",
    "e_phnum past end",
    "p_filesz > p_memsz",
    "p_offset past end",
    "vaddr in kernel",
    "vaddr wraps",
    "entry unmapped",
    "no PT_LOAD",
};

static size_t corrupt(char *image, size_t length, enum corruption which) {
  char *load = first_load(image);
  switch (which) {
  case BAD_MAGIC:
    image[1] = 'X';
    return length;
  case SHORTER_THAN_HEADER:
    return 32;
  case HEADER_ONLY:
    return 64;
  case HALF_FILE:
    return inside_last_load(image);
  case WRONG_TYPE:
    put16(image + E_TYPE, 1);
    return length;
  case WRONG_PHENTSIZE:
    put16(image + E_PHENTSIZE, 32);
    return length;
  case PHOFF_OVERFLOW:
    put64(image + E_PHOFF, 0xFFFFFFFFFFFFFF00ull);
    return length;
  case PHNUM_PAST_END:
    put16(image + E_PHNUM, 0xFFFF);
    return length;
  case FILESZ_OVER_MEMSZ:
    put64(load + P_FILESZ, get64(load + P_MEMSZ) + 1);
    return length;
  case OFFSET_PAST_END:
    put64(load + P_OFFSET, (u64)length);
    return length;
  case VADDR_IN_KERNEL:
    put64(load + P_VADDR, 0xffffff8000000000ull);
    return length;
  case VADDR_WRAPS:
    put64(load + P_VADDR, 0xFFFFFFFFFFFFF000ull);
    put64(load + P_MEMSZ, 0x2000);
    put64(load + P_FILESZ, 0x1000);
    return length;
  case ENTRY_UNMAPPED:
    put64(image + E_ENTRY, 0x10);
    return length;
  case NO_LOAD_SEGMENTS: {
    u64 phoff = get64(image + E_PHOFF);
    u16 phnum;
    memcpy(&phnum, image + E_PHNUM, 2);
    for (u16 i = 0; i < phnum; i++) {
      memset(image + phoff + (u64)i * PH_SIZE + P_TYPE, 0, 4);
    }
    return length;
  }
  case CORRUPTION_COUNT:
    break;
  }
  return length;
}

struct corrupt_case {
  const char *base;
  size_t length;
  enum corruption which;
};

// /bin/false as the base: an exec that wrongly succeeds exits 1, not 0.
static int exec_corrupt(void *arg) {
  const struct corrupt_case *k = arg;
  char *image = malloc(k->length);
  if (!image) {
    return 2;
  }
  memcpy(image, k->base, k->length);
  size_t length = corrupt(image, k->length, k->which);
  char *argv[] = {"false", NULL};
  errno = 0;
  int rc = exec_mem(image, length, argv);
  if (-1 != rc) {
    return 3;
  }
  return ENOEXEC == errno ? 0 : 100 + (errno & 0x7f);
}

TEST_CASE(exec_rejects_corrupt_images, 30000, 0) {
  size_t length = 0;
  char *image = read_file("/bin/false", &length);
  REQUIRE(image);
  REQUIRE_GE(length, 4096);
  REQUIRE(first_load(image));
  for (int i = 0; i < CORRUPTION_COUNT; i++) {
    struct corrupt_case k = {image, length, (enum corruption)i};
    int code = test_wait(test_spawn(exec_corrupt, &k), 10000);
    CHECK_MSG(0 == code, "%s: child exited %d (100+errno: wrong errno)",
              corruption_names[i], code);
  }
  free(image);
  char *argv[] = {"nothing", NULL};
  char byte = 0;
  CHECK_EQ(exec_mem(&byte, 0, argv), -1);
  CHECK_EQ(exec_mem(NULL, 0, argv), -1);
}

// libc's own: the fetch half of execv().
int __exec_fetch(const char *path, int *out_shm, size_t *out_length);

// The format lets the program header table lie anywhere in the file. Here
// it is moved to the end, past what the fetch reads first, so the fetch has
// to go back for it and then bring everything up to it.
TEST(exec_fetch_finds_a_table_past_the_head) {
  size_t length = 0;
  char *image = read_file("/bin/false", &length);
  REQUIRE(image);
  REQUIRE_GE(length, 4096);
  u16 phnum;
  memcpy(&phnum, image + E_PHNUM, 2);
  size_t table_length = (size_t)phnum * PH_SIZE;
  size_t moved_length = length + table_length;
  char *moved = malloc(moved_length);
  REQUIRE(moved);
  memcpy(moved, image, length);
  memcpy(moved + length, image + get64(image + E_PHOFF), table_length);
  put64(moved + E_PHOFF, length);

  char far[96], cut[96];
  scratch_path(far, sizeof(far), "fartable");
  scratch_path(cut, sizeof(cut), "cuttable");
  REQUIRE(write_file(far, moved, moved_length));
  REQUIRE(write_file(cut, moved, moved_length - 1));

  int shm = -1;
  size_t fetched = 0;
  REQUIRE_EQ(__exec_fetch(far, &shm, &fetched), 0);
  CHECK_EQ(fetched, moved_length);
  void *mapped = NULL;
  REQUIRE_OK(
      sa_mmap(NULL, moved_length, PROT_READ, MAP_SHARED, shm, 0, &mapped));
  CHECK_MEM_EQ(mapped, moved, moved_length);
  (void)sa_munmap(mapped, moved_length);
  sa_close(shm);

  errno = 0;
  CHECK_EQ(__exec_fetch(cut, &shm, &fetched), -1);
  CHECK_EQ(errno, ENOEXEC);

  CHECK_POSIX(unlink(far));
  CHECK_POSIX(unlink(cut));
  free(moved);
  free(image);
}

TEST(exec_truncated_and_empty_files) {
  size_t length = 0;
  char *image = read_file("/bin/false", &length);
  REQUIRE(image);
  char truncated[96], empty[96];
  scratch_path(truncated, sizeof(truncated), "trunc");
  scratch_path(empty, sizeof(empty), "empty");
  REQUIRE(write_file(truncated, image, inside_last_load(image)));
  REQUIRE(write_file(empty, "", 0));
  free(image);

  char *argv[] = {truncated, NULL};
  errno = 0;
  CHECK_EQ(execv(truncated, argv), -1);
  CHECK_EQ(errno, ENOEXEC);
  argv[0] = empty;
  errno = 0;
  CHECK_EQ(execv(empty, argv), -1);
  CHECK_NE(errno, 0);
  CHECK_POSIX(unlink(truncated));
  CHECK_POSIX(unlink(empty));
}

TEST(exec_child_inherits_the_mount_table) {
  static const char want[] = "read through the inherited mount table\n";
  char path[96];
  scratch_path(path, sizeof(path), "inherited.txt");
  REQUIRE(write_file(path, want, sizeof(want) - 1));
  char *argv[] = {"/bin/cat", path, NULL};
  struct capture c;
  REQUIRE(capture_exec(argv, &c));
  CHECK_EQ(c.code, 0);
  CHECK_EQ(c.length, sizeof(want) - 1);
  CHECK_STR_EQ(c.data, want);
  capture_free(&c);
  CHECK_POSIX(unlink(path));
}

// --- environment, through this binary exec'd as its own helper ---

#define LONG_ENV_BYTES 8192

static char *long_env_value(void) {
  static char value[LONG_ENV_BYTES + 1];
  for (int i = 0; i < LONG_ENV_BYTES; i++) {
    value[i] = (char)('A' + i % 23);
  }
  value[LONG_ENV_BYTES] = '\0';
  return value;
}

TEST_CASE(helper_env_probe, 0, TEST_EXPLICIT) {
  CHECK_STR_EQ(getenv("PROC_ENV_A"), "alpha");
  CHECK_STR_EQ(getenv("PROC_ENV_EMPTY"), "");
  CHECK_STR_EQ(getenv("PROC_ENV_LONG"), long_env_value());
  CHECK(NULL == getenv("PROC_ENV_UNSET"));
}

static void exec_env_probe(void *arg) {
  setenv("PROC_ENV_A", "alpha", 1);
  setenv("PROC_ENV_EMPTY", "", 1);
  setenv("PROC_ENV_LONG", long_env_value(), 1);
  setenv("PROC_ENV_UNSET", "x", 1);
  unsetenv("PROC_ENV_UNSET");
  char *argv[] = {"/test/proc", "proc.helper_env_probe", NULL};
  execv(argv[0], argv);
}

TEST(exec_passes_the_environment) {
  struct capture c;
  REQUIRE(capture_run(exec_env_probe, NULL, &c));
  CHECK_EQ(c.code, 0);
  if (0 != c.code) {
    test_note("helper said: %.400s", c.data);
  }
  CHECK(NULL != strstr(c.data, "PASS"));
  capture_free(&c);
}

// --- read-only text, through this binary exec'd as its own helper ---

static u64 helper_data_word;

static __attribute__((noinline)) int text_marker(void) {
  return 7;
}

TEST_CASE(helper_text_probe, 0, TEST_EXPLICIT) {
  CHECK_ERR(syscall(SYS_RANDOMFILL, (u64)text_marker, 8, 0, 0, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_OK(syscall(SYS_RANDOMFILL, (u64)&helper_data_word, 8, 0, 0, 0));
  CHECK_EQ(text_marker(), 7);
}

static void exec_text_probe(void *arg) {
  (void)arg;
  char *argv[] = {"/test/proc", "proc.helper_text_probe", NULL};
  execv(argv[0], argv);
}

TEST(exec_maps_text_read_only) {
  struct capture c;
  REQUIRE(capture_run(exec_text_probe, NULL, &c));
  CHECK_EQ(c.code, 0);
  if (0 != c.code) {
    test_note("helper said: %.400s", c.data);
  }
  CHECK(NULL != strstr(c.data, "PASS"));
  capture_free(&c);
}
