// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef ARCH_SIGNAL_H
#define ARCH_SIGNAL_H
#include <arch/amd64/idt.h>
#include <error.h>
#include <stdbool.h>
#include <typedefs.h>

// The userland register state a signal interrupts, in one shape, so
// that the two places a task can be in kernel context - a syscall and
// an interrupt - share one sigframe builder. The two frames differ in
// where they keep rip/rflags (sysret uses rcx/r11; iretq has its own
// fields) and in whether they hold rax at all, which is what the
// adapters below exist to hide.
struct signal_regs {
  u64 rax;
  u64 rbx;
  u64 rcx;
  u64 rdx;
  u64 rsi;
  u64 rdi;
  u64 rbp;
  u64 rsp;
  u64 r8;
  u64 r9;
  u64 r10;
  u64 r11;
  u64 r12;
  u64 r13;
  u64 r14;
  u64 r15;
  u64 rip;
  u64 rflags;
};

struct syscall_arguments;

// rax is not in struct syscall_arguments - it is syscall_handler()'s
// own return value - so it travels separately on this path.
void signal_regs_from_syscall(const struct syscall_arguments *regs, u64 rax,
                              struct signal_regs *out);
void signal_regs_to_syscall(struct syscall_arguments *regs, u64 *rax,
                            const struct signal_regs *in);

void signal_regs_from_interrupt(const struct cpu_status *r,
                                struct signal_regs *out);
void signal_regs_to_interrupt(struct cpu_status *r,
                              const struct signal_regs *in);
// For a path with no interrupt frame of its own: fills `r` so that
// interrupt_return_to_user() resumes ring 3 with exactly `in`.
void signal_regs_to_user_frame(struct cpu_status *r,
                               const struct signal_regs *in);

// Writes a sigframe to the user stack `in` describes and rewrites `in`
// to enter `dispatch` with (signo, frame, extra). Fails only if the
// user stack cannot hold the frame, which means the stack itself is
// what is broken - the caller must terminate the task rather than
// retry.
WARN_UNUSED bool signal_frame_push(struct signal_regs *in, u64 dispatch,
                                   u32 blocked, u64 signo, u64 extra,
                                   const u8 *fpu_state);

// Restores what signal_frame_push() saved. `fpu_state` receives the
// FXSAVE image to reload into this task.
WARN_UNUSED bool signal_frame_pop(struct signal_regs *out, u64 frame,
                                  u32 *blocked, u8 *fpu_state);
#endif // ARCH_SIGNAL_H
