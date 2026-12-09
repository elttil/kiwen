// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <tls.h>
#include <unistd.h>

void __pthread_live_remove(pthread_t thread);

int pthread_join(pthread_t thread, void **retval) {
  if (__INTERNAL_PTHREAD_DETACHED == thread->detach_state) {
    return EINVAL;
  }
  uint8_t rc;
  err_t e;
  if (ERROR_SUCCESS != (e = waitod(thread->od, &rc, NULL))) {
    // FIXME: It may not be entirely correct.
    return error_to_errno(e);
  }
  munmap(thread->stack, thread->stack_size);
  tls_destroy(thread->tls);
  if (retval) {
    *retval = thread->wrapper->retval;
  }
  free(thread->wrapper);
  __pthread_live_remove(thread);
  UNUSED(sa_close(thread->od));
  free(thread);
  return 0;
}
