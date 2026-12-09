// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef TEST_FS_UTIL_H
#define TEST_FS_UTIL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define FS_PATH 256

// Directory holding every scratch directory: "/" in the guest, $TEST_FS_ROOT
// on the host.
const char *fs_root(void);

// Makes a fresh, empty "<root>/tfs-<pid>-<tag>" in `out`; aborts the test on
// failure.
void scratch_make(char *out, size_t size, const char *tag);
void scratch_done(const char *dir);
// Everything under and including `path`; false if anything is left.
bool rm_tree(const char *path);

void path_join(char *out, size_t size, const char *dir, const char *name);

bool write_all(int fd, const void *buf, size_t n);
// Until n bytes or EOF; -1 for an error before the first byte.
ssize_t read_full(int fd, void *buf, size_t n);
bool make_file(const char *path, const void *data, size_t n);
// The whole file, malloc'd, or NULL.
void *slurp(const char *path, size_t *out_n);
// -1 if it cannot be stat'ed.
long long file_size(const char *path);
bool exists(const char *path);
void check_file(const char *path, const void *want, size_t n);
void check_text(const char *path, const char *want);

uint8_t pattern_at(uint64_t salt, uint64_t offset);
void pattern_fill(uint8_t *buf, size_t n, uint64_t salt, uint64_t offset);
// Index of the first byte that differs from the pattern, or -1.
long long pattern_find_mismatch(const uint8_t *buf, size_t n, uint64_t salt,
                                uint64_t offset);

// Names in `dir` other than "." and "..", malloc'd; NULL if opendir fails.
// `dots` counts "." and ".." seen.
char **list_dir(const char *dir, size_t *out_count, int *dots);
void free_list(char **names, size_t count);

void sleep_ms(uint64_t ms);
uint64_t elapsed_ms(uint64_t start_ns);

// fn in a forked child, so a libc that aborts instead of returning cannot
// take the test with it. FN_ABORTED when it exited 1 without returning.
#define FN_ABORTED (-2)
#define FN_TIMEOUT (-3)
int isolated(int (*fn)(void *), void *arg, uint64_t timeout_ms);
// For isolated() bodies: 0 for success, else 100 + errno (capped).
int errno_code(int r);
int code_errno(int code);

#endif
