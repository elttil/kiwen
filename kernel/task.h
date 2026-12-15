// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef TASK_H
#define TASK_H
#include <arch/amd64/fpu.h>
#include <arch/amd64/idt.h>
#include <error.h>
#include <list.h>
#include <mmu.h>
#include <object.h>
#include <sb.h>
#include <stdbool.h>
#include <stddef.h>
#include <sv.h>
#include <sys/kpoll.h>
#include <sys/types.h>
#include <typedefs.h>
#include <ubuf.h>

struct memory_mapping {
  struct object *obj;
  // Pays for this mapping's address space; a counted reference.
  struct object *allocator;
  void *address;
  size_t length;
  int prot;
  int flags;
  // Links mappings removed under mappings_lock, to be released after it.
  struct memory_mapping *next_removed;
};
DEFINE_LIST_STRUCT(list_memory, struct memory_mapping *)
DEFINE_LIST_STRUCT(list_object, struct object *)

// One past the highest od a task can hold. The table grows to whatever
// index dup2() names, so this bounds what one syscall can allocate.
#define TASK_OD_LIMIT (1 << 20)

// What a killed process exits with.
#define TASK_KILL_EXIT_CODE 137

// GET_ODs one syscall can make in a multithreaded process.
#define TASK_HELD_MAX (IPC_MAX_ODS + 8)

struct tcb {
  u64 rsp;
  u64 cr3;
  u64 rsp0;
} __attribute__((packed));

#define TASK_WAIT_READ 1
#define TASK_WAIT_WRITE 2

struct wait {
  struct object *obj;
  int flag;
  // Absolute, in timer_get_ns() units.
  u64 timeout;
  bool has_timeout;
};

struct child_list {
  struct process *process;
  struct child_list *next;
};

// What something that must not keep a task alive points at instead of the
// task. `task` goes NULL when the task is freed; read it only under `lock`.
struct task_anchor {
  lock_t lock;
  u32 references;
  struct task *task;
};

struct task_anchor *task_anchor_hold(struct task *task);
void task_anchor_release(struct task_anchor *anchor);

// What the threads of one process share.
struct process {
  u64 pid;
  // One per task of this process, one per handle naming it, one per kpoll
  // it created. Atomic.
  u32 references;

  struct sv program_name;
  struct mmu_directory *directory;
  // A leaf: nothing else is acquired while it is held.
  lock_t ods_lock;
  struct list_object_ctx ods;
  // Taken before mmu_heap_lock, never after.
  lock_t mappings_lock;
  struct task *mappings_holder;
  struct list_memory_ctx mappings;
  // The live slots of `mappings`, sorted by address.
  u32 *mapping_order;
  u64 mapping_order_length;
  u64 mapping_order_capacity;
  // Set before a second thread first runs. Until then only the one thread
  // touches ods and mappings.
  bool ever_multithreaded;

  // Process-directed: any one thread not blocking a signal takes it.
  // Atomic, as are signal_handled's updates.
  u32 signal_pending;
  u32 signal_handled;
  u64 signal_dispatch;

  // Every task of this process, linked by thread_next, under task_list_lock.
  struct task *threads;
  // Tasks not yet off-core after they died. Atomic. The directory is
  // only freed once this is 0, so no core still has it loaded.
  u32 unretired;
  // Bumped each time a child becomes reapable. Atomic.
  u32 child_gen;

  lock_t child_list_lock;
  struct child_list *children;

  // Guarded by the parent's child_list_lock, not this process's.
  struct child_list sibling;

  lock_t death_lock;
  // Threads that have not begun to exit.
  u32 live_threads;
  // Every thread is to exit; exit_code is the process's.
  bool exiting;
  // The last thread has exited. Reapable once unretired is also 0.
  bool is_dead;
  u8 exit_code;
  struct process *parent;

  // Set under task_list_lock when the parent reaps this process.
  bool reaped;

  // Under group_lock in group.c. A sealed process never joins a group again.
  struct object *group;
  struct process *group_next;
  struct process *group_prev;
  bool group_sealed;

  // Atomic: every core running one of its threads charges this.
  u64 cpu_us;
  u64 reaped_cpu_us;
  // Snapshot walks of `directory` in progress; see usage_wait_unpinned().
  u32 directory_pins;

  // Every process, under task_list_lock.
  struct process *next;
};

void process_hold(struct process *p);
void process_release(struct process *p);
// True for `root` itself too. task_list_lock held: parent only changes under
// it, in task_thread_exit().
bool process_is_descendant(struct process *p, struct process *root);

struct task {
  struct tcb tcb;
  u64 tid;
  struct task_anchor *anchor;
  struct process *process;
  // In process->threads, under task_list_lock.
  struct task *thread_next;
  // A reference to its OBJECT_TYPE_THREAD; NULL for a process's first.
  struct object *thread_obj;

  // Always initialized: FXRSTOR faults on kmalloc_from()'s scrambled bytes.
  u8 fpu_state[FPU_STATE_SIZE] __attribute__((aligned(FPU_STATE_ALIGN)));

  bool in_use;
  // While in_use, the core it is on; a wakeup has to go there.
  u8 core;
  // Switched away from while runnable; the handoff that clears in_use pokes.
  bool left_runnable;

  // Set by task_claim(), cleared once this task resumes; NULL otherwise.
  struct task *switch_predecessor;

  // In PML4 index 511, shared by every directory, so fork can write the
  // child's first frame. Freed with the task, never by the task itself.
  void *kernel_stack;
  u64 fsbase;

  // NULL: the first run returns to userland through a synthetic frame.
  void (*entry_fn)(void *);
  void *entry_arg;

  struct kpoll *active_kpoll;
  // timer_get_ns() units, (u64)-1 for none; read only while active_kpoll is set
  u64 kpoll_deadline;
  struct wait wait;
  // Parked in task_futex_wait(); the waiter lives on this task's stack.
  struct futex_waiter *futex;
  // timer_get_ns() units; read only while futex is set.
  u64 futex_deadline;

  // apic_global_tick, not timer_get_us(): the scheduler subtracts these
  // across cores, which rdtsc() cannot be trusted for.
  u64 last_used_tick;
  u64 sleep_until;

  // Readiness edges since this task last ran, added to its scheduling
  // score. Incremented cross-core, so every access goes through atomic.h.
  u32 wake_hints;

  // Parked in waitod until process->child_gen moves past child_gen_seen.
  bool wait_for_child;
  u32 child_gen_seen;
  struct object *wait_child;

  // Under task_list_lock. Set as the task leaves for good; it is freed
  // once it is also off-core.
  bool is_dead;
  // Off-core and dead, waiting for task_free_retired(); under task_list_lock.
  struct task *retired_next;

  // No lock: other cores only atomically OR into signal_pending, and the
  // rest are written only by this task.
  u32 signal_pending;
  u32 signal_blocked;

  // References GET_OD took in this syscall, dropped as it returns.
  struct object *held[TASK_HELD_MAX];
  u32 held_count;

  struct task *next;
};

// switch_to_task() reads tcb.rsp and tcb.cr3 at these offsets from a task.
_Static_assert(0 == offsetof(struct task, tcb), "tcb must start struct task");
_Static_assert(0 == offsetof(struct tcb, rsp), "switch_to_task reads rsp at 0");
_Static_assert(8 == offsetof(struct tcb, cr3), "switch_to_task reads cr3 at 8");

// Valid until the syscall returns, even if a sibling closes `od`.
WARN_UNUSED err_t task_od_get(int od, struct object **out);
// Drops what task_od_get() held for this syscall.
void task_od_put_held(void);
// The object at `od` with a reference the caller drops, or NULL.
struct object *task_od_take(int od);
// Empties slot `od` if it still holds `obj`, dropping the table's reference.
void task_od_uninstall(int od, struct object *obj);

#define GET_OD(a, b) TRY(task_od_get((a), (b)))

bool task_init(void);

// fn(arg) runs in kernel context, cloned from the caller as by fork(), and
// must not return.
WARN_UNUSED err_t task_spawn_kernel(struct object *alloc, void (*fn)(void *),
                                    void *arg, u64 *pid);

struct syscall_arguments;
// `alloc_od` pays for the child. A non-NULL out_child_od gets a process
// handle charged to `handle_alloc_od`, since the handle outlives the child.
WARN_UNUSED err_t task_fork(struct syscall_arguments *regs, int alloc_od,
                            int handle_alloc_od, struct ubuf pid,
                            struct ubuf_optional out_child_od);

// Only marks the signal; the target acts on it on its way back to ring 3.
WARN_UNUSED err_t task_signal_send(int od, u64 signo);
WARN_UNUSED err_t task_signal_dispatch(u64 address);
WARN_UNUSED err_t task_sigaction(u64 signo, bool enable);

// Enters at most one deliverable signal's handler by rewriting regs/result.
void task_take_signal(struct syscall_arguments *regs, u64 *result);

// Same, for an interrupt that arrived in ring 3.
void task_take_signal_interrupt(struct cpu_status *r);

// For a fault: delivers now, outside the pending set. False means the caller
// must terminate the task.
WARN_UNUSED bool task_deliver_fault(struct cpu_status *r, u64 signo, u64 extra);

// Fills `r` with the state the sigframe at `frame` saved, for
// interrupt_return_to_user(). Does not return if the frame is unusable.
void task_signal_return(struct cpu_status *r, u64 frame);

// Call only while this task holds none of its own locks. Does not return if
// a kill was requested.
void task_take_kill_request(void);
bool task_kill_pending(void);
// A wait about to park on this should return ERROR_RESTART instead. A
// process-directed signal becomes this thread's, so no sibling leaves for it.
bool task_signal_claim(void);
bool signal_deliverable(const struct task *task);
void task_legacy_switch(void);
void task_debug_dump_cores(void);
struct task *get_task_head(void);
// `addr` must already be range-checked. Consumes args, envs and mounts
// (which may be NULL) exactly once, whether or not the exec succeeds.
WARN_UNUSED err_t task_exec_mem(const void *addr, size_t length,
                                struct sv *args, u32 num_of_args,
                                struct sv *envs, u32 num_of_envs, void *mounts,
                                u64 mounts_length, struct object *alloc);
// `alloc` pays if the od table has to grow.
WARN_UNUSED err_t task_od_install(struct object *alloc, struct object *obj,
                                  int *out);
WARN_UNUSED err_t task_od_install_offset(struct object *alloc,
                                         struct object *obj, int offset,
                                         int *out);
// Consumes the caller's reference to `obj` whatever it returns, and leaves
// nothing installed on failure.
WARN_UNUSED err_t task_od_publish(struct object *alloc, struct object *obj,
                                  struct ubuf out);
WARN_UNUSED err_t task_od_publish_offset(struct object *alloc,
                                         struct object *obj, int offset,
                                         struct ubuf out);
WARN_UNUSED err_t task_od_close(int od);
// `keep` is `count` ints.
WARN_UNUSED err_t task_od_close_all_except(struct ubuf keep, u64 count);
// A mapping that was made stays made if `out` cannot be written.
WARN_UNUSED err_t task_mmap(void *addr, size_t length, int prot, int flags,
                            int od, off_t offset, struct ubuf out,
                            int alloc_od);
WARN_UNUSED err_t task_munmap(void *addr, size_t length);
// Every page of the range must be in some mapping; nothing changes if not.
WARN_UNUSED err_t task_mprotect(void *addr, size_t length, int prot);
WARN_UNUSED err_t task_mmap_from(struct object *alloc, void *addr,
                                 size_t length, int prot, int flags, int od,
                                 off_t offset, struct ubuf out);
void task_delete_maps(struct process *p);
// `keep` is `count` addresses.
WARN_UNUSED err_t task_munmap_all_except(struct ubuf keep, u64 count);
WARN_UNUSED err_t task_set_name(struct sv name, struct object *alloc);
// Copies p's name into `buffer`, PROCESS_NAME_MAX bytes, and returns it
// there: task_set_name() frees the old name as it swaps in the new.
struct sv process_name_copy(struct process *p, char *buffer);
WARN_UNUSED bool task_clone_mapping_order(struct process *p,
                                          const struct process *parent,
                                          struct object *alloc);
WARN_UNUSED err_t task_copy_mappings(struct process *p, struct object *alloc);
WARN_UNUSED bool task_fork_mapped_pages(struct process *p,
                                        struct object *alloc);
void task_free_mapping_copies(struct process *p, struct process *parent);
WARN_UNUSED err_t task_charge_child_mappings(struct process *p,
                                             struct object *alloc);
void task_credit_child_mappings(struct process *p, u32 upto);
// Frees tasks that died and have since left their core.
void task_free_retired(void);
WARN_UNUSED err_t task_od_dup2(struct object *alloc, int old_od, int new_od);
WARN_UNUSED err_t task_od_dup(struct object *alloc, int od, int offset,
                              struct ubuf out_od);
// `alloc_od` is an allocator, or a channel endpoint meaning its funder.
WARN_UNUSED err_t task_channel(int alloc_od, struct ubuf out_reader,
                               struct ubuf out_writer);

WARN_UNUSED err_t task_serial_console(int *out_od);
// `timeout` is in-out on both, in ns; `ods` holds `od_count` or
// `od_capacity` ints.
WARN_UNUSED err_t task_ipc_send(int od, struct ubuf buffer, struct ubuf ods,
                                u64 od_count, struct ubuf out, u64 *timeout);
// task_ipc_send() with a new channel's writer ahead of `ods`, so
// `od_count` is below IPC_MAX_ODS.
WARN_UNUSED err_t task_ipc_call(int od, struct ubuf buffer, struct ubuf ods,
                                u64 od_count, struct ubuf out_reply,
                                u64 *timeout, int alloc_od);
// `alloc_od` is read only when od_capacity is not 0.
WARN_UNUSED err_t task_ipc_recv(int od, struct ubuf buffer, struct ubuf out_len,
                                struct ubuf ods, u64 od_capacity,
                                struct ubuf out_od_count, u64 *timeout,
                                int alloc_od);
void task_set_wait(struct object *obj, int flag, u64 deadline);
struct task *get_current_task(void);

// Lockless, so object_notify_listeners() gains no lock-ordering constraint.
void task_add_wake_hint(struct task *t);
void task_new_core_init(void);
// Exits the whole process: every thread, with this code unless an earlier
// exit or kill already chose one.
__attribute__((noreturn)) void task_exit(u8 exit_code);
// Exits the calling thread, with `code` for a waitod on its handle; the last
// one out exits the process, with 0 if nothing chose a code.
__attribute__((noreturn)) void task_thread_exit(u8 code);
struct thread_start;
// `start` is a kernel copy.
WARN_UNUSED err_t task_thread_create(const struct thread_start *start,
                                     int alloc_od, int handle_alloc_od,
                                     struct ubuf out_od, struct ubuf out_tid);
// Each call adds an od for the same object.
WARN_UNUSED err_t task_thread_self(int alloc_od, struct ubuf out_od,
                                   struct ubuf out_tid);
// Asks every thread of `p` to exit. False if it already was.
bool process_request_exit(struct process *p, u8 exit_code);
// od -1 means any child. `nohang` returns ERROR_WAITOD_WOULD_BLOCK instead of
// parking, for a server that cannot block mid-dispatch.
WARN_UNUSED err_t task_waitod(int od, struct ubuf_optional exit_code,
                              struct ubuf_optional pid, bool nohang);
WARN_UNUSED err_t task_ipc_getfl(int od, struct ubuf out);
WARN_UNUSED err_t task_ipc_control(int od, int cmd, int arg);
// `ns` is TIMEOUT_IPC_FOREVER for none.
WARN_UNUSED err_t task_ipc_set_timeout(int od, u64 ns);
// What is left to sleep, 0 for a sleep that finished.
u64 task_sleep(u64 ns);
WARN_UNUSED err_t task_irq_ack(int od);
WARN_UNUSED err_t task_shm_create(u64 length, int alloc_od, struct ubuf out_od);
WARN_UNUSED err_t task_set_fsbase(u64 base);

// A futex is private to its process and keyed on `address`; `word` is the
// u32 there. Waiting returns ERROR_SUCCESS at once if the word differs from
// `expected`, so a caller always rechecks. `timeout_ns` is left holding what
// remains of it.
WARN_UNUSED err_t task_futex_wait(u64 address, struct ubuf word, u32 expected,
                                  u64 *timeout_ns);
WARN_UNUSED err_t task_futex_wake(u64 address, u64 count, u64 *out_woken);
// For is_halted(): parked on a futex that has not been woken or timed out.
bool futex_halted(const struct task *t, u64 now);

// Takes mappings_lock unless this task already holds it; true if it took it.
bool task_mappings_lock_for_fault(struct process *p);
// What a lazy fault at `address` is charged to, with a reference the caller
// drops, or NULL to refuse it: no mapping covers it, or it lacks PROT_WRITE.
// Under mappings_lock, held until the fill is done, so no mprotect can
// change the mapping in between.
struct object *task_alloc_for_fault(struct process *p, void *address);
void task_mappings_lock(struct process *p);
void task_mappings_unlock(struct process *p);
// One PT_LOAD segment, over a region elf_load_memory() has reserved.
WARN_UNUSED err_t task_add_image_mapping(void *address, size_t length,
                                         struct object *alloc);
// `alloc_od` pays for the kpoll's watch lists and listeners.
WARN_UNUSED err_t task_kpoll_create(int alloc_od, struct ubuf out_od);
// `events` holds `nevents` struct kevent.
WARN_UNUSED err_t task_kpoll(int od, struct ubuf events, size_t nevents,
                             struct ubuf_optional nchanges, u64 timeout_ns);
// Call wherever a task becomes runnable, so it runs before the next tick.
void task_poke_idle_core(void);
// Wakes another core only if one is idle.
bool task_poke_an_idle_core(void);

WARN_UNUSED err_t task_od_can_adjtime(int od);

#define TASK_WAKE_ANY (-1)
#define TASK_WAKE_NONE (-2)
#define TASK_WAKE_ALL (-3)
// Call after the store that ended t's wait, with a lock held that keeps t
// alive; pass the result to task_wake() once that lock is dropped.
int task_wake_target(struct task *t);
void task_wake(int target);

WARN_UNUSED err_t task_io_port_read(int od, struct ubuf out_value);
WARN_UNUSED err_t task_io_port_write(int od, u64 value);
WARN_UNUSED err_t task_io_port_read_at(int od, u16 off, u8 width,
                                       struct ubuf out_value);
WARN_UNUSED err_t task_io_port_write_at(int od, u16 off, u8 width, u64 value);
WARN_UNUSED err_t task_framebuffer_get_info(int od, struct ubuf out_width,
                                            struct ubuf out_height,
                                            struct ubuf out_bpp,
                                            struct ubuf out_pitch);
WARN_UNUSED err_t internal_task_signal_send(struct process *p, u64 signo);
// Marks `signo` pending on the anchor's thread, if it lives, and wakes it if
// the signal is deliverable.
void task_anchor_signal(struct task_anchor *anchor, u64 signo);
// Wakes every thread of `p` a pending signal is deliverable to.
void process_signal_wake(struct process *p);
u64 task_count(void);
// Held even once it has exited, so a handle names it until it is reaped.
WARN_UNUSED err_t process_descendant_hold(struct process *root, u64 pid,
                                          struct process **out);
struct usage_process;
// Fills the first `room` records with `root`'s descendants and counts them
// all. ERROR_NOT_A_PROCESS once `root` is reaped.
WARN_UNUSED err_t process_descendants_record(struct process *root,
                                             struct usage_process *records,
                                             u64 room, u64 *total);
// Adds a directory_pins to `root`'s descendant `pid`, for the caller to drop.
// ERROR_NOT_A_PROCESS once `root` is reaped.
WARN_UNUSED err_t process_descendant_pin(struct process *root, u64 pid,
                                         struct process **out);
WARN_UNUSED err_t process_signal_send(struct process *target, u64 signo);
#endif // TASK_H
