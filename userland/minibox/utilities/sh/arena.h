/*
Copyright (c) 2026 Anton Kling <anton@kling.gg>
SPDX-License-Identifier: 0BSD OR MIT
No Rights Reserved
*/
/*
Extremely simple, header-only, C89 compatible arena allocator.

Include:
  #define ARENA_IMPLEMENTATION
  #include "arena.h"

Usage:
  arena_ctx ctx = NULL;
  char *str = arena_alloc(&ctx, 256);
  strcpy(str, "Hello, world!");
  arena_free(&ctx);

Optional Settings (must be added before the #inlcude statement):
  #define ARENA_CHUNK_SIZE <insert preferred size here>

This header can be used like any other library by compiling it as such:
  cc -c -x c -O2 -DARENA_IMPLEMENTATION arena.h -o arena.o

Then include "arena.h" in your program and link the program with arena.o
*/

#ifndef ARENA_H
#define ARENA_H
#include <stddef.h>
#include <stdlib.h>

#ifndef ARENA_CHUNK_SIZE
#define ARENA_CHUNK_SIZE (8192)
#endif

struct chunk {
  char *base;
  size_t size;
  size_t capacity;
  struct chunk *next;
};

typedef struct chunk *arena_ctx;

void *arena_alloc(arena_ctx *ctx, size_t size);
void *arena_allocarray(arena_ctx *ctx, size_t nmemb, size_t size);
void *arena_calloc(arena_ctx *ctx, size_t nmemb, size_t size);

void arena_free(arena_ctx *ctx);

#endif /* ARENA_H */

#ifdef ARENA_IMPLEMENTATION
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static bool arena_add_chunk(arena_ctx *ctx, size_t size) {
  struct chunk *c = malloc(sizeof(struct chunk));
  if (!c) {
    return false;
  }
  c->size = 0;
  c->capacity = (size > ARENA_CHUNK_SIZE) ? size : ARENA_CHUNK_SIZE;
  c->base = malloc(c->capacity);
  if (!c->base) {
    free(c);
    return false;
  }

  c->next = *ctx;
  *ctx = c;
  return true;
}

void arena_free(arena_ctx *ctx) {
  struct chunk *c = *ctx;
  for (; c;) {
    struct chunk *next = c->next;
    free(c->base);
    free(c);
    c = next;
  }
  *ctx = NULL;
}

void *arena_alloc(arena_ctx *ctx, size_t size) {
  arena_ctx c;
  void *r;
  if (!(*ctx) || (*ctx)->size + size > (*ctx)->capacity) {
    if (!arena_add_chunk(ctx, size)) {
      return NULL;
    }
  }

  c = *ctx;
  r = c->base + c->size;
  c->size += size;
  return r;
}

#define MUL_NO_OVERFLOW (1UL << (sizeof(size_t) * 4))

void *arena_allocarray(arena_ctx *ctx, size_t nmemb, size_t size) {
  if ((nmemb >= MUL_NO_OVERFLOW || size >= MUL_NO_OVERFLOW) && nmemb > 0 &&
      SIZE_MAX / nmemb < size) {
    return NULL;
  }

  return arena_alloc(ctx, nmemb * size);
}

void *arena_calloc(arena_ctx *ctx, size_t nmemb, size_t size) {
  void *rc = arena_allocarray(ctx, nmemb, size);
  if (!rc) {
    return NULL;
  }
  memset(rc, 0, nmemb * size);
  return rc;
}

#endif /* ARENA_IMPLEMENTATION */

#ifdef ARENA_MALLOC_REPLACE_CTX

#ifdef ARENA_IMPLEMENTATION

arena_ctx ARENA_MALLOC_REPLACE_CTX = NULL;

#else

#ifndef DEF_SYMBOL
#define DEF_SYMBOL
extern arena_ctx ARENA_MALLOC_REPLACE_CTX;
#endif DEF_SYMBOL

#endif /* ARENA_IMPLEMENTATION */

#define malloc(s) arena_alloc(&ARENA_MALLOC_REPLACE_CTX, s)
#define free(expr) (void)expr;
#endif /* ARENA_MALLOC_REPLACE */
