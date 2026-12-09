// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/fpu.h>
#include <arch/amd64/signal.h>
#include <atomic.h>
#include <group.h>
#include <lock.h>
#include <mmu.h>
#include <sys/usage.h>
#include <syscalls.h>
#include <task.h>
#include <ticket_lock.h>

extern ticket_lock_t task_list_lock;

static bool signal_handled(const struct process *p, u64 signo) {
  if (0 == p->signal_dispatch) {
    return false;
  }
  return 0 != (atomic_load_u32(&p->signal_handled) & (1u << signo));
}

// Every unhandled signal but SIGINT is ignored. Ending the process is the
// sender's job, at the moment it sends; true means it did.
static bool signal_default_exit(struct process *p, u64 signo) {
  if (SIGNAL_INT != signo) {
    return false;
  }
  if (signal_handled(p, signo)) {
    return false;
  }
  UNUSED(process_request_exit(p, 128 + SIGNAL_INT));
  return true;
}

// An unhandled signal is ignored, so it must not end a wait or a sleep.
bool signal_deliverable(const struct task *task) {
  const struct process *p = task->process;
  if (0 == p->signal_dispatch) {
    return false;
  }
  u32 pending = atomic_load_u32(&task->signal_pending) |
                atomic_load_u32(&p->signal_pending);
  return 0 != (pending & ~task->signal_blocked &
               atomic_load_u32(&p->signal_handled));
}

bool task_signal_claim(void) {
  struct task *task = get_current_task();
  if (!signal_deliverable(task)) {
    return false;
  }
  struct process *p = task->process;
  u32 wanted = ~task->signal_blocked & atomic_load_u32(&p->signal_handled);
  if (atomic_load_u32(&task->signal_pending) & wanted) {
    return true;
  }
  for (;;) {
    u32 shared = atomic_load_u32(&p->signal_pending) & wanted;
    if (0 == shared) {
      return false;
    }
    u32 bit = 1u << __builtin_ctz(shared);
    if (atomic_fetch_and_u32(&p->signal_pending, ~bit) & bit) {
      atomic_fetch_or_u32(&task->signal_pending, bit);
      return true;
    }
  }
}

// The user stack cannot hold a signal frame, or the frame cannot be restored.
#define TASK_SIGNAL_STACK_EXIT_CODE 138

// Holding the thread's handle is the authority, as for a process's.
static WARN_UNUSED err_t thread_signal_send(struct object *obj, u64 signo) {
  if (SIGNAL_KILL == signo) {
    UNUSED(process_request_exit(obj->as.thread.process, TASK_KILL_EXIT_CODE));
    return ERROR_SUCCESS;
  }
  if (signal_default_exit(obj->as.thread.process, signo)) {
    return ERROR_SUCCESS;
  }
  bool wake = false;
  struct task_anchor *anchor = obj->as.thread.anchor;
  // As for every other writer of sleep_until.
  ticket_lock_acquire(&task_list_lock);
  lock_acquire(&anchor->lock);
  struct task *t = anchor->task;
  if (t && !t->is_dead) {
    atomic_fetch_or_u32(&t->signal_pending, 1u << signo);
    if (signal_deliverable(t)) {
      t->sleep_until = 0;
      wake = true;
    }
  }
  lock_release(&anchor->lock);
  ticket_lock_release(&task_list_lock);
  if (wake) {
    task_poke_idle_core();
  }
  return ERROR_SUCCESS;
}

static WARN_UNUSED err_t self_signal_send(u64 signo) {
  struct task *task = get_current_task();
  if (SIGNAL_KILL == signo) {
    UNUSED(process_request_exit(task->process, TASK_KILL_EXIT_CODE));
    return ERROR_SUCCESS;
  }
  if (signal_default_exit(task->process, signo)) {
    return ERROR_SUCCESS;
  }
  atomic_fetch_or_u32(&task->signal_pending, 1u << signo);
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t internal_task_signal_send(struct process *p, u64 signo) {
  if (0 == signo || SIGNAL_MAX < signo) {
    return ERROR_INVALID_ARGUMENT;
  }

  atomic_fetch_or_u32(&p->signal_pending, 1u << signo);
  // Only a thread the signal is deliverable to may have its sleep cut short.
  bool wake = false;
  ticket_lock_acquire(&task_list_lock);
  for (struct task *t = p->threads; t; t = t->thread_next) {
    if (!t->is_dead && signal_deliverable(t)) {
      t->sleep_until = 0;
      wake = true;
    }
  }
  ticket_lock_release(&task_list_lock);
  if (wake) {
    task_poke_idle_core();
  }
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t process_signal_send(struct process *target, u64 signo) {
  if (0 == signo) {
    return ERROR_SUCCESS;
  }
  if (SIGNAL_KILL == signo) {
    UNUSED(process_request_exit(target, TASK_KILL_EXIT_CODE));
    return ERROR_SUCCESS;
  }
  if (signal_default_exit(target, signo)) {
    return ERROR_SUCCESS;
  }
  return internal_task_signal_send(target, signo);
}

WARN_UNUSED err_t task_signal_send(int od, u64 signo) {
  if (SIGNAL_MAX < signo) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (OD_SELF == od) {
    return (0 == signo) ? ERROR_SUCCESS : self_signal_send(signo);
  }
  struct object *obj;
  GET_OD(od, &obj);
  if (OBJECT_TYPE_THREAD == obj->type) {
    return (0 == signo) ? ERROR_SUCCESS : thread_signal_send(obj, signo);
  }
  if (OBJECT_TYPE_PROCESS_GROUP == obj->type) {
    return group_signal(obj, signo);
  }
  if (OBJECT_TYPE_PROCESS != obj->type) {
    return ERROR_NOT_A_PROCESS;
  }
  if (!(obj->as.process.rights & PROCESS_RIGHT_SIGNAL)) {
    return ERROR_PERMISSION_DENIED;
  }
  return process_signal_send(obj->as.process.process, signo);
}

WARN_UNUSED err_t task_signal_dispatch(u64 address) {
  if (0 != address && !mmu_user_range_mapped((const void *)address, 1)) {
    return ERROR_INVALID_USER_MEMORY;
  }
  get_current_task()->process->signal_dispatch = address;
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t task_sigaction(u64 signo, bool enable) {
  if (0 == signo || SIGNAL_MAX < signo) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (SIGNAL_KILL == signo) {
    return ERROR_INVALID_ARGUMENT;
  }

  struct process *p = get_current_task()->process;
  if (enable) {
    atomic_fetch_or_u32(&p->signal_handled, 1u << signo);
  } else {
    atomic_fetch_and_u32(&p->signal_handled, ~(1u << signo));
  }
  return ERROR_SUCCESS;
}

// Which signal to deliver now, or 0. Ready but unhandled signals are dropped.
static u64 signal_take_one(struct task *task) {
  struct process *p = task->process;
  for (;;) {
    u32 mine = atomic_load_u32(&task->signal_pending);
    u32 shared = atomic_load_u32(&p->signal_pending);
    u32 ready = (mine | shared) & ~task->signal_blocked;
    if (0 == ready) {
      return 0;
    }

    u32 deliver = (0 == p->signal_dispatch)
                      ? 0
                      : ready & atomic_load_u32(&p->signal_handled);
    u32 drop = ready & ~deliver;
    if (drop) {
      atomic_fetch_and_u32(&task->signal_pending, ~drop);
      atomic_fetch_and_u32(&p->signal_pending, ~drop);
    }
    if (0 == deliver) {
      return 0;
    }

    u64 signo = (u64)__builtin_ctz(deliver);
    u32 bit = 1u << signo;
    if (mine & bit) {
      atomic_fetch_and_u32(&task->signal_pending, ~bit);
      return signo;
    }
    // A sibling may have taken a process-directed one first.
    if (atomic_fetch_and_u32(&p->signal_pending, ~bit) & bit) {
      return signo;
    }
  }
}

// Enters `signo`'s handler with the state in `in` saved for a later
// sigreturn. False means the user stack could not hold the frame.
static bool signal_enter(struct task *task, struct signal_regs *in, u64 signo,
                         u64 extra) {
  // fpu_state holds what the last switch saved, not the live registers.
  fpu_save(task->fpu_state);
  if (!signal_frame_push(in, task->process->signal_dispatch,
                         task->signal_blocked, signo, extra, task->fpu_state)) {
    return false;
  }
  task->signal_blocked |= 1u << signo;
  return true;
}

void task_take_signal(struct syscall_arguments *regs, u64 *result) {
  struct task *task = get_current_task();
  u64 signo = signal_take_one(task);
  if (0 == signo) {
    return;
  }

  struct signal_regs in;
  signal_regs_from_syscall(regs, *result, &in);
  if (!signal_enter(task, &in, signo, 0)) {
    task_exit(TASK_SIGNAL_STACK_EXIT_CODE); // does not return
  }
  signal_regs_to_syscall(regs, result, &in);
}

void task_take_signal_interrupt(struct cpu_status *r) {
  struct task *task = get_current_task();
  u64 signo = signal_take_one(task);
  if (0 == signo) {
    return;
  }

  struct signal_regs in;
  signal_regs_from_interrupt(r, &in);
  if (!signal_enter(task, &in, signo, 0)) {
    task_exit(TASK_SIGNAL_STACK_EXIT_CODE); // does not return
  }
  signal_regs_to_interrupt(r, &in);
}

bool task_deliver_fault(struct cpu_status *r, u64 signo, u64 extra) {
  struct task *task = get_current_task();
  struct process *p = task->process;
  if (0 == p->signal_dispatch) {
    return false;
  }
  // One shot: a handler that returns re-runs the faulting instruction.
  if (0 == (atomic_fetch_and_u32(&p->signal_handled, ~(1u << signo)) &
            (1u << signo))) {
    return false;
  }

  struct signal_regs in;
  signal_regs_from_interrupt(r, &in);
  if (!signal_enter(task, &in, signo, extra)) {
    return false;
  }
  signal_regs_to_interrupt(r, &in);
  return true;
}

void task_signal_return(struct cpu_status *r, u64 frame) {
  struct task *task = get_current_task();

  struct signal_regs out;
  u32 blocked;
  if (!signal_frame_pop(&out, frame, &blocked, task->fpu_state)) {
    task_exit(TASK_SIGNAL_STACK_EXIT_CODE); // does not return
  }
  fpu_sanitize(task->fpu_state);
  fpu_restore(task->fpu_state);

  task->signal_blocked = blocked;
  signal_regs_to_user_frame(r, &out);
}
