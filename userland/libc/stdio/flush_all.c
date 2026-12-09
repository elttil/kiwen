// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <lock.h>
#include <stdio.h>
#include <tls.h>

// Drained by exit(). Never register the stack FILEs of vdprintf()/sprintf()/
// snprintf(): they die with their caller's frame.
static FILE *g_streams = NULL;
// Taken before any FILE's own lock, never after one.
static volatile int g_streams_lock;

void __stdio_register(FILE *f) {
  if (!f) {
    return;
  }
  __lock(&g_streams_lock);
  f->next_stream = g_streams;
  g_streams = f;
  __unlock(&g_streams_lock);
}

void __stdio_unregister(FILE *f) {
  if (!f) {
    return;
  }
  __lock(&g_streams_lock);
  FILE **link = &g_streams;
  while (*link) {
    if (*link == f) {
      *link = f->next_stream;
      f->next_stream = NULL;
      break;
    }
    link = &(*link)->next_stream;
  }
  __unlock(&g_streams_lock);
}

int __stdio_flush_all(void) {
  int rc = 0;
  __lock(&g_streams_lock);
  for (FILE *f = g_streams; f; f = f->next_stream) {
    // A read-only stream has nothing to flush, and its lock may be held by
    // a thread parked in a read for as long as input takes.
    if (!f->can_write) {
      continue;
    }
    if (EOF == fflush(f)) {
      rc = EOF;
    }
  }
  __unlock(&g_streams_lock);
  return rc;
}

void __stdio_fork_lock(void) {
  __lock(&g_streams_lock);
}

// In the child only the forking thread exists, so a lock some other thread
// held at the fork would never be released.
void __stdio_fork_child(void) {
  void *self = tls_self();
  for (FILE *f = g_streams; f; f = f->next_stream) {
    if (f->lock_owner != self) {
      f->lock = 0;
      f->lock_owner = NULL;
      f->lock_count = 0;
    }
  }
  __unlock(&g_streams_lock);
}

void __stdio_fork_parent(void) {
  __unlock(&g_streams_lock);
}
