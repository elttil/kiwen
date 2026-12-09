// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdlib.h>

// Exactly one of `plain` and `func` is set.
struct atexit_handler {
  void (*plain)(void);
  void (*func)(void *);
  void *arg;
  struct atexit_handler *next;
};

static struct atexit_handler *handlers;

static int push(void (*plain)(void), void (*func)(void *), void *arg) {
  struct atexit_handler *handler = malloc(sizeof(*handler));
  if (!handler) {
    errno = ENOMEM;
    return -1;
  }
  handler->plain = plain;
  handler->func = func;
  handler->arg = arg;
  handler->next = handlers;
  handlers = handler;
  return 0;
}

// What C++ static destructors register through. Everything is linked
// statically, so `dso` names nothing that could be unloaded.
int __cxa_atexit(void (*func)(void *), void *arg, void *dso) {
  (void)dso;
  return push(NULL, func, arg);
}

// Pushed at the head, so exit() runs them in reverse order of registration.
int atexit(void (*func)(void)) {
  return push(func, NULL, NULL);
}

void __atexit_run(void) {
  // Unlinked before the call: a handler that calls exit() must not rerun it.
  while (handlers) {
    struct atexit_handler *handler = handlers;
    handlers = handler->next;
    struct atexit_handler h = *handler;
    free(handler);
    if (h.plain) {
      h.plain();
    } else {
      h.func(h.arg);
    }
  }
}
