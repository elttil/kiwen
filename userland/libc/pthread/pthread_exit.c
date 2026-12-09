// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <atomic.h>
#include <pthread.h>
#include <stdlib.h>
#include <syscall.h>
#include <syscalls.h>
#include <tls.h>
#include <unistd.h>

void __async_fs_thread_exit(void);
void __pthread_live_remove(pthread_t thread);

// Nothing after the munmap may touch the stack it just removed.
__attribute__((noreturn)) static void unmap_stack_and_exit(void *stack,
                                                           u64 length) {
  __asm__ volatile("syscall\n"
                   "mov %3, %%rdi\n"
                   "xor %%esi, %%esi\n"
                   "syscall\n"
                   "ud2"
                   :
                   : "D"((u64)SYS_MUNMAP), "S"(stack), "d"(length),
                     "i"(SYS_THREAD_EXIT)
                   : "rcx", "r11", "memory");
  __builtin_unreachable();
}

static __attribute__((noreturn)) void thread_exit(void) {
  (void)syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
  __builtin_unreachable();
}

void pthread_exit(void *retval) {
  pthread_t self = pthread_self();
  if (self->wrapper) {
    self->wrapper->retval = retval;
  }
  __async_fs_thread_exit();

  int prev = a_swap(&self->detach_state, __INTERNAL_PTHREAD_EXITING);
  if (__INTERNAL_PTHREAD_DETACHED != prev || !self->stack) {
    thread_exit();
  }

  void *stack = self->stack;
  size_t stack_size = self->stack_size;
  struct tls_tcb *tls = self->tls;
  __pthread_live_remove(self);
  UNUSED(sa_close(self->od));
  free(self->wrapper);
  free(self);
  // FS.BASE points into this: no __thread access from here on.
  tls_destroy(tls);
  unmap_stack_and_exit(stack, stack_size);
}
