// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef SYSCALLS_H
#define SYSCALLS_H
#ifdef __cplusplus
extern "C" {
#endif
#include <typedefs.h>

// A new argument to an existing syscall reaches libc, Rust std's
// sys/pal/salsola/syscall.rs and zap_rs's syscall.rs: change all three in
// the same commit, or give the new behaviour its own number.
//
// Retired, never reused: 0 2 3 6 7 9 11 12 15-26 28-40 43 46 48 52 54 57 68-71
// 89.
#define SYS_CLOSE 1
#define SYS_MMAP 4
#define SYS_RANDOMFILL 5
// SYS_FORK(pid_t *out_pid, int *out_child, allocator, handle_allocator): a
// non-NULL out_child gets an OBJECT_TYPE_PROCESS od for the child in the
// parent.
#define SYS_FORK 8
// SYS_DUP2(old_od, new_od, allocator): `allocator` pays if the od table grows.
#define SYS_DUP2 10
#define SYS_EXIT 13
#define SYS_WAITOD 14
// SYS_WAITOD flag: a running child returns ERROR_WAITOD_WOULD_BLOCK at once.
#define WAITOD_NOHANG 1
#define SYS_CHANNEL 27
// Port I/O on a single-port object.
#define SYS_IO_PORT_READ 41
#define SYS_IO_PORT_WRITE 42
#define SYS_FRAMEBUFFER_GET_INFO 44
// Closes every od the caller holds except the ones listed.
#define SYS_CLOSE_ALL_EXCEPT 45
// SYS_KPOLL_CREATE(int *out_od, allocator): an empty kpoll set.
#define SYS_KPOLL_CREATE 47
// The TSC frequency in MHz, for converting a userland rdtsc delta.
#define SYS_TSC_MHZ 49
// Acknowledges the pending interrupt on a SYS_PCI_OPEN_IRQ od and sends EOI.
// Waiting for one is a kpoll() on the od.
#define SYS_IRQ_ACK 50
// Per-od blocking mode and IPC timeout; the commands are in sys/ipc_control.h.
#define SYS_IPC_CONTROL 51
// SYS_MUNMAP(addr, length): unmaps the caller's pages in the range, splitting
// mappings it cuts.
#define SYS_MUNMAP 53
// Port I/O at an offset into a range from SYS_PCI_OPEN_BAR.
#define SYS_IO_PORT_READ_AT 55
#define SYS_IO_PORT_WRITE_AT 56
// Registers the one user entry point every signal is delivered to; 0
// unregisters. Reset by exec, kept by fork.
#define SYS_SIGNAL_DISPATCH 58
// Whether this task handles `signo` itself; if not, its default action runs in
// the kernel. SIGNAL_KILL can never be enabled.
#define SYS_SIGACTION 59
// SYS_SIGNAL_SEND(od, signo): `od` is a process handle with
// PROCESS_RIGHT_SIGNAL, a thread handle, a process group, or OD_SELF.
// signo 0 sends nothing: it only reports whether the target exists.
// The target acts on the signal at its next return to ring 3; wait on a
// SIGNAL_KILL with SYS_WAITOD to know it finished.
#define SYS_SIGNAL_SEND 60
// SYS_SIGNAL_SEND's od for the calling thread, SYS_PROCESS_PID's,
// SYS_PROCESS_FROM_PID's and SYS_GROUP_*'s for the calling process. Not -1,
// which callers hold as "no handle".
#define OD_SELF (-2)
// Resumes what was saved at signal delivery and returns the interrupted
// syscall's value. Takes the dispatch entry's frame pointer. The dispatch
// calls it: its return slot is poisoned, so returning instead faults.
#define SYS_SIGRETURN 61

// A RESERVED allocator holds its frames from the mint on, so a draw against it
// cannot fail until they are spent. BEST_EFFORT draws from what is left, or,
// below a reserve, from that reserve's frames.
enum alloc_tier {
  ALLOC_TIER_BEST_EFFORT = 0,
  ALLOC_TIER_RESERVED,
};

#define ALLOC_MAX_RESERVE_FRAMES ((u64)16384)

// No limit. Only the root allocator, init's, carries it.
#define ALLOC_NO_LIMIT ((u64) - 1)

// The most address space one mmap may reserve, whatever its allocator allows.
#define ALLOC_MAX_RESERVATION ((u64)256 << 20)

// Every allocating syscall takes the allocator that pays as an od, and no
// value means "none". A channel's funder cannot be spent as an allocator.
// An allocator's limit is in frames: user pages, page tables and the
// kernel's own objects all count against it.
//
// SYS_ALLOC_MINT(parent, tier, limit, int *out_od): an allocator that can name
// only what `parent` still has. A reserved mint is itself charged to `parent`.
#define SYS_ALLOC_MINT 62
// SYS_ALLOC_REDUCE(od, limit): the limit becomes the lower of `limit` and the
// current one (ALLOC_NO_LIMIT keeps it), for every holder. Refused below what
// is already spent. A reserve gives the idle frames at the end of its run
// back to `parent`.
#define SYS_ALLOC_REDUCE 63

// Record layouts for these are in sys/usage.h.
//
// SYS_PROCESS_SELF(allocator, int *out_od): a handle to the caller with every
// PROCESS_RIGHT_*.
#define SYS_PROCESS_SELF 64
// SYS_PROCESS_SNAPSHOT(od, struct usage_process *buf, u64 capacity,
// u64 *out_total, allocator): `od`'s process and its live descendants,
// *out_total of them, of which at most capacity are written. `allocator`
// pays for the kernel's copy of the records while they are gathered.
#define SYS_PROCESS_SNAPSHOT 65
// SYS_SYSTEM_USAGE(od, struct usage_system *out), od being the
// OBJECT_TYPE_SYSTEM_INFO the kernel installs for pid 1.
#define SYS_SYSTEM_USAGE 66
// SYS_PROCESS_PID(od, u64 *out_pid): the pid of a process handle with
// PROCESS_RIGHT_INSPECT, or the caller's own for OD_SELF.
#define SYS_PROCESS_PID 67

// PCI, through the bus object the kernel installs for pid 1 at "/hw/pci"
// and the function objects opened from it. Types are in sys/pci.h.
//
// SYS_PCI_LIST(bus_od, struct pci_listing *buf, u64 capacity,
// u64 *out_total): every function found at boot, *out_total of them, of
// which at most capacity are written.
#define SYS_PCI_LIST 72
// SYS_PCI_OPEN(bus_od, bus, slot, func, int *out_od, allocator): the
// function's one live object, at PCI_WRITE_DEVICE. Refused for a bridge and
// for a function that already has one.
#define SYS_PCI_OPEN 73
// SYS_PCI_DESCRIBE(od, struct pci_description *out)
#define SYS_PCI_DESCRIBE 74
// SYS_PCI_CONFIG_READ(od, offset, width, u32 *out)
#define SYS_PCI_CONFIG_READ 75
// SYS_PCI_CONFIG_WRITE(od, offset, width, value): within the object's
// enum pci_write_level.
#define SYS_PCI_CONFIG_WRITE 76
// SYS_PCI_NARROW(od, level): lowers the object's write level for every
// holder. Never raises it.
#define SYS_PCI_NARROW 77
// SYS_PCI_OPEN_BAR(od, bar, offset, length, cache, int *out_od, allocator):
// an mmap-able range of a memory BAR, or a port range of an I/O BAR.
#define SYS_PCI_OPEN_BAR 78
// SYS_PCI_OPEN_IRQ(od, int *out_od, allocator): the function's INTx line.
#define SYS_PCI_OPEN_IRQ 79
// SYS_PCI_DMA_ALLOC(od, size, addr_limit, int *out_od, void **out_cpu,
// u64 *out_device, allocator): zeroed memory mapped into the caller at
// *out_cpu, which the device reaches at *out_device, wholly below
// addr_limit.
#define SYS_PCI_DMA_ALLOC 80
// SYS_PCI_DMA_MAP(od, shm, offset, length, addr_limit, int *out_od,
// u64 *out_addresses, capacity, allocator): lets the device reach a range of
// a shared-memory object, wholly below addr_limit. out_addresses[i] is where
// it reaches page i of the range. *out_od is the mapping.
#define SYS_PCI_DMA_MAP 110
// SYS_SYSTEM_LOG(od, position, char *buf, capacity,
// struct usage_log_span *out): what went out the console - kernel output
// and every write to the serial channel - from byte `position` on, or from
// the oldest byte the kernel still holds if that is later. od is the
// OBJECT_TYPE_SYSTEM_INFO.
#define SYS_SYSTEM_LOG 81
// SYS_SHM_CREATE(length, int *out_od, allocator): memory shared by mapping
// it. Nothing is backed until a range is mapped, and then every page of
// that range is, charged to `allocator`, or the mmap fails.
#define SYS_SHM_CREATE 82
// SYS_MUNMAP_ALL_EXCEPT(void *const *keep, count): unmaps every mapping but
// the ones containing one of `count` addresses, at most MUNMAP_KEEP_MAX.
// Unmaps nothing unless every address is inside a mapping.
#define SYS_MUNMAP_ALL_EXCEPT 83
#define MUNMAP_KEEP_MAX 16
// SYS_PROCESS_SET_NAME(const char *name, length, allocator): what fault
// reports and SYS_PROCESS_SNAPSHOT call this process. A label the process
// picks for itself, so nothing may treat it as an identity.
#define SYS_PROCESS_SET_NAME 84
#define PROCESS_NAME_MAX 256
// SYS_DUP(od, int offset, int *out_od, allocator): a second od for the same
// object, the lowest free at or above `offset`, with `allocator` paying if the
// od table grows.
#define SYS_DUP 85
// SYS_SET_FSBASE(u64 base): the calling thread's FS.BASE, a user address.
#define SYS_SET_FSBASE 86
// SYS_THREAD_CREATE(const struct thread_start *start, int allocator,
// int handle_allocator, int *out_od, u64 *out_tid): a thread of the calling
// process, paid for by `allocator`. *out_od is an OBJECT_TYPE_THREAD,
// charged to `handle_allocator`: waitod on it returns once the thread has
// exited, and a signal sent through it goes to that thread alone.
#define SYS_THREAD_CREATE 87
// SYS_THREAD_EXIT(u8 code): ends the calling thread; a waitod on its handle
// gives `code`. The last thread to exit exits the process, with 0.
#define SYS_THREAD_EXIT 88
// SYS_FUTEX_WAKE(const u32 *word, u64 count, u64 *out_woken): wakes up to
// `count` of this process's threads waiting on `word`.
#define SYS_FUTEX_WAKE 90
// SYS_MPROTECT(void *addr, u64 length, int prot): every mapping in the
// page-aligned range takes `prot`, split where the range cuts it. Refused
// with nothing changed if any page of the range is in no mapping.
#define SYS_MPROTECT 91
// SYS_SLEEP(struct timespec *duration): in-out, see the timeouts below.
#define SYS_SLEEP 92
// SYS_UPTIME(struct timespec *out): time since boot. Not gated: a process
// already observes its own position in time through scheduling.
#define SYS_UPTIME 93
// SYS_KPOLL(od, struct kevent *events, nevents, size_t *nchanges,
// struct timespec *timeout): in-out, see the timeouts below.
#define SYS_KPOLL 94
// SYS_IPC_SEND(od, buf, length, const int *ods, od_count, u64 *out_sent,
// struct timespec *timeout)
#define SYS_IPC_SEND 95
// SYS_IPC_RECV(od, buf, length, u64 *out_len, int *ods, od_capacity,
// u64 *out_od_count, struct timespec *timeout, allocator): `allocator` pays
// for the od table to hold what arrives, and is read only when od_capacity
// is not 0.
#define SYS_IPC_RECV 96
// SYS_FUTEX_WAIT(const u32 *word, u32 expected,
// const struct timespec *timeout): sleeps while *word == expected until a
// SYS_FUTEX_WAKE on `word` from this process, the timeout (ERROR_TIMEOUT) or
// a signal (ERROR_RESTART). Returns ERROR_SUCCESS at once if *word !=
// expected, and a wakeup is no promise that it changed: the caller always
// rechecks.
#define SYS_FUTEX_WAIT 97
// SYS_THREAD_SELF(allocator, int *out_od, u64 *out_tid): an od for the
// calling thread's OBJECT_TYPE_THREAD, the same object on every call and the
// one SYS_THREAD_CREATE gave out. `allocator` pays for the od and, on the
// first call for a process's first thread, the object.
#define SYS_THREAD_SELF 98
// SYS_PROCESS_MINT(od, u32 rights, int *out_od, allocator): a new handle to
// `od`'s process carrying `rights`, which must all be rights `od` has.
#define SYS_PROCESS_MINT 99
// SYS_IPC_CALL(od, buf, length, const int *ods, od_count, int *out_reply,
// struct timespec *timeout, allocator): SYS_IPC_SEND with a new channel's
// writer as ods[0], ahead of `ods`. Its reader, charged to `allocator`, comes
// back in *out_reply; on failure it was never installed.
#define SYS_IPC_CALL 100
// SYS_PCI_OPEN_MSI(od, index, int *out_od, struct pci_msi_message *out,
// allocator): MSI-X table entry `index`, or with no MSI-X the function's one
// MSI message at index 0, enabled. The driver writes *out into an MSI-X
// entry and unmasks it itself; MSI is programmed already.
#define SYS_PCI_OPEN_MSI 101
// SYS_PROCESS_FROM_PID(od, pid, int *out_od, allocator): a handle to `pid` if
// it is `od`'s process or a descendant of it, with `od`'s rights, else
// ERROR_TASK_NOT_FOUND. A pid never reaches outside the subtree of a process
// the caller holds. An exited descendant is found until it is reaped.
#define SYS_PROCESS_FROM_PID 102
// A process is in at most one process group, and a forked child joins its
// parent's. SYS_SIGNAL_SEND on a group signals every member, or fails with
// ERROR_TASK_NOT_FOUND if it has none.
//
// SYS_GROUP_CREATE(int *out_od, allocator): a new, empty group.
#define SYS_GROUP_CREATE 103
// SYS_GROUP_ATTACH(group, process): moves `process` into `group`. `process`
// is OD_SELF or a handle with PROCESS_RIGHT_GROUPING and PROCESS_RIGHT_SIGNAL.
#define SYS_GROUP_ATTACH 104
// SYS_GROUP_DETACH(process): leaves `process` in no group. `process` is
// OD_SELF or a handle with PROCESS_RIGHT_GROUPING.
#define SYS_GROUP_DETACH 105
// SYS_GROUP_SELF(int *out_od, allocator): the caller's own group, or
// ERROR_NO_GROUP.
#define SYS_GROUP_SELF 106
// SYS_PROCESS_PARENT_PID(u64 *out_pid): the caller's parent's pid, init's
// once that parent has exited, and 0 for init itself.
#define SYS_PROCESS_PARENT_PID 107
// SYS_ALLOC_QUERY(od, u64 *out_limit, u64 *out_left): the most frames a
// draw on `od` could ever hold, and how many it could take now. Each is the
// lowest along the allocators a draw is charged to, and with no reserve
// among them, also what the machine has and has free.
#define SYS_ALLOC_QUERY 108
// SYS_CORE_COUNT(u64 *out): the cores running. Not gated: the machine's
// shape, as SYS_TSC_MHZ is.
#define SYS_CORE_COUNT 109
#define SYS_ADJTIME 170

// Signal numbers are the POSIX ones.
#define SIGNAL_MAX 31
#define SIGNAL_KILL 9
// Ends a process that does not handle it, with exit code 128 + 2.
#define SIGNAL_INT 2
// Synchronous faults, never pending: delivered to the faulting task at once,
// only if it enabled them. The third dispatch argument is CR2 for a page fault
// and the faulting instruction's address otherwise.
#define SIGNAL_ILL 4
#define SIGNAL_TRAP 5
#define SIGNAL_FPE 8
#define SIGNAL_SEGV 11

// Most ods one ipc_send() can attach. ipc_recv() closes any past the
// capacity its caller passed.
#define IPC_MAX_ODS 16
#define IPC_MAX_MSG_SIZE (32 * 1024)

// A timeout is a duration in a struct timespec. SYS_IPC_SEND, SYS_IPC_RECV,
// SYS_KPOLL and SYS_SLEEP take it in-out: the kernel writes back what is left
// of it, so a re-issued call with the same arguments continues the same wait.
//
// Values that are not plain durations:
//   NULL                  - wait indefinitely. SYS_SLEEP refuses it.
//   tv_sec >= TIMEOUT_FOREVER_SEC
//                         - also indefinitely, never decremented, and what
//                           an indefinite wait is written back as.
//   {0, 0}                - one attempt, then ERROR_*_WOULD_BLOCK.
//                           This is exactly what O_NONBLOCK means.
//   tv_sec == TIMEOUT_DEFAULT_SEC
//                         - SYS_IPC_SEND/SYS_IPC_RECV only: the object's own
//                           configured timeout (IPC_CONTROL_SET_TIMEOUT, or
//                           O_NONBLOCK for zero). Any other negative tv_sec,
//                           or tv_nsec outside [0, 1e9), is refused.
//
// TIMEOUT_DEFAULT_SEC is resolved once, at entry, and the concrete remainder
// written back, so a retry never consults the object again.
#define TIMEOUT_DEFAULT_SEC (-1)
// Low enough that a deadline of now plus any shorter duration fits in u64 ns.
#define TIMEOUT_FOREVER_SEC ((i64)1 << 32)

// The same two cases as a u64: ms in libc's sa_ipc_send()/sa_ipc_recv(),
// ns inside the kernel.
#define TIMEOUT_IPC_FOREVER ((u64) - 1)
#define TIMEOUT_IPC_DEFAULT ((u64) - 2)

#ifdef __cplusplus
}
#endif
#endif // SYSCALLS_H
