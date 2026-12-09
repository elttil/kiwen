// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <lock.h>
#include <stdio.h>
#include <tls.h>

void flockfile(FILE *stream) {
  void *self = tls_self();
  if (self == __atomic_load_n(&stream->lock_owner, __ATOMIC_RELAXED)) {
    stream->lock_count++;
    return;
  }
  __lock(&stream->lock);
  __atomic_store_n(&stream->lock_owner, self, __ATOMIC_RELAXED);
  stream->lock_count = 1;
}

int ftrylockfile(FILE *stream) {
  void *self = tls_self();
  if (self == __atomic_load_n(&stream->lock_owner, __ATOMIC_RELAXED)) {
    stream->lock_count++;
    return 0;
  }
  if (0 != a_cas(&stream->lock, 0, 1)) {
    return -1;
  }
  __atomic_store_n(&stream->lock_owner, self, __ATOMIC_RELAXED);
  stream->lock_count = 1;
  return 0;
}

void funlockfile(FILE *stream) {
  if (0 != --stream->lock_count) {
    return;
  }
  __atomic_store_n(&stream->lock_owner, NULL, __ATOMIC_RELAXED);
  __unlock(&stream->lock);
}
