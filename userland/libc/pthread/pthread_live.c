// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <lock.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>

// Threads from pthread_create() whose handle libc has not closed yet.
struct live {
  pthread_t thread;
  struct live *next;
};

static struct live *head;
// A leaf: nothing is called while it is held.
static volatile int live_lock;

bool __pthread_live_add(pthread_t thread) {
  struct live *node = malloc(sizeof(*node));
  if (!node) {
    return false;
  }
  node->thread = thread;
  __lock(&live_lock);
  node->next = head;
  head = node;
  __unlock(&live_lock);
  return true;
}

void __pthread_live_remove(pthread_t thread) {
  struct live *found = NULL;
  __lock(&live_lock);
  for (struct live **p = &head; *p; p = &(*p)->next) {
    if ((*p)->thread == thread) {
      found = *p;
      *p = found->next;
      break;
    }
  }
  __unlock(&live_lock);
  free(found);
}

bool __pthread_live_holds_od(int od) {
  bool held = false;
  __lock(&live_lock);
  for (struct live *n = head; n; n = n->next) {
    if (n->thread->od == od) {
      held = true;
    }
  }
  __unlock(&live_lock);
  return held;
}

void __pthread_live_replace_od(int old_od, int new_od) {
  __lock(&live_lock);
  for (struct live *n = head; n; n = n->next) {
    if (n->thread->od == old_od) {
      n->thread->od = new_od;
    }
  }
  __unlock(&live_lock);
}

void __pthread_live_fork_lock(void) {
  __lock(&live_lock);
}

void __pthread_live_fork_unlock(void) {
  __unlock(&live_lock);
}

// The other threads do not exist in a fork child, and their copied handles
// name the parent's threads: those stay ordinary ods a program may close.
void __pthread_live_fork_child(pthread_t self) {
  struct live *n = head;
  head = NULL;
  while (n) {
    struct live *next = n->next;
    if (n->thread == self) {
      n->next = head;
      head = n;
    } else {
      free(n);
    }
    n = next;
  }
}
