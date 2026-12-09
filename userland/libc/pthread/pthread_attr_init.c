// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <pthread.h>
#include <typedefs.h>

extern u64 __image_stack_request;

size_t __pthread_default_stack_size(void) {
  if (__image_stack_request <= DEFAULT_THREAD_STACK_SIZE) {
    return DEFAULT_THREAD_STACK_SIZE;
  }
  if (__image_stack_request >= DEFAULT_THREAD_STACK_MAX) {
    return DEFAULT_THREAD_STACK_MAX;
  }
  return __image_stack_request;
}

int pthread_attr_init(pthread_attr_t *attr) {
  attr->detach_state = PTHREAD_CREATE_JOINABLE;
  attr->stack_size = __pthread_default_stack_size();
  return 0;
}
