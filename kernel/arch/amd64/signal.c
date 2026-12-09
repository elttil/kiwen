// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/gdt.h>
#include <arch/amd64/signal.h>
#include <mmu.h>
#include <stddef.h>
#include <string.h>
#include <syscall.h>
#include <task.h>
#include <ubuf.h>

// Saved on the user stack across a handler. Opaque to userland, which
// only ever passes the pointer back to SYS_SIGRETURN.
//
// FXSAVE first, because FXSAVE/FXRSTOR #GP on anything less than
// 16-byte aligned and the frame as a whole is placed 16-byte aligned.
struct signal_frame {
  u8 fpu[FPU_STATE_SIZE];
  struct signal_regs regs;
  u32 blocked;
  u32 reserved;
} __attribute__((aligned(FPU_STATE_ALIGN)));

// Userland was compiled with the SysV red zone live, so the bytes just
// below rsp are not free.
#define RED_ZONE 128

// Flags a sigreturn may carry back: the arithmetic flags, DF and AC.
// Everything else keeps the value it had, and IF is forced on - iretq
// loads rflags straight from the frame, so a task able to clear IF
// would run in ring 3 with interrupts masked and no core recovers from
// that. Bit 1 reads as 1 always.
#define RFLAGS_USER_MASK 0x40CD5ull
#define RFLAGS_FORCED 0x202ull

void signal_regs_from_syscall(const struct syscall_arguments *regs, u64 rax,
                              struct signal_regs *out) {
  out->rax = rax;
  out->rbx = regs->rbx;
  out->rcx = regs->rcx;
  out->rdx = regs->rdx;
  out->rsi = regs->rsi;
  out->rdi = regs->rdi;
  out->rbp = regs->rbp;
  out->rsp = regs->rsp;
  out->r8 = regs->r8;
  out->r9 = regs->r9;
  out->r10 = regs->r10;
  out->r11 = regs->r11;
  out->r12 = regs->r12;
  out->r13 = regs->r13;
  out->r14 = regs->r14;
  out->r15 = regs->r15;
  out->rip = regs->rcx;
  out->rflags = regs->r11;
}

void signal_regs_to_syscall(struct syscall_arguments *regs, u64 *rax,
                            const struct signal_regs *in) {
  *rax = in->rax;
  regs->rbx = in->rbx;
  regs->rdx = in->rdx;
  regs->rsi = in->rsi;
  regs->rdi = in->rdi;
  regs->rbp = in->rbp;
  regs->rsp = in->rsp;
  regs->r8 = in->r8;
  regs->r9 = in->r9;
  regs->r10 = in->r10;
  regs->r12 = in->r12;
  regs->r13 = in->r13;
  regs->r14 = in->r14;
  regs->r15 = in->r15;
  regs->rcx = in->rip;
  regs->r11 = in->rflags;
}

void signal_regs_from_interrupt(const struct cpu_status *r,
                                struct signal_regs *out) {
  out->rax = r->rax;
  out->rbx = r->rbx;
  out->rcx = r->rcx;
  out->rdx = r->rdx;
  out->rsi = r->rsi;
  out->rdi = r->rdi;
  out->rbp = r->rbp;
  out->rsp = r->iret_rsp;
  out->r8 = r->r8;
  out->r9 = r->r9;
  out->r10 = r->r10;
  out->r11 = r->r11;
  out->r12 = r->r12;
  out->r13 = r->r13;
  out->r14 = r->r14;
  out->r15 = r->r15;
  out->rip = r->iret_rip;
  out->rflags = r->iret_flags;
}

void signal_regs_to_interrupt(struct cpu_status *r,
                              const struct signal_regs *in) {
  r->rax = in->rax;
  r->rbx = in->rbx;
  r->rcx = in->rcx;
  r->rdx = in->rdx;
  r->rsi = in->rsi;
  r->rdi = in->rdi;
  r->rbp = in->rbp;
  r->iret_rsp = in->rsp;
  r->r8 = in->r8;
  r->r9 = in->r9;
  r->r10 = in->r10;
  r->r11 = in->r11;
  r->r12 = in->r12;
  r->r13 = in->r13;
  r->r14 = in->r14;
  r->r15 = in->r15;
  r->iret_rip = in->rip;
  r->iret_flags = in->rflags;
}

void signal_regs_to_user_frame(struct cpu_status *r,
                               const struct signal_regs *in) {
  signal_regs_to_interrupt(r, in);
  // The kernel's constants, never the sigframe's: these decide the ring.
  r->iret_cs = GDT_USER_CODE_SELECTOR;
  r->iret_ss = GDT_USER_DATA_SELECTOR;
}

bool signal_frame_push(struct signal_regs *in, u64 dispatch, u32 blocked,
                       u64 signo, u64 extra, const u8 *fpu_state) {
  u64 frame = (in->rsp - RED_ZONE - sizeof(struct signal_frame)) &
              ~(u64)(FPU_STATE_ALIGN - 1);
  // The 8 bytes below the frame are the return-address slot a `call`
  // would have left: entering dispatch with rsp%16==8 is what the SysV
  // ABI promises a function, and poisoning the slot turns a dispatch
  // that returns instead of calling SYS_SIGRETURN into a fault at a
  // recognisable address rather than a wild jump.
  u64 sp = frame - 8;

  // The user stack, which a sibling thread can unmap at any moment.
  struct ubuf stack, fpu, regs, tail, slot;
  if (ERROR_SUCCESS != ubuf_user(sp, sizeof(struct signal_frame) + 8, &stack)) {
    return false;
  }
  if (ERROR_SUCCESS != ubuf_slice(stack, 8 + offsetof(struct signal_frame, fpu),
                                  FPU_STATE_SIZE, &fpu)) {
    return false;
  }
  if (ERROR_SUCCESS != ubuf_slice(stack,
                                  8 + offsetof(struct signal_frame, regs),
                                  sizeof(*in), &regs)) {
    return false;
  }
  if (ERROR_SUCCESS != ubuf_slice(stack,
                                  8 + offsetof(struct signal_frame, blocked),
                                  2 * sizeof(u32), &tail)) {
    return false;
  }
  if (ERROR_SUCCESS != ubuf_slice(stack, 0, sizeof(u64), &slot)) {
    return false;
  }
  u32 tail_words[2] = {blocked, 0};
  u64 poison = 0;
  if (ERROR_SUCCESS != copyout(fpu, fpu_state, FPU_STATE_SIZE)) {
    return false;
  }
  if (ERROR_SUCCESS != copyout(regs, in, sizeof(*in))) {
    return false;
  }
  if (ERROR_SUCCESS != copyout(tail, tail_words, sizeof(tail_words))) {
    return false;
  }
  if (ERROR_SUCCESS != UBUF_PUT(slot, poison)) {
    return false;
  }

  in->rip = dispatch;
  in->rsp = sp;
  in->rdi = signo;
  in->rsi = frame;
  in->rdx = extra;
  return true;
}

bool signal_frame_pop(struct signal_regs *out, u64 frame, u32 *blocked,
                      u8 *fpu_state) {
  if (0 != (frame & (FPU_STATE_ALIGN - 1))) {
    return false;
  }
  struct ubuf f, fpu, regs_buf, blocked_buf;
  if (ERROR_SUCCESS != ubuf_user(frame, sizeof(struct signal_frame), &f)) {
    return false;
  }
  if (ERROR_SUCCESS != ubuf_slice(f, offsetof(struct signal_frame, fpu),
                                  FPU_STATE_SIZE, &fpu)) {
    return false;
  }
  if (ERROR_SUCCESS != ubuf_slice(f, offsetof(struct signal_frame, regs),
                                  sizeof(struct signal_regs), &regs_buf)) {
    return false;
  }
  if (ERROR_SUCCESS != ubuf_slice(f, offsetof(struct signal_frame, blocked),
                                  sizeof(u32), &blocked_buf)) {
    return false;
  }
  struct signal_regs regs;
  u32 frame_blocked;
  if (ERROR_SUCCESS != UBUF_GET(regs_buf, regs)) {
    return false;
  }
  if (ERROR_SUCCESS != UBUF_GET(blocked_buf, frame_blocked)) {
    return false;
  }
  // Userland can rewrite its own frame, so neither the resume address
  // nor the flags are trustworthy.
  if (!mmu_user_range_mapped((const void *)regs.rip, 1)) {
    return false;
  }
  regs.rflags = (regs.rflags & RFLAGS_USER_MASK) | RFLAGS_FORCED;

  if (ERROR_SUCCESS != copyin(fpu_state, fpu, FPU_STATE_SIZE)) {
    return false;
  }
  *blocked = frame_blocked;
  *out = regs;
  return true;
}
