// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#ifndef STRING_H
#define STRING_H
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include <stdint.h>

void *memchr(const void *s, int c, size_t n);
char *strerror(int errnum);
void *memset(void *s, int c, size_t n);
volatile void *memset_v(volatile void *s, int c, size_t n);
void *memcpy(void *dest, const void *src, size_t n);
volatile void *memcpy_v(volatile void *dest, const volatile void *src,
                        size_t n);
int strcmp(const char *s1, const char *s2);
char *strcpy(char *dest, const char *src);
size_t strlen(const char *s);
size_t strnlen(const char *s, size_t maxlen);
int sscanf(const char *s, const char *__restrict format, ...);
char *strchr(const char *s, int c);
char *strrchr(const char *s, int c);
int strncmp(const char *s1, const char *s2, size_t n);
char *strncpy(char *s1, const char *s2, size_t n);
size_t strlcpy(char *s1, const char *s2, size_t n);
size_t strcspn(const char *s1, const char *s2);
char *strpbrk(const char *s1, const char *s2);
size_t strspn(const char *s1, const char *s2);
void *memmove(void *s1, const void *s2, size_t n);
char *strdup(const char *s);
char *strndup(const char *s, size_t size);
char *strstr(const char *s1, const char *s2);
int strncasecmp(const char *s1, const char *s2, size_t n);
int strcasecmp(const char *s1, const char *s2);
char *strtok(char *__restrict s, const char *__restrict sep);
char *strtok_r(char *__restrict s, const char *__restrict sep,
               char **__restrict state);
char *strcat(char *__restrict s1, const char *__restrict s2);
char *strncat(char *__restrict s1, const char *__restrict s2, size_t n);
int strcoll(const char *s1, const char *s2);
size_t strxfrm(char *__restrict dst, const char *__restrict src, size_t n);
int memcmp(const void *s1, const void *s2, size_t n);
char *strerror(int errnum);
#ifdef __cplusplus
}
#endif
#endif
