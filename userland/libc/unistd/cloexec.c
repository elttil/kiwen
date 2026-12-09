// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <stdlib.h>
#include <unistd.h>

#include <lock.h>

struct cloexec {
  int od;
  struct cloexec *next;
};

static struct cloexec *cloexec_head;
static volatile int cloexec_lock;

void __cloexec_fork_lock(void) {
  __lock(&cloexec_lock);
}

void __cloexec_fork_unlock(void) {
  __unlock(&cloexec_lock);
}

static struct cloexec *unlink_od(int od) {
  for (struct cloexec **p = &cloexec_head; *p; p = &(*p)->next) {
    if (od == (*p)->od) {
      struct cloexec *found = *p;
      *p = found->next;
      return found;
    }
  }
  return NULL;
}

bool __cloexec_get(int od) {
  bool found = false;
  __lock(&cloexec_lock);
  for (struct cloexec *c = cloexec_head; c; c = c->next) {
    if (od == c->od) {
      found = true;
      break;
    }
  }
  __unlock(&cloexec_lock);
  return found;
}

err_t __cloexec_set(int od, bool on) {
  struct cloexec *node = NULL;
  if (on && !(node = malloc(sizeof(*node)))) {
    return ERROR_NO_MEMORY;
  }
  __lock(&cloexec_lock);
  struct cloexec *old = unlink_od(od);
  if (node) {
    node->od = od;
    node->next = cloexec_head;
    cloexec_head = node;
  }
  __unlock(&cloexec_lock);
  free(old);
  return ERROR_SUCCESS;
}

void __cloexec_forget(int od) {
  if (!__atomic_load_n(&cloexec_head, __ATOMIC_ACQUIRE)) {
    return;
  }
  __lock(&cloexec_lock);
  struct cloexec *old = unlink_od(od);
  __unlock(&cloexec_lock);
  free(old);
}

void __cloexec_forget_all_except(const int *keep, u64 count) {
  struct cloexec *dropped = NULL;
  __lock(&cloexec_lock);
  struct cloexec **p = &cloexec_head;
  while (*p) {
    struct cloexec *c = *p;
    bool kept = false;
    for (u64 i = 0; i < count && !kept; i++) {
      kept = (keep[i] == c->od);
    }
    if (kept) {
      p = &c->next;
      continue;
    }
    *p = c->next;
    c->next = dropped;
    dropped = c;
  }
  __unlock(&cloexec_lock);
  while (dropped) {
    struct cloexec *next = dropped->next;
    free(dropped);
    dropped = next;
  }
}

void __cloexec_close_marked(void) {
  __lock(&cloexec_lock);
  struct cloexec *c = cloexec_head;
  cloexec_head = NULL;
  __unlock(&cloexec_lock);
  while (c) {
    struct cloexec *next = c->next;
    UNUSED(sa_close(c->od));
    free(c);
    c = next;
  }
}
