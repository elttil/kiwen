// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "../atomic.h"
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <string.h>
#include <syscall.h>
#include <syscalls.h>
#include <time.h>

static struct sigaction actions[NSIG];
static volatile sigset_t blocked;
static volatile sigset_t pending;

// The sleep sigsuspend() is in or about to enter. run() zeroes it before any
// handler, which may longjmp, so a sleep entered after that returns at once.
static struct timespec *volatile suspend_sleep;

#define BIT(sig) (1UL << (sig))

// A fault that is deferred re-executes the faulting instruction and faults
// again, so these run even while blocked.
#define SYNCHRONOUS (BIT(SIGILL) | BIT(SIGTRAP) | BIT(SIGFPE) | BIT(SIGSEGV))

static bool has_handler(int sig) {
  sighandler_t h = actions[sig].sa_handler;
  return SIG_DFL != h && SIG_IGN != h && SIG_ERR != h;
}

static void run(int sig, void *addr) {
  struct timespec *sleep = suspend_sleep;
  if (sleep) {
    suspend_sleep = NULL;
    *sleep = (struct timespec){0};
  }
  struct sigaction act = actions[sig];
  if (act.sa_flags & SA_RESETHAND) {
    actions[sig].sa_handler = SIG_DFL;
    actions[sig].sa_flags &= ~SA_SIGINFO;
    (void)sa_sigaction(sig, 0);
  }

  sigset_t saved = blocked;
  sigset_t during = act.sa_mask;
  if (!(act.sa_flags & SA_NODEFER)) {
    during |= BIT(sig);
  }
  blocked = saved | (during & ~(BIT(SIGKILL) | BIT(SIGSTOP)));

  if (act.sa_flags & SA_SIGINFO) {
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    info.si_signo = sig;
    info.si_code = SI_USER;
    info.si_addr = addr;
    act.sa_sigaction(sig, &info, NULL);
  } else {
    act.sa_handler(sig);
  }
  blocked = saved;
}

// Runs every pending signal the mask no longer blocks.
static void run_unblocked(void) {
  for (;;) {
    sigset_t ready = pending & ~blocked;
    if (0 == ready) {
      return;
    }
    int sig = __builtin_ctzl(ready);
    if (a_fetch_and_64(&pending, ~BIT(sig)) & BIT(sig)) {
      if (has_handler(sig)) {
        run(sig, NULL);
      }
    }
  }
}

static void deliver(int sig, void *addr) {
  if (!has_handler(sig)) {
    return;
  }
  if ((blocked & BIT(sig)) && !(SYNCHRONOUS & BIT(sig))) {
    a_fetch_or_64(&pending, BIT(sig));
    return;
  }
  run(sig, addr);
  run_unblocked();
}

// The kernel's one entry point for every signal; the handler table is here,
// not in the kernel. `frame` only travels back to it.
static void signal_entry(unsigned long signo, void *frame,
                         unsigned long extra) {
  if (signo < NSIG) {
    deliver((int)signo, (void *)extra);
  }
  sa_sigreturn(frame);
}

int sigaction(int sig, const struct sigaction *act, struct sigaction *oact) {
  if (sig <= 0 || sig >= NSIG) {
    errno = EINVAL;
    return -1;
  }
  if (oact) {
    *oact = actions[sig];
  }
  if (!act) {
    return 0;
  }
  // Deliberately not SIGKILL: the kernel will not let it be handled,
  // which is what makes a kill impossible to refuse.
  if (SIGKILL == sig || SIGSTOP == sig) {
    errno = EINVAL;
    return -1;
  }

  // Re-registered every time rather than cached: the kernel holds one
  // address, and a program is free to have replaced it.
  err_t e;
  if (ERROR_SUCCESS != (e = sa_signal_dispatch(signal_entry))) {
    errno = error_to_errno(e);
    return -1;
  }
  // SIG_IGN is delivered and dropped in deliver(): left unhandled in the
  // kernel, SIGINT would end the process.
  bool want_delivery = SIG_DFL != act->sa_handler;
  if (ERROR_SUCCESS != (e = sa_sigaction(sig, want_delivery ? 1 : 0))) {
    errno = error_to_errno(e);
    return -1;
  }
  actions[sig] = *act;
  if (!want_delivery) {
    a_fetch_and_64(&pending, ~BIT(sig));
  }
  return 0;
}

// SA_NODEFER: the kernel may deliver to any thread, and the mask is the
// process's, so blocking the signal for the handler would defer a second
// thread's delivery into the first thread.
sighandler_t signal(int sig, sighandler_t handler) {
  struct sigaction act = {.sa_handler = handler, .sa_flags = SA_NODEFER};
  struct sigaction old;
  if (0 != sigaction(sig, &act, &old)) {
    return SIG_ERR;
  }
  return old.sa_handler;
}

int raise(int sig) {
  if (sig <= 0 || sig >= NSIG) {
    errno = EINVAL;
    return -1;
  }
  err_t e;
  if (ERROR_SUCCESS != (e = sa_signal_send(OD_SELF, sig))) {
    errno = error_to_errno(e);
    return -1;
  }
  return 0;
}

int sigprocmask(int how, const sigset_t *set, sigset_t *oset) {
  sigset_t old = blocked;
  if (set) {
    sigset_t mask = *set & ~(BIT(SIGKILL) | BIT(SIGSTOP));
    switch (how) {
    case SIG_BLOCK:
      blocked = old | mask;
      break;
    case SIG_UNBLOCK:
      blocked = old & ~mask;
      break;
    case SIG_SETMASK:
      blocked = mask;
      break;
    default:
      errno = EINVAL;
      return -1;
    }
  }
  if (oset) {
    *oset = old;
  }
  run_unblocked();
  return 0;
}

int sigsuspend(const sigset_t *mask) {
  sigset_t saved = blocked;
  struct timespec left = {.tv_sec = 1L << 30};
  suspend_sleep = &left;
  blocked = *mask & ~(BIT(SIGKILL) | BIT(SIGSTOP));
  run_unblocked();
  err_t e = ERROR_SUCCESS;
  while (ERROR_SUCCESS == e && (0 != left.tv_sec || 0 != left.tv_nsec)) {
    e = (err_t)syscall(SYS_SLEEP, (u64)&left, 0, 0, 0, 0);
  }
  suspend_sleep = NULL;
  blocked = saved;
  run_unblocked();
  errno = (ERROR_SUCCESS == e) ? EINTR : error_to_errno(e);
  return -1;
}

int sigpending(sigset_t *set) {
  *set = pending & blocked;
  return 0;
}

unsigned int alarm(unsigned int seconds) {
  (void)seconds;
  return 0;
}
