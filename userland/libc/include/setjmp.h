// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#ifndef SETJMP_H
#define SETJMP_H
#ifdef __cplusplus
extern "C" {
#endif

// setjmp/setjmp.s writes this by offset.
typedef struct __jmp_buf_tag {
  unsigned long regs[8]; // rbx, rbp, r12, r13, r14, r15, rsp, rip
  int mask_saved;
  unsigned long mask; // a sigset_t
} jmp_buf[1];
typedef jmp_buf sigjmp_buf;

int setjmp(jmp_buf) __attribute__((returns_twice));
int _setjmp(jmp_buf) __attribute__((returns_twice));
__attribute__((noreturn)) void _longjmp(jmp_buf, int);
__attribute__((noreturn)) void longjmp(jmp_buf, int);
int sigsetjmp(sigjmp_buf, int savemask) __attribute__((returns_twice));
__attribute__((noreturn)) void siglongjmp(sigjmp_buf, int);
#ifdef __cplusplus
}
#endif
#endif
