// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harness.h"
#include "util.h"

static FILE *fopen_ok(const char *path, const char *mode) {
  FILE *f = fopen(path, mode);
  if (!f) {
    test_check_fail(__FILE__, __LINE__, "fopen(%s, \"%s\"): %s (errno %d)",
                    path, mode, strerror(errno), errno);
    test_abort();
  }
  return f;
}

TEST(fopen_modes) {
  char dir[FS_PATH], f[FS_PATH], missing[FS_PATH];
  scratch_make(dir, sizeof(dir), "fopen");
  path_join(f, sizeof(f), dir, "f");
  path_join(missing, sizeof(missing), dir, "missing");

  errno = 0;
  CHECK(NULL == fopen(missing, "r"));
  CHECK_EQ(errno, ENOENT);
  CHECK(NULL == fopen(missing, "r+"));
  CHECK(!exists(missing));

  FILE *s = fopen_ok(f, "w");
  CHECK(fputs("hello\n", s) >= 0);
  CHECK_EQ(fclose(s), 0);
  check_text(f, "hello\n");

  s = fopen_ok(f, "w");
  fputs("hi", s);
  fclose(s);
  check_text(f, "hi");

  s = fopen_ok(f, "a");
  fputs("+1", s);
  CHECK_EQ(fseek(s, 0, SEEK_SET), 0);
  fputs("+2", s);
  fclose(s);
  check_text(f, "hi+1+2");

  s = fopen_ok(f, "r+");
  CHECK_EQ(fgetc(s), 'h');
  CHECK_EQ(fseek(s, 0, SEEK_CUR), 0);
  CHECK_EQ(fputc('I', s), 'I');
  fclose(s);
  check_text(f, "hI+1+2");

  char buf[32] = {0};
  s = fopen_ok(f, "w+");
  fputs("new", s);
  rewind(s);
  CHECK(fgets(buf, sizeof(buf), s));
  CHECK_STR_EQ(buf, "new");
  fclose(s);
  check_text(f, "new");

  s = fopen_ok(f, "a+");
  fputs("er", s);
  CHECK_EQ(fseek(s, 0, SEEK_SET), 0);
  memset(buf, 0, sizeof(buf));
  CHECK_EQ(fread(buf, 1, sizeof(buf), s), 5);
  CHECK_STR_EQ(buf, "newer");
  fclose(s);
  check_text(f, "newer");
  scratch_done(dir);
}

TEST(text_io_fgets_fputs_fprintf) {
  char dir[FS_PATH], f[FS_PATH];
  scratch_make(dir, sizeof(dir), "text");
  path_join(f, sizeof(f), dir, "f");
  static char longword[5001];
  memset(longword, 'w', 5000);

  FILE *w = fopen_ok(f, "w");
  for (int i = 0; i < 100; i++) {
    CHECK_GT(fprintf(w, "line %d %s\n", i, 0 == i % 10 ? longword : "short"),
             0);
  }
  CHECK(fputs("tail without newline", w) >= 0);
  fclose(w);

  static char buf[6000], want[6000];
  FILE *r = fopen_ok(f, "r");
  for (int i = 0; i < 100; i++) {
    snprintf(want, sizeof(want), "line %d %s\n", i,
             0 == i % 10 ? longword : "short");
    if (!fgets(buf, sizeof(buf), r)) {
      CHECK_MSG(false, "fgets gave NULL at line %d", i);
      break;
    }
    if (0 != strcmp(buf, want)) {
      CHECK_MSG(false, "line %d reads back as \"%.40s\"", i, buf);
      break;
    }
  }
  CHECK(fgets(buf, sizeof(buf), r));
  CHECK_STR_EQ(buf, "tail without newline");
  CHECK(NULL == fgets(buf, sizeof(buf), r));
  CHECK(feof(r));
  CHECK(!ferror(r));
  fclose(r);

  r = fopen_ok(f, "r");
  CHECK(fgets(buf, 5, r));
  CHECK_STR_EQ(buf, "line");
  CHECK(fgets(buf, 5, r));
  CHECK_STR_EQ(buf, " 0 w");
  fclose(r);
  scratch_done(dir);
}

#define BULK (1u << 20)

TEST_CASE(fread_fwrite_in_odd_chunks, 30000, 0) {
  char dir[FS_PATH], f[FS_PATH];
  scratch_make(dir, sizeof(dir), "bulk");
  path_join(f, sizeof(f), dir, "f");
  uint64_t rng = test_seed();
  static uint8_t buf[20000];

  FILE *w = fopen_ok(f, "w");
  for (size_t off = 0; off < BULK;) {
    size_t n = 1 + test_rand(&rng) % sizeof(buf);
    if (n > BULK - off) {
      n = BULK - off;
    }
    pattern_fill(buf, n, 11, off);
    CHECK_EQ(fwrite(buf, 1, n, w), n);
    off += n;
  }
  CHECK_EQ(fclose(w), 0);
  CHECK_EQ(file_size(f), BULK);

  FILE *r = fopen_ok(f, "r");
  size_t off = 0;
  for (;;) {
    size_t n = 1 + test_rand(&rng) % sizeof(buf);
    size_t got = fread(buf, 1, n, r);
    if (got > 0 && -1 != pattern_find_mismatch(buf, got, 11, off)) {
      CHECK_MSG(false, "fread of %zu at %zu returned wrong bytes", n, off);
      break;
    }
    off += got;
    if (got < n) {
      break;
    }
  }
  CHECK_EQ(off, BULK);
  CHECK(feof(r));
  CHECK_EQ(fread(buf, 1, 1, r), 0);
  fclose(r);
  scratch_done(dir);
}

TEST(fseek_ftell_rewind) {
  char dir[FS_PATH], f[FS_PATH];
  scratch_make(dir, sizeof(dir), "fseek");
  path_join(f, sizeof(f), dir, "f");
  static uint8_t buf[10000];
  pattern_fill(buf, sizeof(buf), 12, 0);

  FILE *s = fopen_ok(f, "w+");
  CHECK_EQ(fwrite(buf, 1, sizeof(buf), s), sizeof(buf));
  CHECK_EQ(ftell(s), 10000);
  CHECK_EQ(fseek(s, 100, SEEK_SET), 0);
  CHECK_EQ(ftell(s), 100);
  CHECK_EQ(fgetc(s), buf[100]);
  CHECK_EQ(ftell(s), 101);
  CHECK_EQ(fseek(s, 50, SEEK_CUR), 0);
  CHECK_EQ(ftell(s), 151);
  CHECK_EQ(fgetc(s), buf[151]);
  CHECK_EQ(fseek(s, -1, SEEK_END), 0);
  CHECK_EQ(fgetc(s), buf[9999]);
  CHECK_EQ(fgetc(s), EOF);
  CHECK(feof(s));
  rewind(s);
  CHECK(!feof(s));
  CHECK_EQ(ftell(s), 0);
  CHECK_EQ(fgetc(s), buf[0]);

  CHECK_EQ(fseek(s, 20000, SEEK_SET), 0);
  CHECK_EQ(fputc('Z', s), 'Z');
  CHECK_EQ(fflush(s), 0);
  CHECK_EQ(file_size(f), 20001);
  CHECK_EQ(fseek(s, 10000, SEEK_SET), 0);
  static uint8_t hole[10001];
  CHECK_EQ(fread(hole, 1, sizeof(hole), s), sizeof(hole));
  for (size_t i = 0; i < 10000; i++) {
    if (hole[i]) {
      CHECK_MSG(false, "hole byte %zu is %02x", i, hole[i]);
      break;
    }
  }
  CHECK_EQ(hole[10000], 'Z');
  fclose(s);
  scratch_done(dir);
}

TEST(ungetc_pushes_back_one_byte) {
  char dir[FS_PATH], f[FS_PATH];
  scratch_make(dir, sizeof(dir), "ungetc");
  path_join(f, sizeof(f), dir, "f");
  REQUIRE(make_file(f, "abc", 3));

  FILE *s = fopen_ok(f, "r");
  CHECK_EQ(fgetc(s), 'a');
  CHECK_EQ(ungetc('a', s), 'a');
  CHECK_EQ(ftell(s), 0);
  CHECK_EQ(fgetc(s), 'a');
  CHECK_EQ(fgetc(s), 'b');
  CHECK_EQ(ungetc('X', s), 'X');
  CHECK_EQ(fgetc(s), 'X');
  CHECK_EQ(fgetc(s), 'c');
  CHECK_EQ(fgetc(s), EOF);
  CHECK(feof(s));
  CHECK_EQ(ungetc('Q', s), 'Q');
  CHECK(!feof(s));
  CHECK_EQ(fgetc(s), 'Q');
  CHECK_EQ(fgetc(s), EOF);
  CHECK_EQ(ungetc(EOF, s), EOF);

  CHECK_EQ(ungetc('Z', s), 'Z');
  CHECK_EQ(fseek(s, 1, SEEK_SET), 0);
  CHECK_EQ(fgetc(s), 'b');
  fclose(s);
  check_text(f, "abc");
  scratch_done(dir);
}

static int write_and_exit(void *arg) {
  FILE *s = fopen((const char *)arg, "w");
  if (!s) {
    return 2;
  }
  fputs("from child", s);
  return 0;
}

TEST(buffered_writes_reach_the_file) {
  char dir[FS_PATH], f[FS_PATH], g[FS_PATH];
  scratch_make(dir, sizeof(dir), "flush");
  path_join(f, sizeof(f), dir, "f");
  path_join(g, sizeof(g), dir, "g");

  FILE *s = fopen_ok(f, "w");
  fputs("abc", s);
  CHECK_EQ(fflush(s), 0);
  CHECK_EQ(file_size(f), 3);
  fputs("def", s);
  CHECK_EQ(fclose(s), 0);
  check_text(f, "abcdef");

  CHECK_EQ(test_wait(test_spawn(write_and_exit, g), 5000), 0);
  check_text(g, "from child");
  scratch_done(dir);
}

TEST(fflush_null_flushes_every_stream) {
  char dir[FS_PATH], f[FS_PATH], g[FS_PATH];
  scratch_make(dir, sizeof(dir), "flnull");
  path_join(f, sizeof(f), dir, "f");
  path_join(g, sizeof(g), dir, "g");
  FILE *a = fopen_ok(f, "w");
  FILE *b = fopen_ok(g, "w");
  fputs("first", a);
  fputs("second", b);
  CHECK_EQ(fflush(NULL), 0);
  CHECK_EQ(file_size(f), 5);
  CHECK_EQ(file_size(g), 6);
  fclose(a);
  fclose(b);
  scratch_done(dir);
}

TEST(fflush_null_reports_a_failed_write) {
#ifdef SIGPIPE
  signal(SIGPIPE, SIG_IGN);
#endif
  int fd[2];
  REQUIRE(0 == pipe(fd));
  close(fd[0]);
  FILE *s = fdopen(fd[1], "w");
  REQUIRE(s);
  int tries = 0;
  for (; tries < 200; tries++) {
    fputs("x", s);
    if (EOF == fflush(NULL)) {
      break;
    }
    usleep(5000);
  }
  CHECK_MSG(tries < 200, "fflush(NULL) succeeded 200 times into a closed pipe");
  CHECK(ferror(s));
  fclose(s);
}

TEST(fdopen_mode_decides_reads_and_writes) {
  char dir[FS_PATH], f[FS_PATH];
  scratch_make(dir, sizeof(dir), "fdopen");
  path_join(f, sizeof(f), dir, "f");
  REQUIRE(make_file(f, "abc", 3));

  int fd = open(f, O_RDWR);
  REQUIRE(fd >= 0);
  FILE *s = fdopen(fd, "r");
  REQUIRE(s);
  errno = 0;
  CHECK_EQ(fputc('X', s), EOF);
  CHECK_EQ(errno, EBADF);
  CHECK(ferror(s));
  fclose(s);
  check_text(f, "abc");

  fd = open(f, O_RDWR);
  REQUIRE(fd >= 0);
  s = fdopen(fd, "w");
  REQUIRE(s);
  errno = 0;
  CHECK_EQ(fgetc(s), EOF);
  CHECK_EQ(errno, EBADF);
  fclose(s);

  fd = open(f, O_RDWR);
  REQUIRE(fd >= 0);
  s = fdopen(fd, "r+");
  REQUIRE(s);
  CHECK_EQ(fgetc(s), 'a');
  CHECK_EQ(fseek(s, 0, SEEK_CUR), 0);
  CHECK_EQ(fputc('B', s), 'B');
  fclose(s);
  check_text(f, "aBc");

  fd = open(f, O_RDWR);
  REQUIRE(fd >= 0);
  errno = 0;
  CHECK(NULL == fdopen(fd, "x"));
  CHECK_EQ(errno, EINVAL);
  close(fd);
  scratch_done(dir);
}

TEST(switching_read_and_write_with_fseek) {
  char dir[FS_PATH], f[FS_PATH];
  scratch_make(dir, sizeof(dir), "rwswitch");
  path_join(f, sizeof(f), dir, "f");
  FILE *s = fopen_ok(f, "w+");
  fputs("0123456789", s);
  CHECK_EQ(fseek(s, 2, SEEK_SET), 0);
  CHECK_EQ(fgetc(s), '2');
  CHECK_EQ(fseek(s, 0, SEEK_CUR), 0);
  fputs("AB", s);
  CHECK_EQ(fseek(s, 0, SEEK_CUR), 0);
  CHECK_EQ(fgetc(s), '5');
  CHECK_EQ(fseek(s, 0, SEEK_SET), 0);
  char buf[16] = {0};
  CHECK_EQ(fread(buf, 1, 10, s), 10);
  CHECK_STR_EQ(buf, "012AB56789");
  CHECK_EQ(fseek(s, 0, SEEK_END), 0);
  fputs("!", s);
  fclose(s);
  check_text(f, "012AB56789!");
  scratch_done(dir);
}

TEST(getline_reads_lines_then_reports_eof) {
  char dir[FS_PATH], f[FS_PATH], empty[FS_PATH];
  scratch_make(dir, sizeof(dir), "getline");
  path_join(f, sizeof(f), dir, "f");
  path_join(empty, sizeof(empty), dir, "empty");
  static char content[700];
  strcpy(content, "one\n");
  memset(content + 4, 'x', 600);
  strcpy(content + 604, "\nlast");
  REQUIRE(make_file(f, content, strlen(content)));
  REQUIRE(make_file(empty, "", 0));

  FILE *s = fopen_ok(f, "r");
  char *line = NULL;
  size_t cap = 0;
  CHECK_EQ((ssize_t)getline(&line, &cap, s), 4);
  CHECK_STR_EQ(line, "one\n");
  CHECK_EQ((ssize_t)getline(&line, &cap, s), 601);
  CHECK_EQ(line ? line[599] : 0, 'x');
  CHECK_EQ((ssize_t)getline(&line, &cap, s), 4);
  CHECK_STR_EQ(line, "last");
  CHECK_EQ((ssize_t)getline(&line, &cap, s), -1);
  CHECK(feof(s));
  fclose(s);

  s = fopen_ok(empty, "r");
  CHECK_EQ((ssize_t)getline(&line, &cap, s), -1);
  fclose(s);
  free(line);
  scratch_done(dir);
}

TEST(write_to_read_only_stream_is_an_error) {
  char dir[FS_PATH], f[FS_PATH];
  scratch_make(dir, sizeof(dir), "ferror");
  path_join(f, sizeof(f), dir, "f");
  REQUIRE(make_file(f, "orig", 4));
  FILE *s = fopen_ok(f, "r");
  int put = fputs("XXXX", s);
  int flushed = fflush(s);
  CHECK_MSG(EOF == put || EOF == flushed, "fputs gave %d and fflush %d", put,
            flushed);
  CHECK(ferror(s));
  clearerr(s);
  CHECK(!ferror(s));
  fclose(s);
  check_text(f, "orig");
  scratch_done(dir);
}

TEST(remove_deletes_files_and_empty_dirs) {
  char dir[FS_PATH], f[FS_PATH], sub[FS_PATH], missing[FS_PATH];
  scratch_make(dir, sizeof(dir), "remove");
  path_join(f, sizeof(f), dir, "f");
  path_join(sub, sizeof(sub), dir, "sub");
  path_join(missing, sizeof(missing), dir, "missing");
  REQUIRE(make_file(f, "x", 1));
  REQUIRE_POSIX(mkdir(sub, 0755));

  CHECK_POSIX(remove(f));
  CHECK(!exists(f));
  CHECK_POSIX(remove(sub));
  CHECK(!exists(sub));
  errno = 0;
  CHECK_EQ(remove(missing), -1);
  CHECK_EQ(errno, ENOENT);
  scratch_done(dir);
}

TEST(setvbuf_buffering_modes) {
  char dir[FS_PATH], f[FS_PATH], g[FS_PATH], h[FS_PATH];
  scratch_make(dir, sizeof(dir), "setvbuf");
  path_join(f, sizeof(f), dir, "f");
  path_join(g, sizeof(g), dir, "g");
  path_join(h, sizeof(h), dir, "h");

  FILE *s = fopen_ok(f, "w");
  CHECK_EQ(setvbuf(s, NULL, _IONBF, 0), 0);
  fputs("abc", s);
  CHECK_EQ(file_size(f), 3);
  fclose(s);

  s = fopen_ok(g, "w");
  CHECK_EQ(setvbuf(s, NULL, _IOLBF, 64), 0);
  fputs("partial", s);
  fputs(" line\n", s);
  CHECK_EQ(file_size(g), 13);
  fclose(s);

  static char user_buf[16];
  s = fopen_ok(h, "w");
  CHECK_EQ(setvbuf(s, user_buf, _IOFBF, sizeof(user_buf)), 0);
  for (int i = 0; i < 10; i++) {
    fputs("0123", s);
  }
  fclose(s);
  check_text(h, "0123012301230123012301230123012301230123");
  scratch_done(dir);
}
