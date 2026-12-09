// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef TLS_H
#define TLS_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <typedefs.h>

// What FS.BASE points at. The thread's __thread variables sit directly
// below it (the x86-64 "variant II" layout), and `self` is how code reads
// FS.BASE back: `mov %fs:0, %rax`.
struct tls_tcb {
  struct tls_tcb *self;
  // What tls_destroy() unmaps; NULL for the first thread's, which is static.
  void *mapping;
  u64 mapping_length;
};

// A fresh TLS block for another thread, initialised from the program's
// PT_TLS template; pass the result as thread_start's fsbase.
err_t tls_create(struct tls_tcb **out);
// Only once nothing runs on it any more.
void tls_destroy(struct tls_tcb *tcb);
// The calling thread's.
struct tls_tcb *tls_self(void);

// Called by _libc_setup() before anything else, and again once the default
// allocator exists, for a template too large for the static first block.
void __libc_tls_init(void);
void __libc_tls_init_late(void);
#ifdef __cplusplus
}
#endif
#endif // TLS_H
