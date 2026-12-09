// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#ifndef STDLIB_H
#define STDLIB_H
#ifdef __cplusplus
extern "C" {
#endif
#include <limits.h>
#include <stddef.h>
#define RAND_MAX 0x7fffffff
#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1

typedef size_t size_t; // only for 32 bit

void *malloc(size_t s);
void *calloc(size_t nelem, size_t elsize);
void *allocarray(size_t nmemb, size_t size);
void *reallocarray(void *ptr, size_t nmemb, size_t size);
void *realloc(void *ptr, size_t size);
void free(void *p);
// Temporary diagnostic
void malloc_debug_stats(size_t *out_slab_used, size_t *out_slab_capacity,
                        size_t *out_large_total_mapped,
                        size_t *out_large_total_unmapped);
int rand(void);
void srand(unsigned int seed);
unsigned long strtoul(const char *__restrict str, char **__restrict endptr,
                      int base);
long strtol(const char *str, char **__restrict endptr, int base);
long long strtoll(const char *str, char **__restrict endptr, int base);
void abort(void);
int abs(int i);
long labs(long i);
long long llabs(long long i);
unsigned long long strtoull(const char *__restrict str, char **__restrict endptr,
                            int base);
void *bsearch(const void *key, const void *base, size_t nel, size_t width,
              int (*compar)(const void *, const void *));
void qsort(void *base, size_t nel, size_t width,
           int (*compar)(const void *, const void *));
int atexit(void (*func)(void));
int __cxa_atexit(void (*func)(void *), void *arg, void *dso);
int mkstemp(char *tmpl);
char *mktemp(char *tmpl);
long double strtold(const char *__restrict nptr, char **__restrict endptr);
float strtof(const char *__restrict nptr, char **__restrict endptr);
int system(const char *command);
double atof(const char *str);
double strtod(const char *__restrict nptr, char **__restrict endptr);
int atoi(const char *str);
long atol(const char *nptr);
long long atoll(const char *nptr);
int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);
int putenv(char *string);
char *getenv(const char *name);
char *realpath(const char *path, char *resolved);
void exit(int status);
size_t mbstowcs(wchar_t *dst, const char *src, size_t n);
size_t wcstombs(char *dst, const wchar_t *src, size_t n);
int mblen(const char *s, size_t n);
int mbtowc(wchar_t *pwc, const char *s, size_t n);
int wctomb(char *s, wchar_t wc);
#define MB_CUR_MAX ((size_t)1)

typedef struct {
  int quot;
  int rem;
} div_t;
typedef struct {
  long quot;
  long rem;
} ldiv_t;
typedef struct {
  long long quot;
  long long rem;
} lldiv_t;
div_t div(int num, int den);
ldiv_t ldiv(long num, long den);
lldiv_t lldiv(long long num, long long den);

void _Exit(int status) __attribute__((noreturn));
#ifdef __cplusplus
}
#endif
#endif
