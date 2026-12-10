// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/kpoll.h>
#include <sys/pci.h>
#include <sys/thread.h>
#include <sys/wait.h>
#include <time.h>
#include <tls.h>
#include <unistd.h>

#include "mem.h"

enum kind {
  K_NULL,
  K_KERNEL_LOW,
  K_KERNEL_HIGH,
  K_NONCANONICAL,
  K_UNMAPPED,
  K_STRADDLE,
  K_READONLY,
  K_COUNT,
};

static const char *const kind_names[K_COUNT] = {
    "NULL",     "0xffff800000000000", "0xffffffff80000000",
    "0x800000000000", "unmapped", "straddling", "read-only",
};

// What the kernel does with the pointer.
#define U_OUT (1u << 0)
// NULL means absent and is not an error.
#define U_OPTIONAL (1u << 1)
// The object the call needs is not held, so only the checks made before the
// od is looked up can be asked for.
#define U_RANGE_ONLY (1u << 2)
// Any refusal will do: an argument check may come first.
#define U_ANY_ERROR (1u << 3)
// A refused pointer ends the process with this code instead of returning.
#define U_EXITS_138 (1u << 4)
// Not an address the kernel dereferences: only the range is checked.
#define U_NOT_DEREFERENCED (1u << 5)

struct uctx {
  int alloc;
  int reader, writer;
  int kpoll;
  int info;
  char *scratch;
  char *hole;
  char *straddle_end;
  char *readonly;
  char *fixed;
  char *thread_stack;
  volatile u32 *thread_ran;
  bool threaded;
  enum kind kind;
};

struct ucase {
  const char *name;
  u64 size;
  unsigned flags;
  err_t want;
  err_t (*call)(struct uctx *x, u64 p);
  void (*after)(struct uctx *x);
};

#define G(off) ((u64)(x->scratch + (off)))

static err_t c_mmap_out(struct uctx *x, u64 p) {
  return syscall_long(SYS_MMAP, (u64)x->fixed, PAGE, MEM_RW,
                      MEM_ANON | MAP_FIXED, (u64)-1, 0, p, (u64)x->alloc, 0, 0);
}

static void after_mmap(struct uctx *x) {
  void *out = NULL;
  CHECK_OK(mem_map_fixed(x->fixed, PAGE, MEM_ANON, &out));
  CHECK_OK(sa_munmap(x->fixed, PAGE));
}

static err_t c_randomfill(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_RANDOMFILL, p, 16, 0, 0, 0);
}

static err_t c_fork_pid(struct uctx *x, u64 p) {
  return syscall(SYS_FORK, p, 0, (u64)x->alloc, (u64)x->alloc, 0);
}

static err_t c_fork_child(struct uctx *x, u64 p) {
  return syscall(SYS_FORK, G(0), p, (u64)x->alloc, (u64)x->alloc, 0);
}

static void after_fork(struct uctx *x) {
  // That child is init's to reap, and init reaps once a second.
  if (x->kind >= K_UNMAPPED) {
    msleep(1100);
  }
  int self = -1;
  REQUIRE_OK(sa_process_self(&self));
  struct usage_process records[4];
  u64 total = 0;
  CHECK_OK(sa_process_snapshot(self, records, 4, &total));
  CHECK_EQ(total, 1);
  close(self);
}

static err_t c_dup(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_DUP, 1, 0, p, (u64)sa_default_allocator(), 0);
}

static err_t c_kpoll_events(struct uctx *x, u64 p) {
  return syscall(SYS_KPOLL, (u64)x->kpoll, p, 1, 0, 0);
}

static err_t c_kpoll_nchanges(struct uctx *x, u64 p) {
  return syscall(SYS_KPOLL, (u64)x->kpoll, G(0x200), 1, p, G(0x500));
}

static err_t c_kpoll_timeout(struct uctx *x, u64 p) {
  return syscall(SYS_KPOLL, (u64)x->kpoll, G(0x200), 1, G(0x180), p);
}

static int dead_child(void) {
  int od = -1;
  pid_t pid = fork_handle(&od);
  if (0 == pid) {
    mem_raw_exit(7);
  }
  msleep(5);
  return od;
}

static err_t c_waitod_code(struct uctx *x, u64 p) {
  int od = dead_child();
  err_t e = syscall(SYS_WAITOD, (u64)od, p, G(0), 0, 0);
  UNUSED(waitod_nohang(od, NULL, NULL));
  close(od);
  return e;
}

static err_t c_waitod_pid(struct uctx *x, u64 p) {
  int od = dead_child();
  err_t e = syscall(SYS_WAITOD, (u64)od, G(0), p, 0, 0);
  UNUSED(waitod_nohang(od, NULL, NULL));
  close(od);
  return e;
}

static err_t c_sleep(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_SLEEP, p, 0, 0, 0, 0);
}

static err_t c_channel_reader(struct uctx *x, u64 p) {
  return syscall(SYS_CHANNEL, p, G(0), (u64)x->alloc, 0, 0);
}

static err_t c_channel_writer(struct uctx *x, u64 p) {
  return syscall(SYS_CHANNEL, G(0), p, (u64)x->alloc, 0, 0);
}

static err_t send(struct uctx *x, u64 buf, u64 ods, u64 out, u64 timeout) {
  return syscall_long(SYS_IPC_SEND, (u64)x->writer, buf, 16, ods, 1, out,
                      timeout, 0, 0, 0);
}

static err_t c_send_buf(struct uctx *x, u64 p) {
  return send(x, p, G(0x100), G(0x180), G(0x188));
}
static err_t c_send_ods(struct uctx *x, u64 p) {
  return send(x, G(0x400), p, G(0x180), G(0x188));
}
static err_t c_send_out(struct uctx *x, u64 p) {
  return send(x, G(0x400), G(0x100), p, G(0x188));
}
static err_t c_send_timeout(struct uctx *x, u64 p) {
  return send(x, G(0x400), G(0x100), G(0x180), p);
}

static void queue_message(struct uctx *x) {
  int ods[1] = {1};
  CHECK_OK(sa_ipc_send(x->writer, "0123456789abcdef", 16, ods, 1, NULL, 0));
}

static err_t recv(struct uctx *x, u64 buf, u64 len, u64 ods, u64 count,
                  u64 timeout) {
  queue_message(x);
  return syscall_long(SYS_IPC_RECV, (u64)x->reader, buf, 64, len, ods, 1,
                      count, timeout, (u64)sa_default_allocator(), 0);
}

static err_t c_recv_buf(struct uctx *x, u64 p) {
  return recv(x, p, G(0x180), G(0x100), G(0x188), G(0x190));
}
static err_t c_recv_len(struct uctx *x, u64 p) {
  return recv(x, G(0x400), p, G(0x100), G(0x188), G(0x190));
}
static err_t c_recv_ods(struct uctx *x, u64 p) {
  return recv(x, G(0x400), G(0x180), p, G(0x188), G(0x190));
}
static err_t c_recv_count(struct uctx *x, u64 p) {
  return recv(x, G(0x400), G(0x180), G(0x100), p, G(0x190));
}
static err_t c_recv_timeout(struct uctx *x, u64 p) {
  return recv(x, G(0x400), G(0x180), G(0x100), G(0x188), p);
}

static err_t c_alloc_mint(struct uctx *x, u64 p) {
  return syscall(SYS_ALLOC_MINT, (u64)x->alloc, ALLOC_TIER_BEST_EFFORT, MIB,
                 16, p);
}

static err_t c_shm_create(struct uctx *x, u64 p) {
  return syscall(SYS_SHM_CREATE, PAGE, p, (u64)x->alloc, 0, 0);
}

static err_t c_close_all_except(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_CLOSE_ALL_EXCEPT, p, 3, 0, 0, 0);
}

static err_t c_munmap_all_except(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_MUNMAP_ALL_EXCEPT, p, 2, 0, 0, 0);
}

static void thread_body(void *arg) {
  __atomic_store_n((volatile u32 *)arg, 1, __ATOMIC_RELEASE);
  syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
}

static u64 thread_start_at(struct uctx *x, u64 where) {
  struct thread_start *s = (struct thread_start *)where;
  u64 *top = (u64 *)(x->thread_stack + 16 * PAGE);
  top[-1] = 0;
  s->entry = (u64)thread_body;
  s->arg = (u64)x->thread_ran;
  s->stack = (u64)&top[-1];
  s->fsbase = (u64)tls_self();
  return where;
}

static err_t c_thread_start(struct uctx *x, u64 p) {
  return syscall(SYS_THREAD_CREATE, p, (u64)x->alloc, (u64)x->alloc, G(0x100),
                 G(0x180));
}
static err_t c_thread_od(struct uctx *x, u64 p) {
  return syscall(SYS_THREAD_CREATE, thread_start_at(x, G(0x200)),
                 (u64)x->alloc, (u64)x->alloc, p, G(0x180));
}
static err_t c_thread_tid(struct uctx *x, u64 p) {
  return syscall(SYS_THREAD_CREATE, thread_start_at(x, G(0x200)),
                 (u64)x->alloc, (u64)x->alloc, G(0x100), p);
}

static void after_thread(struct uctx *x) {
  msleep(20);
  CHECK_EQ(*x->thread_ran, 0);
}

static err_t c_futex_wait(struct uctx *x, u64 p) {
  return syscall(SYS_FUTEX_WAIT, p, 0x5a5a5a5a, G(0x510), 0, 0);
}

static err_t c_futex_wait_timeout(struct uctx *x, u64 p) {
  return syscall(SYS_FUTEX_WAIT, G(0x300), 0x5a5a5a5a, p, 0, 0);
}

static err_t c_futex_wake_word(struct uctx *x, u64 p) {
  return syscall(SYS_FUTEX_WAKE, p, 1, G(0x100), 0, 0);
}

static err_t c_futex_wake_out(struct uctx *x, u64 p) {
  return syscall(SYS_FUTEX_WAKE, G(0x300), 1, p, 0, 0);
}

static err_t c_set_fsbase(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_SET_FSBASE, p, 0, 0, 0, 0);
}

static err_t c_set_name(struct uctx *x, u64 p) {
  return syscall(SYS_PROCESS_SET_NAME, p, 8, (u64)x->alloc, 0, 0);
}

static err_t c_uptime(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_UPTIME, p, 0, 0, 0, 0);
}

static err_t c_tsc_mhz(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_TSC_MHZ, p, 0, 0, 0, 0);
}

static err_t c_kpoll_create(struct uctx *x, u64 p) {
  return syscall(SYS_KPOLL_CREATE, p, (u64)x->alloc, 0, 0, 0);
}

static err_t c_signal_dispatch(struct uctx *x, u64 p) {
  (void)x;
  err_t e = syscall(SYS_SIGNAL_DISPATCH, p, 0, 0, 0, 0);
  UNUSED(sa_signal_dispatch(NULL));
  return e;
}

static err_t c_sigreturn(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_SIGRETURN, p, 0, 0, 0, 0);
}

static err_t c_process_self(struct uctx *x, u64 p) {
  return syscall(SYS_PROCESS_SELF, (u64)x->alloc, p, 0, 0, 0);
}

static err_t c_process_from_pid(struct uctx *x, u64 p) {
  return syscall(SYS_PROCESS_FROM_PID, (u64)(i64)OD_SELF, (u64)getpid(), p,
                 (u64)x->alloc, 0);
}

static err_t snapshot(u64 buf, u64 total) {
  int self = -1;
  if (ERROR_SUCCESS != sa_process_self(&self)) {
    return ERROR_GENERIC_TODO;
  }
  err_t e = syscall(SYS_PROCESS_SNAPSHOT, (u64)self, buf, 1, total,
                    (u64)sa_default_allocator());
  close(self);
  return e;
}

static err_t c_snapshot_buf(struct uctx *x, u64 p) {
  return snapshot(p, G(0x100));
}
static err_t c_snapshot_total(struct uctx *x, u64 p) {
  return snapshot(G(0x400), p);
}

static err_t c_system_usage(struct uctx *x, u64 p) {
  return syscall(SYS_SYSTEM_USAGE, (u64)x->info, p, 0, 0, 0);
}

static err_t c_system_log_buf(struct uctx *x, u64 p) {
  return syscall(SYS_SYSTEM_LOG, (u64)x->info, 0, p, 16, G(0x100));
}
static err_t c_system_log_span(struct uctx *x, u64 p) {
  return syscall(SYS_SYSTEM_LOG, (u64)x->info, 0, G(0x400), 16, p);
}

static err_t c_process_pid(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_PROCESS_PID, (u64)(i64)OD_SELF, p, 0, 0, 0);
}

static err_t c_fb_width(struct uctx *x, u64 p) {
  return syscall(SYS_FRAMEBUFFER_GET_INFO, (u64)-1, p, G(4), G(8), G(12));
}
static err_t c_fb_bpp(struct uctx *x, u64 p) {
  return syscall(SYS_FRAMEBUFFER_GET_INFO, (u64)-1, G(0), G(4), p, G(12));
}
static err_t c_io_port_read(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_IO_PORT_READ, (u64)-1, p, 0, 0, 0);
}
static err_t c_io_port_read_at(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_IO_PORT_READ_AT, (u64)-1, 0, 1, p, 0);
}
static err_t c_pci_list_buf(struct uctx *x, u64 p) {
  return syscall(SYS_PCI_LIST, (u64)-1, p, 1, G(0), 0);
}
static err_t c_pci_list_total(struct uctx *x, u64 p) {
  return syscall(SYS_PCI_LIST, (u64)-1, G(0x400), 1, p, 0);
}
static err_t c_pci_open(struct uctx *x, u64 p) {
  return syscall_long(SYS_PCI_OPEN, (u64)-1, 0, 0, 0, p, (u64)x->alloc, 0, 0,
                      0, 0);
}
static err_t c_pci_describe(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_PCI_DESCRIBE, (u64)-1, p, 0, 0, 0);
}
static err_t c_pci_config_read(struct uctx *x, u64 p) {
  (void)x;
  return syscall(SYS_PCI_CONFIG_READ, (u64)-1, 0, 4, p, 0);
}
static err_t c_pci_open_bar(struct uctx *x, u64 p) {
  return syscall_long(SYS_PCI_OPEN_BAR, (u64)-1, 0, 0, PAGE, 0, p,
                      (u64)x->alloc, 0, 0, 0);
}
static err_t c_pci_open_irq(struct uctx *x, u64 p) {
  return syscall(SYS_PCI_OPEN_IRQ, (u64)-1, p, (u64)x->alloc, 0, 0);
}
static err_t c_pci_open_msi_od(struct uctx *x, u64 p) {
  return syscall(SYS_PCI_OPEN_MSI, (u64)-1, 0, p, G(0x100), (u64)x->alloc);
}
static err_t c_pci_open_msi_message(struct uctx *x, u64 p) {
  return syscall(SYS_PCI_OPEN_MSI, (u64)-1, 0, G(0), p, (u64)x->alloc);
}
static err_t c_pci_dma_od(struct uctx *x, u64 p) {
  return syscall_long(SYS_PCI_DMA_ALLOC, (u64)-1, PAGE, (u64)-1, p, G(0x100),
                      G(0x180), (u64)x->alloc, 0, 0, 0);
}
static err_t c_pci_dma_cpu(struct uctx *x, u64 p) {
  return syscall_long(SYS_PCI_DMA_ALLOC, (u64)-1, PAGE, (u64)-1, G(0), p,
                      G(0x180), (u64)x->alloc, 0, 0, 0);
}
static err_t c_pci_dma_device(struct uctx *x, u64 p) {
  return syscall_long(SYS_PCI_DMA_ALLOC, (u64)-1, PAGE, (u64)-1, G(0),
                      G(0x100), p, (u64)x->alloc, 0, 0, 0);
}

static const struct ucase cases[] = {
    {"mmap.out", 8, U_OUT, 0, c_mmap_out, after_mmap},
    {"randomfill.buf", 16, U_OUT, 0, c_randomfill, NULL},
    {"fork.pid", 4, U_OUT, 0, c_fork_pid, after_fork},
    {"fork.child", 4, U_OUT | U_OPTIONAL, 0, c_fork_child, after_fork},
    {"dup.out", 4, U_OUT, 0, c_dup, NULL},
    {"kpoll.events", 32, U_OUT, 0, c_kpoll_events, NULL},
    {"kpoll.nchanges", 8, U_OUT | U_OPTIONAL, 0, c_kpoll_nchanges, NULL},
    {"kpoll.timeout", 16, U_OPTIONAL, 0, c_kpoll_timeout, NULL},
    {"waitod.code", 1, U_OUT | U_OPTIONAL, 0, c_waitod_code, NULL},
    {"waitod.pid", 4, U_OUT | U_OPTIONAL, 0, c_waitod_pid, NULL},
    {"sleep.duration", 16, U_OUT, 0, c_sleep, NULL},
    {"channel.reader", 4, U_OUT, 0, c_channel_reader, NULL},
    {"channel.writer", 4, U_OUT, 0, c_channel_writer, NULL},
    {"ipc_send.buf", 16, 0, 0, c_send_buf, NULL},
    {"ipc_send.ods", 4, 0, 0, c_send_ods, NULL},
    {"ipc_send.out", 8, U_OUT, 0, c_send_out, NULL},
    {"ipc_send.timeout", 16, U_OUT | U_OPTIONAL, 0, c_send_timeout, NULL},
    {"ipc_recv.buf", 16, U_OUT, 0, c_recv_buf, NULL},
    {"ipc_recv.len", 8, U_OUT, 0, c_recv_len, NULL},
    {"ipc_recv.ods", 4, U_OUT, 0, c_recv_ods, NULL},
    {"ipc_recv.count", 8, U_OUT, 0, c_recv_count, NULL},
    {"ipc_recv.timeout", 16, U_OUT | U_OPTIONAL, 0, c_recv_timeout, NULL},
    {"alloc_mint.out", 4, U_OUT, 0, c_alloc_mint, NULL},
    {"shm_create.out", 4, U_OUT, 0, c_shm_create, NULL},
    {"close_all_except.keep", 12, 0, 0, c_close_all_except, NULL},
    {"munmap_all_except.keep", 16, 0, 0, c_munmap_all_except, NULL},
    {"thread_create.start", 32, 0, 0, c_thread_start, after_thread},
    {"thread_create.od", 4, U_OUT, 0, c_thread_od, after_thread},
    {"thread_create.tid", 8, U_OUT, 0, c_thread_tid, after_thread},
    {"futex_wait.word", 4, U_ANY_ERROR, 0, c_futex_wait, NULL},
    {"futex_wait.timeout", 16, U_OUT | U_OPTIONAL, 0, c_futex_wait_timeout,
     NULL},
    {"futex_wake.word", 4, U_NOT_DEREFERENCED, ERROR_INVALID_ARGUMENT,
     c_futex_wake_word, NULL},
    {"futex_wake.out", 8, U_OUT, 0, c_futex_wake_out, NULL},
    {"set_fsbase.base", 1, U_NOT_DEREFERENCED, ERROR_INVALID_ARGUMENT,
     c_set_fsbase, NULL},
    {"process_set_name.name", 8, 0, 0, c_set_name, NULL},
    {"uptime.out", 16, U_OUT, 0, c_uptime, NULL},
    {"tsc_mhz.out", 8, U_OUT, 0, c_tsc_mhz, NULL},
    {"kpoll_create.out", 4, U_OUT, 0, c_kpoll_create, NULL},
    {"signal_dispatch.entry", 1, U_OPTIONAL, 0, c_signal_dispatch, NULL},
    {"sigreturn.frame", 64, U_EXITS_138, 0, c_sigreturn, NULL},
    {"process_self.out", 4, U_OUT, 0, c_process_self, NULL},
    {"process_from_pid.out", 4, U_OUT, 0, c_process_from_pid, NULL},
    {"process_snapshot.buf", sizeof(struct usage_process), U_OUT, 0,
     c_snapshot_buf, NULL},
    {"process_snapshot.total", 8, U_OUT, 0, c_snapshot_total, NULL},
    {"system_usage.out", sizeof(struct usage_system), U_OUT, 0, c_system_usage,
     NULL},
    {"system_log.buf", 16, U_OUT, 0, c_system_log_buf, NULL},
    {"system_log.span", sizeof(struct usage_log_span), U_OUT, 0,
     c_system_log_span, NULL},
    {"process_pid.out", 8, U_OUT, 0, c_process_pid, NULL},
    {"framebuffer_get_info.width", 4, U_OUT | U_RANGE_ONLY, 0, c_fb_width,
     NULL},
    {"framebuffer_get_info.bpp", 1, U_OUT | U_RANGE_ONLY, 0, c_fb_bpp, NULL},
    {"io_port_read.out", 8, U_OUT | U_RANGE_ONLY, 0, c_io_port_read, NULL},
    {"io_port_read_at.out", 8, U_OUT | U_RANGE_ONLY, 0, c_io_port_read_at,
     NULL},
    {"pci_list.buf", sizeof(struct pci_listing), U_OUT | U_RANGE_ONLY, 0,
     c_pci_list_buf, NULL},
    {"pci_list.total", 8, U_OUT | U_RANGE_ONLY, 0, c_pci_list_total, NULL},
    {"pci_open.out", 4, U_OUT | U_RANGE_ONLY, 0, c_pci_open, NULL},
    {"pci_describe.out", sizeof(struct pci_description), U_OUT | U_RANGE_ONLY,
     0, c_pci_describe, NULL},
    {"pci_config_read.out", 4, U_OUT | U_RANGE_ONLY, 0, c_pci_config_read,
     NULL},
    {"pci_open_bar.out", 4, U_OUT | U_RANGE_ONLY, 0, c_pci_open_bar, NULL},
    {"pci_open_irq.out", 4, U_OUT | U_RANGE_ONLY, 0, c_pci_open_irq, NULL},
    {"pci_open_msi.out", 4, U_OUT | U_RANGE_ONLY, 0, c_pci_open_msi_od, NULL},
    {"pci_open_msi.message", sizeof(struct pci_msi_message),
     U_OUT | U_RANGE_ONLY, 0, c_pci_open_msi_message, NULL},
    {"pci_dma_alloc.od", 4, U_OUT | U_RANGE_ONLY, 0, c_pci_dma_od, NULL},
    {"pci_dma_alloc.cpu", 8, U_OUT | U_RANGE_ONLY, 0, c_pci_dma_cpu, NULL},
    {"pci_dma_alloc.device", 8, U_OUT | U_RANGE_ONLY, 0, c_pci_dma_device,
     NULL},
};

#define CASE_COUNT (sizeof(cases) / sizeof(cases[0]))

static bool applies(const struct ucase *c, enum kind k, struct uctx *x) {
  if (K_NULL == k && (c->flags & U_OPTIONAL)) {
    return false;
  }
  if ((c->flags & U_RANGE_ONLY) && k >= K_UNMAPPED) {
    return false;
  }
  if ((c->flags & U_NOT_DEREFERENCED) &&
      (K_NULL == k || k >= K_UNMAPPED)) {
    return false;
  }
  if (K_STRADDLE == k && c->size < 2) {
    return false;
  }
  if (K_READONLY == k && !(c->flags & U_OUT)) {
    return false;
  }
  if (x->info < 0 && (c->call == c_system_usage ||
                      c->call == c_system_log_buf ||
                      c->call == c_system_log_span)) {
    return false;
  }
  return true;
}

static u64 pointer_for(struct uctx *x, const struct ucase *c, enum kind k) {
  switch (k) {
  case K_NULL:
    return 0;
  case K_KERNEL_LOW:
    return 0xffff800000000000ull;
  case K_KERNEL_HIGH:
    return 0xffffffff80000000ull;
  case K_NONCANONICAL:
    return 0x0000800000000000ull;
  case K_UNMAPPED:
    return (u64)x->hole + 0x40;
  case K_STRADDLE:
    return ((u64)x->straddle_end - c->size / 2) & ~(u64)1;
  case K_READONLY:
    return (u64)x->readonly + 0x40;
  default:
    return 0;
  }
}

struct run {
  struct uctx *x;
  const struct ucase *c;
  enum kind k;
};

static int run_case(void *arg) {
  struct run *r = arg;
  struct uctx *x = r->x;
  const struct ucase *c = r->c;
  struct mem_thread t;
  if (x->threaded && !mem_thread_start(&t)) {
    return 80;
  }
  if (ERROR_SUCCESS != sa_channel(&x->reader, &x->writer)) {
    return 81;
  }
  x->kind = r->k;
  memset(x->straddle_end - PAGE, 0xa5, PAGE);
  u64 p = pointer_for(x, c, r->k);
  int lowest = mem_lowest_free_od();
  u64 me = 0;
  UNUSED(sa_process_pid(OD_SELF, &me));

  err_t e = c->call(x, p);

  u64 now = 0;
  UNUSED(sa_process_pid(OD_SELF, &now));
  if (now != me) {
    mem_raw_exit(0);
  }
  if (c->flags & U_EXITS_138) {
    test_check_fail(__FILE__, __LINE__, "%s with %s returned %s (%d)",
                    c->name, kind_names[r->k], error_name(e), e);
    return 0;
  }
  err_t want = c->want ? c->want : ERROR_INVALID_USER_MEMORY;
  if (ERROR_SUCCESS == e) {
    test_check_fail(__FILE__, __LINE__, "%s accepted a %s pointer (0x%llx)",
                    c->name, kind_names[r->k], (unsigned long long)p);
  } else if (want != e && !(c->flags & U_ANY_ERROR)) {
    test_check_fail(__FILE__, __LINE__, "%s with a %s pointer: %s (%d), want %s",
                    c->name, kind_names[r->k], error_name(e), e,
                    error_name(want));
  }
  int lowest_after = mem_lowest_free_od();
  CHECK_MSG(lowest == lowest_after,
            "%s with a %s pointer: lowest free od %d became %d", c->name,
            kind_names[r->k], lowest, lowest_after);
  if (K_STRADDLE == r->k && (c->flags & U_OUT)) {
    for (char *b = (char *)p; b < x->straddle_end; b++) {
      if ((char)0xa5 != *b) {
        test_check_fail(__FILE__, __LINE__,
                        "%s wrote the mapped half of a straddling pointer",
                        c->name);
        break;
      }
    }
  }
  if (c->after) {
    c->after(x);
  }
  if (x->threaded) {
    mem_thread_stop(&t);
  }
  return 0;
}

static void setup(struct uctx *x, bool threaded) {
  memset(x, 0, sizeof(*x));
  x->threaded = threaded;
  x->alloc = sa_default_allocator();
  REQUIRE_OK(sa_kpoll_create(&x->kpoll));
  x->info = test_system_info_od();
  x->scratch = mem_map(2 * PAGE);
  memset(x->scratch, 0, 2 * PAGE);
  *(int *)(x->scratch + 0x100) = 1;
  *(struct timespec *)(x->scratch + 0x500) =
      (struct timespec){.tv_nsec = 1000000};
  x->thread_ran = (volatile u32 *)(x->scratch + PAGE);
  // Mapped pages on both sides, so a child's thread stack cannot land there.
  char *fenced = mem_map(3 * PAGE);
  REQUIRE_OK(sa_munmap(fenced + PAGE, PAGE));
  x->hole = fenced + PAGE;
  char *pair = mem_map(3 * PAGE);
  memset(pair, 0xa5, PAGE);
  REQUIRE_OK(sa_munmap(pair + PAGE, PAGE));
  x->straddle_end = pair + PAGE;
  void *ro = NULL;
  REQUIRE_OK(sa_mmap(NULL, PAGE, PROT_READ, MEM_ANON, -1, 0, &ro));
  x->readonly = ro;
  (void)*(volatile char *)ro;
  x->fixed = mem_free_range(PAGE);
  x->thread_stack = mem_map(16 * PAGE);
}

static void sweep(bool threaded, enum kind first, enum kind last) {
  struct uctx x;
  setup(&x, threaded);
  for (size_t i = 0; i < CASE_COUNT; i++) {
    const struct ucase *c = &cases[i];
    if (threaded && (c->flags & (U_EXITS_138 | U_RANGE_ONLY))) {
      continue;
    }
    for (int k = first; k <= last; k++) {
      if (!applies(c, (enum kind)k, &x)) {
        continue;
      }
      struct run r = {&x, c, (enum kind)k};
      int code = test_wait(test_spawn(run_case, &r), 10000);

      if (c->flags & U_EXITS_138) {
        CHECK_MSG(138 == code, "%s with a %s pointer: exit %d, want 138",
                  c->name, kind_names[k], code);
      } else {
        CHECK_MSG(0 == code, "%s with a %s pointer: child exit %d", c->name,
                  kind_names[k], code);
      }
    }
  }
}

TEST_CASE(userptr_sweep, 120000, 0) {
  sweep(false, K_NULL, K_STRADDLE);
}

TEST_CASE(userptr_sweep_multithreaded, 120000, 0) {
  sweep(true, K_UNMAPPED, K_STRADDLE);
}

TEST_CASE(userptr_readonly_outputs, 60000, 0) {
  sweep(false, K_READONLY, K_READONLY);
}

TEST_CASE(userptr_readonly_outputs_multithreaded, 60000, 0) {
  sweep(true, K_READONLY, K_READONLY);
}

TEST(userptr_zero_length_is_never_dereferenced) {
  CHECK_OK(syscall(SYS_RANDOMFILL, 0xffff800000000000ull, 0, 0, 0, 0));
  CHECK_OK(syscall(SYS_RANDOMFILL, 0, 0, 0, 0, 0));
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  struct timespec timeout = {0};
  u64 sent = 0;
  CHECK_OK(syscall_long(SYS_IPC_SEND, (u64)w, 0xffffffff80000000ull, 0, 0, 0,
                        (u64)&sent, (u64)&timeout, 0, 0, 0));
  u64 len = 99, count = 99;
  CHECK_OK(syscall_long(SYS_IPC_RECV, (u64)r, 0xffffffff80000000ull, 0,
                        (u64)&len, 0, 0, (u64)&count, (u64)&timeout, 0, 0));
  CHECK_EQ(len, 0);
  CHECK_EQ(count, 0);
  int self = -1;
  REQUIRE_OK(sa_process_self(&self));
  u64 total = 0;
  CHECK_OK(syscall(SYS_PROCESS_SNAPSHOT, (u64)self, 0x0000800000000000ull, 0,
                   (u64)&total, (u64)sa_default_allocator()));
  CHECK_GE(total, 1);
  close(self);
  close(r);
  close(w);
}

TEST(userptr_lengths_that_overflow) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  char buf[64] = {0};
  u64 out = 0, len = 0, count = 0;
  struct timespec timeout = {0};
  int ods[IPC_MAX_ODS + 1] = {0};
  CHECK_ERR(syscall_long(SYS_IPC_SEND, (u64)w, (u64)buf, (u64)-1, 0, 0,
                         (u64)&out, (u64)&timeout, 0, 0, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(syscall_long(SYS_IPC_SEND, (u64)w, (u64)buf, 0x0000800000000000ull,
                         0, 0, (u64)&out, (u64)&timeout, 0, 0, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(syscall_long(SYS_IPC_SEND, (u64)w, (u64)buf, 8, (u64)ods,
                         IPC_MAX_ODS + 1, (u64)&out, (u64)&timeout, 0, 0, 0),
            ERROR_IPC_MESSAGE_TOO_LARGE);
  CHECK_ERR(syscall_long(SYS_IPC_SEND, (u64)w, (u64)buf, 8, (u64)ods,
                         (u64)1 << 62, (u64)&out, (u64)&timeout, 0, 0, 0),
            ERROR_IPC_MESSAGE_TOO_LARGE);
  CHECK_ERR(syscall_long(SYS_IPC_RECV, (u64)r, (u64)buf, (u64)-1, (u64)&len,
                         0, 0, (u64)&count, (u64)&timeout, 0, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(syscall(SYS_RANDOMFILL, 0x00007ffffffffff0ull, 0x20, 0, 0, 0),
            ERROR_INVALID_USER_MEMORY);
  char *end = mem_map(PAGE);
  CHECK_ERR(syscall(SYS_RANDOMFILL, (u64)end, 0xffffffffu, 0, 0, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(syscall(SYS_PROCESS_SET_NAME, (u64)buf, PROCESS_NAME_MAX + 1,
                    (u64)sa_default_allocator(), 0, 0),
            ERROR_INVALID_ARGUMENT);
  CHECK_ERR(syscall(SYS_CLOSE_ALL_EXCEPT, (u64)buf, (u64)1 << 62, 0, 0, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(syscall(SYS_MUNMAP_ALL_EXCEPT, (u64)buf, (u64)1 << 62, 0, 0, 0),
            ERROR_INVALID_ARGUMENT);
  int kp = -1;
  REQUIRE_OK(sa_kpoll_create(&kp));
  CHECK_ERR(syscall(SYS_KPOLL, (u64)kp, (u64)buf, KPOLL_MAX_EVENTS + 1, 0, 0),
            ERROR_INVALID_ARGUMENT);
  CHECK_ERR(syscall(SYS_KPOLL, (u64)kp, (u64)buf, (u64)1 << 59, 0, 0),
            ERROR_INVALID_ARGUMENT);
  int self = -1;
  REQUIRE_OK(sa_process_self(&self));
  CHECK_ERR(syscall(SYS_PROCESS_SNAPSHOT, (u64)self, (u64)buf,
                    USAGE_SNAPSHOT_MAX + 1, (u64)&count,
                    (u64)sa_default_allocator()),
            ERROR_INVALID_ARGUMENT);
  CHECK_ERR(syscall(SYS_PCI_LIST, (u64)-1, (u64)buf, (u64)1 << 60,
                    (u64)&count, 0),
            ERROR_INVALID_USER_MEMORY);
  if (test_system_info_od() >= 0) {
    struct usage_log_span span;
    CHECK_ERR(syscall(SYS_SYSTEM_LOG, (u64)test_system_info_od(), 0, (u64)buf,
                      (u64)-1, (u64)&span),
              ERROR_INVALID_USER_MEMORY);
  }
  close(self);
  close(kp);
  close(r);
  close(w);
  CHECK_OK(sa_munmap(end, PAGE));
}

static void send_from_untouched_memory(void) {
  enum { PAGES = 4 };
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  void *src = NULL;
  REQUIRE_OK(sa_mmap(NULL, PAGES * PAGE, MEM_RW, MEM_ANON, -1, 0, &src));
  static u8 dst[PAGES * PAGE];
  memset(dst, 0xAA, sizeof(dst));
  struct usage_process before, after;
  // The first call backs the record buffer it copies into.
  REQUIRE(mem_self_usage(&before));
  REQUIRE(mem_self_usage(&before));
  CHECK_OK(sa_ipc_send(w, src, PAGES * PAGE, NULL, 0, NULL, 0));
  REQUIRE(mem_self_usage(&after));
  CHECK_EQ(after.private_frames, before.private_frames);
  u64 len = 0;
  CHECK_OK(sa_ipc_recv(r, dst, sizeof(dst), &len, NULL, 0, NULL, 0));
  CHECK_EQ(len, PAGES * PAGE);
  CHECK(mem_all_zero(dst, sizeof(dst)));
  CHECK_OK(sa_munmap(src, PAGES * PAGE));
  close(r);
  close(w);
}

TEST(userptr_send_from_untouched_memory_backs_nothing) {
  send_from_untouched_memory();
}

TEST(userptr_send_from_untouched_memory_with_a_sibling) {
  struct mem_thread t;
  REQUIRE(mem_thread_start(&t));
  send_from_untouched_memory();
  mem_thread_stop(&t);
  mem_thread_join(&t);
}
