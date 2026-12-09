// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>

void siglongjmp(sigjmp_buf env, int val) {
  if (env->mask_saved) {
    sigprocmask(SIG_SETMASK, &env->mask, NULL);
  }
  longjmp(env, val);
}
