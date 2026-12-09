// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef SYSCALL_H
#define SYSCALL_H
#include <typedefs.h>

// The register frame asm_syscall_handler() (arch/amd64/idt_asm.s)
// pushes, in push order. rax is absent on purpose: it carries
// syscall_handler()'s return value back to userland and is never
// restored from here.
//
// rcx holds the user rip and r11 the user rflags, per the SYSCALL
// instruction - so rewriting those two entries is what redirects
// userland somewhere else on the way out.
struct syscall_arguments {
  u64 rbx;
  u64 rcx;
  u64 rdx;
  u64 rsi;
  u64 rdi;
  u64 rbp;
  u64 r8;
  u64 r9;
  u64 r10;
  u64 r11;
  u64 r12;
  u64 r13;
  u64 r14;
  u64 r15;
  u64 rsp;
} __attribute__((packed));

void setup_syscall(void);
void syscall_init(void);
u64 syscall_handler(struct syscall_arguments *regs);
#endif // SYSCALL_H
