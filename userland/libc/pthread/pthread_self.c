// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <pthread.h>
#include <sathread.h>
#include <stdbool.h>
#include <stddef.h>
#include <tls.h>
#include <unistd.h>

pthread_t *__internal_get_current_pthread();
void __pthread_live_fork_child(pthread_t self);

static _pthread main_thread;
static pthread_t main = &main_thread;
static bool main_ready = false;

static void take_own_handle(pthread_t t) {
  if (ERROR_SUCCESS != sa_thread_self(&t->od, &t->tid)) {
    t->od = -1;
    t->tid = 0;
  }
}

pthread_t pthread_self(void) {
  pthread_t *t = __internal_get_current_pthread();
  if (*t) {
    return *t;
  }

  *t = main;
  if (!main_ready) {
    main_ready = true;
    take_own_handle(main);
    main->stack = NULL;
    main->tls = tls_self();
    main->wrapper = NULL;
  }
  return main;
}

bool __pthread_main_holds_od(int od) {
  return main_ready && od == main->od;
}

void __pthread_main_replace_od(int old_od, int new_od) {
  if (main_ready && old_od == main->od) {
    main->od = new_od;
  }
}

// The copied od names the parent's thread, not the child's one.
void __pthread_fork_child(void) {
  pthread_t self = *__internal_get_current_pthread();
  __pthread_live_fork_child(self);
  if (main != self) {
    main->od = -1;
  }
  if (!self) {
    return;
  }
  if (-1 != self->od) {
    UNUSED(sa_close(self->od));
  }
  take_own_handle(self);
}
