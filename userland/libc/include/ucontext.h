// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <signal.h>

struct {
  int empty;
} typedef stack_t;
struct {
  int empty;
} typedef mcontext_t;

typedef struct ucontext_t {
  struct ucontext_t *uc_link;
  sigset_t uc_sigmask;
  stack_t uc_stack;
  mcontext_t uc_mcontext;
} ucontext_t;
