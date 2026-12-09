// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <pthread.h>
#include <sathread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <tls.h>

#define PAGE_SIZE 0x1000

size_t __pthread_default_stack_size(void);
bool __pthread_live_add(pthread_t thread);
void __pthread_live_remove(pthread_t thread);

vaddr_t fsbase = 0;

__thread pthread_t current_thread = NULL;

pthread_t *__internal_get_current_pthread() {
  return &current_thread;
}

void thread_wrapper(struct ugly_wrapper *wrapper) {
  current_thread = wrapper->thread;
  pthread_exit(wrapper->entry(wrapper->arg));
}

int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                   __typeof__(void *(void *)) *start_routine, void *arg) {
  _pthread *thread_ptr = malloc(sizeof(_pthread));
  if (!thread_ptr) {
    return ENOMEM;
  }
  *thread = thread_ptr;
  thread_ptr->detach_state = __INTERNAL_PTHREAD_JOINABLE;

  struct ugly_wrapper *wrapper = malloc(sizeof(struct ugly_wrapper));
  if (!wrapper) {
    free(thread_ptr);
    return ENOMEM;
  }
  wrapper->entry = start_routine;
  wrapper->arg = arg;
  wrapper->thread = thread_ptr;
  thread_ptr->wrapper = wrapper;
  thread_ptr->od = -1;
  if (!__pthread_live_add(thread_ptr)) {
    free(wrapper);
    free(thread_ptr);
    return ENOMEM;
  }

  size_t size = attr ? attr->stack_size : __pthread_default_stack_size();
  thread_ptr->stack_size = (size + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);

  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_mmap(NULL, thread_ptr->stack_size, PROT_READ | PROT_WRITE,
                   MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &thread_ptr->stack))) {
    goto fail_stack;
  }
  if (ERROR_SUCCESS != (e = tls_create(&thread_ptr->tls))) {
    goto fail_tls;
  }
  u64 *top = (u64 *)((u8 *)thread_ptr->stack + thread_ptr->stack_size);
  // As if called: rsp is 8 mod 16, over a null return slot.
  top[-1] = 0;

  struct thread_start start = {
      .entry = (vaddr_t)thread_wrapper,
      .arg = (vaddr_t)wrapper,
      .stack = (vaddr_t)&top[-1],
      .fsbase = (vaddr_t)thread_ptr->tls,
  };
  if (ERROR_SUCCESS !=
      (e = sa_thread_create(&start, sa_default_allocator(),
                            sa_default_allocator(), &thread_ptr->od,
                            &thread_ptr->tid))) {
    goto fail_thread;
  }

  // Only now: a detached thread frees itself, and the kernel writes its od
  // into thread_ptr on the way out of sa_thread_create().
  if (attr && PTHREAD_CREATE_DETACHED == attr->detach_state) {
    return pthread_detach(thread_ptr);
  }
  return 0;

fail_thread:
  tls_destroy(thread_ptr->tls);
fail_tls:
  UNUSED(sa_munmap(thread_ptr->stack, thread_ptr->stack_size));
fail_stack:
  __pthread_live_remove(thread_ptr);
  free(wrapper);
  free(thread_ptr);
  return error_to_errno(e);
}
