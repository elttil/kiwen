// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef PTHREAD_H
#define PTHREAD_H
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#ifdef __cplusplus
extern "C" {
#endif

#define DEFAULT_THREAD_STACK_SIZE 0x20000
// The most a PT_GNU_STACK request raises the default to.
#define DEFAULT_THREAD_STACK_MAX 0x800000

typedef struct {
  int od;
  uint64_t tid;
  void *stack;
  size_t stack_size;
  struct tls_tcb *tls;
  struct ugly_wrapper *wrapper;
  volatile int detach_state;
} _pthread;

typedef _pthread *pthread_t;

#define __INTERNAL_PTHREAD_COND_DEFAULT 0

struct __internal_cond_entry {
  volatile uint32_t barrier;
  struct __internal_cond_entry *next;
  struct __internal_cond_entry *prev;
};

typedef struct {
  uint8_t type;
  int state;
  pthread_t owner_thread;
  uint32_t lockers;
} pthread_mutex_t;

typedef struct {
  uint8_t type;
  pthread_mutex_t m;
  struct __internal_cond_entry *head;
  struct __internal_cond_entry *tail;
} pthread_cond_t;

struct thread_key_entry {
  void *value;
  pthread_t thread;
  struct thread_key_entry *next;
};

typedef struct {
  void (*destructor)(void *);
  pthread_mutex_t m;
  struct thread_key_entry *head;
} __pthread_key_t;

typedef __pthread_key_t *pthread_key_t;

#define __PTHREAD_COND_CREATE(_type)                                           \
  (pthread_cond_t) {                                                           \
    .type = (_type), .head = NULL, .tail = NULL,                               \
  }

#define PTHREAD_COND_INITIALIZER                                               \
  __PTHREAD_COND_CREATE(__INTERNAL_PTHREAD_COND_DEFAULT)

#define __INTERNAL_PTHREAD_MUTEX_NORMAL 0
#define __INTERNAL_PTHREAD_MUTEX_RECURSIVE 1

#define __INTERNAL_PTHREAD_MUTEX_STATE_UNLOCKED 0
#define __INTERNAL_PTHREAD_MUTEX_STATE_LOCKED 1

#define __PTHREAD_MUTEX_CREATE(_type)                                          \
  (pthread_mutex_t) {                                                          \
    .type = (_type), .state = __INTERNAL_PTHREAD_MUTEX_STATE_UNLOCKED,         \
    .owner_thread = NULL,                                                      \
  }

#define PTHREAD_MUTEX_INITIALIZER                                              \
  __PTHREAD_MUTEX_CREATE(__INTERNAL_PTHREAD_MUTEX_NORMAL)
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP                                 \
  __PTHREAD_MUTEX_CREATE(__INTERNAL_PTHREAD_MUTEX_RECURSIVE)

struct ugly_wrapper {
  __typeof__(void *(void *)) *entry;
  void *arg;
  void *retval;
  pthread_t thread;
};

#define __INTERNAL_PTHREAD_JOINABLE 0
#define __INTERNAL_PTHREAD_DETACHED 1
#define __INTERNAL_PTHREAD_EXITING 2

#define PTHREAD_CREATE_JOINABLE __INTERNAL_PTHREAD_JOINABLE
#define PTHREAD_CREATE_DETACHED __INTERNAL_PTHREAD_DETACHED

typedef struct {
  int detach_state;
  size_t stack_size;
} pthread_attr_t;

#define PTHREAD_MUTEX_NORMAL __INTERNAL_PTHREAD_MUTEX_NORMAL
#define PTHREAD_MUTEX_RECURSIVE __INTERNAL_PTHREAD_MUTEX_RECURSIVE
#define PTHREAD_MUTEX_DEFAULT PTHREAD_MUTEX_NORMAL

typedef struct {
  int type;
} pthread_mutexattr_t;

typedef struct {
  int x;
} pthread_condattr_t;

#define __INTERNAL_PTHREAD_ONCE_FIRST 0
#define __INTERNAL_PTHREAD_ONCE_RUNNING 1
#define __INTERNAL_PTHREAD_ONCE_DONE 2

#define PTHREAD_ONCE_INIT __INTERNAL_PTHREAD_ONCE_FIRST

typedef volatile int pthread_once_t;

pthread_t pthread_self(void);
int pthread_kill(pthread_t thread, int sig);

int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                   __typeof__(void *(void *)) *start_routine, void *arg);
int pthread_join(pthread_t thread, void **retval);
int pthread_detach(pthread_t thread);
// Declared for gthr-posix.h's weak reference; deliberately not defined.
int pthread_cancel(pthread_t thread);
__attribute__((noreturn)) void pthread_exit(void *retval);

int pthread_attr_init(pthread_attr_t *attr);
int pthread_attr_destroy(pthread_attr_t *attr);
int pthread_attr_setdetachstate(pthread_attr_t *attr, int detachstate);
int pthread_attr_getdetachstate(const pthread_attr_t *attr, int *detachstate);
int pthread_attr_setstacksize(pthread_attr_t *attr, size_t stacksize);
int pthread_attr_getstacksize(const pthread_attr_t *attr, size_t *stacksize);

int pthread_mutex_init(pthread_mutex_t *mutex,
                       const pthread_mutexattr_t *mutexattr);
int pthread_mutex_lock(pthread_mutex_t *mutex);
int pthread_mutex_trylock(pthread_mutex_t *mutex);
int pthread_mutex_unlock(pthread_mutex_t *mutex);
int pthread_mutex_timedlock(pthread_mutex_t *__restrict mutex,
                            const struct timespec *__restrict abstime);
int pthread_mutex_destroy(pthread_mutex_t *mutex);

int pthread_mutexattr_init(pthread_mutexattr_t *attr);
int pthread_mutexattr_destroy(pthread_mutexattr_t *attr);
int pthread_mutexattr_settype(pthread_mutexattr_t *attr, int type);
int pthread_mutexattr_gettype(const pthread_mutexattr_t *__restrict attr,
                              int *__restrict type);

int pthread_cond_init(pthread_cond_t *__restrict cond,
                      const pthread_condattr_t *__restrict attr);
int pthread_cond_destroy(pthread_cond_t *cond);
int pthread_cond_wait(pthread_cond_t *__restrict cond,
                      pthread_mutex_t *__restrict mutex);
int pthread_cond_timedwait(pthread_cond_t *__restrict cond,
                           pthread_mutex_t *__restrict mutex,
                           const struct timespec *__restrict abstime);
int pthread_cond_signal(pthread_cond_t *cond);
int pthread_cond_broadcast(pthread_cond_t *cond);

int pthread_equal(pthread_t t1, pthread_t t2);

int pthread_key_create(pthread_key_t *key, void (*destructor)(void *));
int pthread_key_delete(pthread_key_t key);

void *pthread_getspecific(pthread_key_t key);
int pthread_setspecific(pthread_key_t key, const void *value);

int pthread_once(pthread_once_t *control, void (*init)(void));
#ifdef __cplusplus
}
#endif
#endif // PTHREAD_H
