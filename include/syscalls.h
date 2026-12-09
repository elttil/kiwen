// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef SYSCALLS_H
#define SYSCALLS_H
#ifdef __cplusplus
extern "C" {
#endif
// Guarded since this stopped being only #defines: enum alloc_tier
// below is a definition, and this header is included more than once in
// several translation units.
#include <typedefs.h>

// Adding an argument to an existing syscall breaks every caller that
// predates it, and this tree has three. libc is only one of them:
//
//   userland/libc/                                 every syscall
//   toolchain/rust/library/std/src/sys/pal/salsola/syscall.rs
//                                                  MMAP, EXIT, CLOSE, CHANNEL,
//                                                  IPC_SEND/RECV
//   userland/zap_rs/src/syscall.rs                 CLOSE, KPOLL, KPOLL_CREATE,
//                                                  CHANNEL, IPC_SEND/RECV,
//                                                  IPC_CONTROL, SLEEP
//
// A caller that does not know about a new argument leaves that register
// holding whatever it last held, and the kernel reads it as a real value.
// Two ways that goes wrong, both of which have happened:
//
//   - garbage. A Rust binary's crt0.s parks the mount-blob length in r13,
//     which is args[7], so SYS_IPC_CALL read a length as an allocator fd.
//   - a plausible zero. zap_rs passed 0 for the new slots, and fd 0 is
//     stdin, so alloc_resolve() answered ERROR_INVALID_OD.
//
// Neither is distinguishable from a deliberate value, so the kernel cannot
// paper over it and there is no version negotiation here to lean on. The
// rule is therefore: **extend a syscall's arguments and update all three
// callers in the same change**, or give the new behaviour its own syscall
// number. Grep for the SYS_ name, not for the libc wrapper.
//
// 0 retired: was SYS_OPEN, replaced by the fs_request/fs_reply IPC
// protocol (see sys/fsproto.h, userland/libc/async_fs.c).
#define SYS_CLOSE 1
// 2 retired: was SYS_WRITE, ditto.
// 3 retired: was SYS_READ, ditto.
#define SYS_MMAP 4
#define SYS_RANDOMFILL 5
// 6 retired: was SYS_LSEEK. The stream position is purely a userspace one
// now (fs_position_* in async_fs.c).
// 7 retired: was SYS_FSTAT. fstat() goes over fs_request/fs_reply
// (FS_OP_STAT) instead.
// Second argument is an optional `int *out_child`. NULL is plain fork: a
// bare pid and nothing else. Non-NULL mints an OBJECT_TYPE_PROCESS
// capability naming the child and installs it in the *parent's* fd table -
// the only way to waitod() on one specific child or to terminate it via
// SYS_SIGNAL_SEND. The child is never given one for itself.
#define SYS_FORK 8
// 9 retired: was SYS_EXEC, from a path.
// SYS_DUP2(old_od, new_od, allocator): `allocator` pays if the od table grows.
#define SYS_DUP2 10
// 11 retired: was SYS_PIPE, removed pending a channel-based
// replacement.
// 12 retired: was SYS_KPOLL with an i32 ms timeout.
#define SYS_EXIT 13
#define SYS_WAITOD 14
// Fourth argument to SYS_WAITOD. Without it the call parks until the
// child is dead; with it, a still-running child comes back as
// ERROR_WAITOD_WOULD_BLOCK immediately. Needed by any server that
// reaps a dead client from inside its own dispatch loop, where parking
// would freeze every other client it serves too.
#define WAITOD_NOHANG 1
// 15 retired: was SYS_GETCWD - now purely userspace, carried via the
// PWD environment variable (see getcwd.c/chdir.c), same reasoning as
// SYS_LSEEK's retirement above: no kernel-side filesystem state to
// back it anymore.
// 16 retired: was SYS_CHDIR, ditto.
// 17 retired: was SYS_FCNTL - fcntl() is a filesystem-flavored POSIX
// concept; what it actually controlled here (an fd's blocking mode
// and IPC timeout, struct vfs_fd's is_blocking/timeout_ms) is an IPC
// property, not file metadata. See SYS_IPC_CONTROL below, which
// replaces it one-for-one (same task_fcntl() body, renamed to
// task_ipc_control(), same three cmds under new IPC_CONTROL_* names -
// see include/sys/ipc_control.h).
// 18 retired: was SYS_GETDENT - now served over the ordinary
// fs_request/fs_reply protocol (FS_OP_GETDENT, see sys/fsproto.h and
// userland/libfsserver/fsserver.h's ops->getdent), same reasoning as
// SYS_GETCWD/SYS_CHDIR's retirement above: nothing speaks the old
// kernel-side VFS directory interface anymore.
// 19 retired: was SYS_FTRUNCATE - depended on the deleted
// vfs_truncate()/fd->truncate (no vfs_fd anywhere ever implemented
// it); no real caller left either (see userland/libc/unistd/
// ftruncate.c's own TODO). A real truncate primitive, if ever needed,
// belongs on the userland fs_request/fs_reply protocol like
// FS_OP_STAT/FS_OP_GETDENT, not as a kernel syscall.
// 20 retired: was SYS_NAMESPACE_OVERRIDE - only ever reachable via
// the deleted vfs_open()'s task_find_namespace_override() lookup;
// zero callers left once that was gone.
// 21 retired: was SYS_MSLEEP, a u64 ms in-out.
// 22 retired: was SYS_GET_PHYSICAL - translated any mapped address to
// its physical one, ungated and unchecked. No libc wrapper ever
// existed, so only a raw syscall() could reach it.
// 23 retired: was SYS_PREAD, replaced by the fs_request/fs_reply IPC
// protocol, same as SYS_READ above.
// 24 retired: was SYS_PWRITE, ditto for SYS_WRITE.
// 25 retired: was SYS_RECVFD - depended on the deleted vfs_recvfd()/
// fd->recvfd (no vfs_fd anywhere ever implemented it, it was already
// dead weight before this). A real sendfd()/recvfd() for POSIX fd-
// passing compatibility is still wanted eventually, but has to be
// rebuilt on top of the fs_request/fs_reply/async_fs machinery like
// everything else now, not a dedicated kernel syscall - see
// userland/libc/unistd/recvfd.c's own TODO.
// 26 retired: was SYS_SENDFD, ditto - see userland/libc/unistd/
// sendfd.c's own TODO.
#define SYS_CHANNEL 27
// 28 retired: was SYS_IPC_SEND with a u64 ms in-out timeout.
// 29 retired: was SYS_IPC_RECV, ditto.
// 30 retired: was SYS_REVOKE_DRIVER_HOST. Nothing is gated on a task flag:
// the kernel hands init every hardware capability under "/hw/".
// 31 retired: was SYS_PCI_CONFIG_READ. See SYS_PCI_CONFIG_READ below.
// 32 retired: was SYS_PCI_CONFIG_WRITE, ditto.
// 33 retired: was SYS_IRQ_SUBSCRIBE(bus, slot, func), which read the line
// out of config space itself. See SYS_PCI_OPEN_IRQ below.
// 34 retired: was SYS_EXECFD.
// 35 retired: was SYS_DMA_ALLOC, contiguous shared memory backed at
// creation. See SYS_SHM_CREATE.
// 36 retired: was SYS_DMA_GET_PHYSICAL. SYS_PCI_DMA_ALLOC returns the
// device's address.
// 37 retired: was SYS_STAGE_MOUNTS.
// 38 retired: was SYS_PCI_BAR_MAP, which decoded a BAR itself. See
// SYS_PCI_OPEN_BAR below.
// 39 retired: was SYS_EXEC_MEM.
// 40 retired: was SYS_IO_PORT_OPEN(port, width), gated on a task flag. The
// single ports a driver uses are "/hw/ps2_data" and "/hw/ps2_status".
// Legacy x86 port I/O (inb/outb/...) on a single-port object - see
// kernel/io_port.h. Not gated: the fd is scoped to its one port.
#define SYS_IO_PORT_READ 41
#define SYS_IO_PORT_WRITE 42
// 43 retired: was SYS_FRAMEBUFFER_OPEN. The boot framebuffer is
// "/hw/framebuffer", mmap-able through SYS_MMAP.
// Not gated - holding the framebuffer is already the whole capability.
#define SYS_FRAMEBUFFER_GET_INFO 44
// Closes every fd the caller has open except the ones listed - the
// capability-stripping half of a sandboxed exec (see
// task_close_all_except() in kernel/task.c). Not gated: a task can
// only ever close its own fds, same privilege it already has via
// plain SYS_CLOSE.
#define SYS_CLOSE_ALL_EXCEPT 45
// 46 retired: was SYS_UPTIME_MS, a u64 of ms.
// Mints a fresh kpoll fd directly, the same way SYS_CHANNEL/
// SYS_DMA_ALLOC mint theirs - kpoll_open() (kernel/kpoll.c) has
// always been reachable only through a "/dev/kpoll" VFS open, and
// there has been no "/dev" mount at all since devfs was torn out
// (kpoll_add_device() at boot silently no-ops - see kernel/kernel.c),
// so kpoll() itself has been completely unreachable from userland
// until this. Not gated - same reasoning as SYS_CHANNEL: creating an
// empty kpoll set grants nothing, it only ever watches fds the
// caller already holds.
#define SYS_KPOLL_CREATE 47
// 48 retired: was SYS_IPC_CALL, replaced by SYS_CHANNEL + SYS_IPC_SEND +
// SYS_IPC_RECV.

// Returns the kernel's already-calibrated TSC frequency in MHz
// (kernel/timer.c's tsc_mhz, set once at boot from HPET/PIT - see
// timer_init()). Userland executes rdtsc directly (ring 3 can, TSD is
// never set - see kernel/arch/amd64/boot.s's CR4 setup) to avoid a
// syscall's own overhead contaminating a cycle-accurate measurement;
// this syscall is only needed once per process, to convert a raw
// cycle delta into real time for logging.
#define SYS_TSC_MHZ 49

// Acknowledges a pending interrupt on a fd minted by SYS_PCI_OPEN_IRQ:
// clears the pending flag and sends EOI. *Waiting* for an interrupt needs
// no syscall of its own - the subscribed fd's can_read is flipped the same
// way every other fd signals readiness, so a plain kpoll() works. Not
// gated: holding the fd is already the entire capability.
#define SYS_IRQ_ACK 50
// Per-fd IPC behavior control (blocking mode, IPC timeout) - replaces
// SYS_FCNTL (see its retirement comment above) under a name that
// doesn't imply a filesystem concept. See include/sys/ipc_control.h
// for the IPC_CONTROL_* cmd values and kernel/task.c's
// task_ipc_control() (renamed from task_fcntl(), same body).
#define SYS_IPC_CONTROL 51
// 52 retired: was SYS_EXEC_SHM.

// Unmaps a region previously returned by SYS_MMAP from the calling task's
// address space. Anonymous mappings return their frames to the free bitmap;
// fd-backed ones route through the object's own ->close, and only once every
// reference - fd-table entries and mappings alike, across fork - is gone.
//
// `addr` is only ever compared against this task's existing mappings, never
// dereferenced, so no mmu_verify_user_pointer() is needed at the boundary.
#define SYS_MUNMAP 53
// 54 retired: was SYS_IO_PORT_OPEN_RANGE. SYS_PCI_OPEN_BAR mints a port
// range over an I/O BAR.
// Port I/O at an offset into a range from SYS_PCI_OPEN_BAR - see
// kernel/io_port.h. Not gated: the fd is bounded to exactly its range.
#define SYS_IO_PORT_READ_AT 55
#define SYS_IO_PORT_WRITE_AT 56

// Retired: a kill is SYS_SIGNAL_SEND with SIGNAL_KILL. The number
// stays spent rather than reused - nothing good comes of a stale
// binary reaching a different syscall than it was built against.
// libc's process_kill() is still the name for it.
// #define SYS_PROCESS_KILL 57

// Registers the single userland entry point the kernel jumps to when it
// delivers a signal. The kernel deliberately does not know a handler per
// signal: the per-signal table lives in libc, which dispatches and then
// calls SYS_SIGRETURN itself. 0 unregisters.
//
// Reset by exec, never inherited through it - the address belongs to a
// program that no longer exists. Inherited by fork, which keeps it.
#define SYS_SIGNAL_DISPATCH 58
// Declares whether this task wants to receive `signo` itself. A signal
// that is not enabled here takes its default action instead, which keeps
// "terminate" in the kernel rather than trusting a program to carry out
// its own termination. SIGNAL_KILL can never be enabled.
#define SYS_SIGACTION 59
// SYS_SIGNAL_SEND(od, signo): `od` is a process handle with
// PROCESS_RIGHT_SIGNAL, a thread handle, a process group, or OD_SELF.
// signo 0 sends nothing: it only reports whether the target exists.
//
// Asynchronous: this records the signal and makes the target runnable, and
// the target acts on it at its next return to ring 3. Wait on a SIGNAL_KILL
// with SYS_WAITOD to know it finished.
#define SYS_SIGNAL_SEND 60
// SYS_SIGNAL_SEND's od for the calling thread, SYS_PROCESS_FROM_PID's and
// SYS_GROUP_*'s for the calling process. Not -1, which callers hold as "no
// handle".
#define OD_SELF (-2)
// Resumes what the kernel saved when it delivered a signal, and hands
// back the interrupted syscall's own return value. Takes the frame
// pointer the dispatch entry was given. Called by the dispatch itself,
// not by a handler - there is no trampoline on the user stack, only a
// poisoned return slot, so a dispatch that returns instead of calling
// this faults rather than running on.
#define SYS_SIGRETURN 61

// Mints an allocator derived from an existing one: the authority a memory
// allocation draws on, carrying a bounded amount. Not gated, and
// deliberately so - a derived allocator can only name what its parent still
// has, and minting a reserved one is itself an allocation charged to the
// minter.
// A RESERVED allocator holds its frames: the mint takes one contiguous
// run out of the frame allocator and hands out of that run afterwards, so
// a draw against it cannot fail until the run itself is exhausted.
// BEST_EFFORT draws from whatever is left machine-wide. The tier is not a
// privilege: minting a reserved allocator is itself an allocation, charged
// to the minter and able to fail.
enum alloc_tier {
  ALLOC_TIER_BEST_EFFORT = 0,
  ALLOC_TIER_RESERVED,
};

// The most frames one reserve may hold. Bounds both the bitmap the object
// carries (one bit per frame, so 2KB here) and the run the mint has to
// find contiguously, which is the part that gets harder the later a
// reserve is minted.
#define ALLOC_MAX_RESERVE_FRAMES ((u64)16384)

// A limit of this value is "no limit", which is what the root allocator
// carries, and only init's does.
#define ALLOC_NO_LIMIT ((u64)-1)

// The most address space one call may reserve, whatever its allocator
// allows. A time bound rather than a
// memory bound: mmap costs ~859us/MiB with mmu_heap_lock held for most of
// it, which puts this at ~220ms in ring 0. The largest legitimate single
// reservation in the tree is fontd's 11.6MB glyph atlas.
#define ALLOC_MAX_RESERVATION ((u64)256 << 20)

// Every syscall that allocates takes the allocator that pays, as an
// allocator od and nothing else, and there is no value meaning "none". A
// channel records who funded it but cannot be spent as that allocator.

#define SYS_ALLOC_MINT 62
// Narrows an allocator in place: each limit becomes the lower of its
// current value and the argument (ALLOC_NO_LIMIT keeps it). Refused below
// what is already spent.
// Every holder of the object sees the change.
#define SYS_ALLOC_REDUCE 63

// Record layouts for these are in sys/usage.h.
//
// SYS_PROCESS_SELF(allocator, int *out_od): a handle to the caller with every
// PROCESS_RIGHT_*. Inherited across fork like any other fd.
#define SYS_PROCESS_SELF 64
// SYS_PROCESS_SNAPSHOT(od, struct usage_process *buf, u64 capacity,
// u64 *out_total, allocator): `od`'s process and its live descendants,
// *out_total of them, of which at most capacity are written. `allocator`
// pays for the kernel's copy of the records while they are gathered.
#define SYS_PROCESS_SNAPSHOT 65
// SYS_SYSTEM_USAGE(od, struct usage_system *out), od being the
// OBJECT_TYPE_SYSTEM_INFO the kernel installs for pid 1.
#define SYS_SYSTEM_USAGE 66
// SYS_PROCESS_PID(od, u64 *out_pid): the pid an OBJECT_TYPE_PROCESS names,
// or the caller's own for od -1. Needs no right on the handle.
#define SYS_PROCESS_PID 67
// 68 retired: was SYS_PCI_BAR_GET_SIZE. SYS_PCI_DESCRIBE reports BAR sizes.
// 69 retired: was SYS_PCI_BAR_SUBRANGE. SYS_PCI_OPEN_BAR takes a range.
// 70 retired: was SYS_MMIO_OPEN(physical, ...). SYS_PCI_OPEN_BAR mints MMIO
// over a function's own memory BARs.
// 71 retired: was SYS_IRQ_SUBSCRIBE(line). SYS_PCI_OPEN_IRQ subscribes to a
// function's own line.

// PCI, through the bus object the kernel installs for pid 1 at "/hw/pci"
// and the function objects opened from it. Types are in
// sys/pci.h.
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
// 89 retired: was SYS_FUTEX_WAIT with a u64 ms timeout.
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
// const struct timespec *timeout)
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
#define SYS_ADJTIME 170

// Signal numbers are the POSIX ones; userland/libc/include/signal.h is
// the authority for the names. The kernel only needs the bound and the
// one signal userland must never be able to handle.
#define SIGNAL_MAX 31
#define SIGNAL_KILL 9
// Ends a process that does not handle it, with exit code 128 + 2.
#define SIGNAL_INT 2
// The synchronous faults. These are never pending: they are delivered
// at the instant they happen, to the task that caused them, and only
// if that task asked for them - see task_deliver_fault(). The third
// dispatch argument is CR2 for a page fault and the faulting
// instruction's own address for every other one.
#define SIGNAL_ILL 4
#define SIGNAL_TRAP 5
#define SIGNAL_FPE 8
#define SIGNAL_SEGV 11

// Most fds one ipc_send() can attach. ipc_recv() closes any past the
// capacity its caller passed.
#define IPC_MAX_ODS 16
#define IPC_MAX_MSG_SIZE (32 * 1024)

// A timeout is a duration in a struct timespec. SYS_IPC_SEND, SYS_IPC_RECV
// and SYS_SLEEP take it in-out: the kernel writes back what is left of it
// before returning. That is what lets a caller that has to re-issue
// the call do so with byte-identical arguments and still have the wait
// mean the same thing - the remaining time shrinks across attempts
// instead of restarting, so the loop cannot be kept alive forever by
// something interrupting it.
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
// TIMEOUT_DEFAULT_SEC is resolved once, at entry, and the concrete
// remainder written back in its place. A retry therefore uses that
// snapshot and never consults the object again - an object can be
// named by several fds and survives fork, so another holder
// reconfiguring it must not change the length of a wait already in
// progress. It exists for the POSIX-shaped read/write wrappers, which
// have nowhere but object state to keep the flag; new code should pass
// a real duration, which is private to the caller.
#define TIMEOUT_DEFAULT_SEC (-1)
// Low enough that a deadline of now plus any shorter duration fits in u64 ns.
#define TIMEOUT_FOREVER_SEC ((i64)1 << 32)

// The same two cases as a u64: ms in libc's sa_ipc_send()/sa_ipc_recv(),
// ns inside the kernel.
#define TIMEOUT_IPC_FOREVER ((u64)-1)
#define TIMEOUT_IPC_DEFAULT ((u64)-2)

#ifdef __cplusplus
}
#endif
#endif // SYSCALLS_H
