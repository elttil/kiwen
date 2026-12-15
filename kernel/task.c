// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <arch/amd64/apic.h>
#include <arch/amd64/fpu.h>
#include <arch/amd64/gdt.h>
#include <arch/amd64/idt.h>
#include <arch/amd64/msr.h>
#include <arch/amd64/signal.h>
#include <arch/amd64/smp.h>
#include <arch/amd64/task_switch.h>
#include <arch/amd64/tlb.h>
#include <atomic.h>
#include <channel.h>
#include <dma.h>
#include <drivers/framebuffer.h>
#include <drivers/serial.h>
#include <elf.h>
#include <error.h>
#include <fcntl.h>
#include <group.h>
#include <io_port.h>
#include <irq.h>
#include <kheap.h>
#include <kmalloc.h>
#include <log.h>
#include <object.h>
#include <panic.h>
#include <pci.h>
#include <shm.h>
#include <signal.h>
#include <stddef.h>
#include <sys/ipc_control.h>
#include <sys/mman.h>
#include <sys/thread.h>
#include <sys/usage.h>
#include <syscall.h>
#include <syscalls.h>
#include <task.h>
#include <ticket_lock.h>
#include <timer.h>
#include <usage.h>

#include <kprintf.h>

DEFINE_LIST_FUNCTIONS(list_object, struct object *)
DEFINE_LIST_FUNCTIONS(list_memory, struct memory_mapping *)

static ticket_lock_t task_list_lock;
static struct task *task_head = NULL;
static struct process *process_head = NULL;
static struct process *pid1_process = NULL;
static u64 active_pid = 0;
// Dead and off-core, linked by retired_next; under task_list_lock.
static struct task *retired_head = NULL;

// Microseconds of wait credit per wake hint, capped so hints cannot outrank
// a genuinely starved task.
#define WAKE_HINT_WEIGHT_US 2000
#define WAKE_HINT_MAX_CREDIT_US 20000

void task_add_wake_hint(struct task *t) {
  atomic_fetch_add_u32(&t->wake_hints, 1);
}

static struct task_anchor *task_anchor_new(struct object *alloc,
                                           struct task *task) {
  struct task_anchor *anchor = kmalloc_from(alloc, sizeof(*anchor));
  if (!anchor) {
    return NULL;
  }
  lock_init(&anchor->lock);
  anchor->references = 1;
  anchor->task = task;
  return anchor;
}

struct task_anchor *task_anchor_hold(struct task *task) {
  atomic_fetch_add_u32(&task->anchor->references, 1);
  return task->anchor;
}

void task_anchor_release(struct task_anchor *anchor) {
  if (1 == atomic_fetch_sub_u32(&anchor->references, 1)) {
    kfree(anchor);
  }
}

void process_hold(struct process *p) {
  atomic_fetch_add_u32(&p->references, 1);
}

void process_release(struct process *p) {
  if (1 != atomic_fetch_sub_u32(&p->references, 1)) {
    return;
  }
  kfree(sv_buffer(p->program_name));
  kfree(p);
}

bool process_is_descendant(struct process *p, struct process *root) {
  for (; p; p = p->parent) {
    if (p == root) {
      return true;
    }
  }
  return false;
}

void task_switch(struct task *task);
WARN_UNUSED static struct task *task_next(struct task *task);

// Atomic: APs poll this until the BSP's task_init() sets it, and a plain
// read inlined under LTO is loaded once and spun on forever.
struct task *get_task_head(void) {
  return __atomic_load_n(&task_head, __ATOMIC_ACQUIRE);
}

static void set_current_task(struct task *task) {
  __asm__ volatile("movq %0, %%gs:%c1"
                   :
                   : "r"(task),
                     "i"(offsetof(struct kernel_thread, current_task))
                   : "memory");
}

struct task *get_current_task(void) {
  struct task *task;
  __asm__ volatile("movq %%gs:%c1, %0"
                   : "=r"(task)
                   : "i"(offsetof(struct kernel_thread, current_task)));
  return task;
}

u64 set_kernel_stack(void *stack);

// Every resume path calls this: task_switch()'s tail and task_first_run().
static void task_release_predecessor(void) {
  struct task *me = get_current_task();
  struct task *prev = me->switch_predecessor;
  // Only a dying task sets its own is_dead, before switching away on this
  // core; a live predecessor's fields belong to this core until in_use drops.
  if (prev && !prev->is_dead) {
    sa_assert_check(prev->in_use);
    me->switch_predecessor = NULL;
    bool queued_runnable = prev->left_runnable;
    prev->left_runnable = false;
    __atomic_store_n(&prev->in_use, false, __ATOMIC_RELEASE);
    tlb_quiesce();
    if (queued_runnable) {
      // Pairs with the fence after a scan marks its core idle
      atomic_fence();
      task_poke_idle_core();
    }
    return;
  }

  ticket_lock_acquire(&task_list_lock);
  struct process *reaper = NULL;
  bool queued_runnable = false;
  if (prev) {
    sa_assert_check(prev->in_use);
    prev->in_use = false;
    queued_runnable = prev->left_runnable;
    prev->left_runnable = false;
    me->switch_predecessor = NULL;
    // A dead task retires here, as in_use goes false, and its process
    // becomes reapable with its last one.
    prev->retired_next = retired_head;
    retired_head = prev;
    struct process *p = prev->process;
    if (1 == atomic_fetch_sub_u32(&p->unretired, 1) && p->parent) {
      reaper = p->parent;
      atomic_fetch_add_u32(&reaper->child_gen, 1);
      // Nothing else keeps the parent alive once the lock is dropped: its
      // last thread can exit and its own parent reap it.
      process_hold(reaper);
    }
  }
  ticket_lock_release(&task_list_lock);
  if (reaper) {
    UNUSED(internal_task_signal_send(reaper, SIGCHLD));
    process_release(reaper);
  }
  tlb_quiesce();
  if (reaper || queued_runnable) {
    task_poke_idle_core();
  }
}

// Caller holds task_list_lock and calls task_switch(task) right after
// releasing it; switch_to_task() must never run with that lock held.
static void task_claim(struct task *task) {
  task->in_use = true;
  // On the incoming task, cleared once it resumes; NULL on a first switch.
  task->switch_predecessor = get_current_task();
  task->core = core_id_get();
  task->last_used_tick = apic_global_tick;
}

void task_debug_dump_cores(void) {
  for (int i = 0; i < MAX_CORES; i++) {
    struct task *t = kernel_threads[i].current_task;
    if (t) {
      kprintf("core%d current_task tid=%lu in_use=%d\n", i, t->tid, t->in_use);
    }
  }
}

bool task_init(void) {
  fpu_init();
  ticket_lock_init(&task_list_lock);

  ticket_lock_acquire(&task_list_lock);
  struct process *p = kmalloc_from(&kernel_allocator, sizeof(*p));
  task_head = kmalloc_from(&kernel_allocator, sizeof(*task_head));
  if (!p || !task_head) {
    kfree(p);
    kfree(task_head);
    task_head = NULL;
    ticket_lock_release(&task_list_lock);
    return false;
  }
  if (!sv_clone_from(&kernel_allocator, C_TO_SV("KERNEL"), &p->program_name)) {
    kfree(p);
    kfree(task_head);
    task_head = NULL;
    ticket_lock_release(&task_list_lock);
    return false;
  }
  task_head->anchor = task_anchor_new(&kernel_allocator, task_head);
  if (!task_head->anchor) {
    kfree(p->program_name.s);
    kfree(p);
    kfree(task_head);
    task_head = NULL;
    ticket_lock_release(&task_list_lock);
    return false;
  }

  p->pid = active_pid;
  p->references = 2;
  p->signal_pending = 0;
  p->signal_handled = 0;
  p->signal_dispatch = 0;
  p->threads = task_head;
  p->unretired = 1;
  p->child_gen = 0;
  lock_init(&p->child_list_lock);
  p->children = NULL;
  p->sibling.process = p;
  p->sibling.next = NULL;
  lock_init(&p->death_lock);
  p->live_threads = 1;
  p->exiting = false;
  p->is_dead = false;
  p->exit_code = 0;
  p->parent = NULL;
  p->reaped = false;
  p->group = NULL;
  p->group_next = NULL;
  p->group_prev = NULL;
  p->group_sealed = false;
  p->cpu_us = 0;
  p->reaped_cpu_us = 0;
  p->directory_pins = 0;
  p->next = NULL;
  lock_init(&p->ods_lock);
  lock_init(&p->mappings_lock);
  p->mappings_holder = NULL;
  p->ever_multithreaded = false;
  list_object_init(&p->ods);
  list_memory_init(&p->mappings);
  p->mapping_order = NULL;
  p->mapping_order_length = 0;
  p->mapping_order_capacity = 0;
  p->directory = mmu_get_active_directory();
  process_head = p;

  fpu_state_reset(task_head->fpu_state);

  task_head->tid = active_pid;
  task_head->process = p;
  task_head->thread_next = NULL;
  task_head->thread_obj = NULL;
  task_head->in_use = true;
  task_head->core = core_id_get();
  task_head->left_runnable = false;
  task_head->switch_predecessor = NULL;
  task_head->next = NULL;
  task_head->active_kpoll = NULL;
  task_head->is_dead = false;
  task_head->retired_next = NULL;
  task_head->signal_pending = 0;
  task_head->signal_blocked = 0;
  task_head->wait_for_child = false;
  task_head->child_gen_seen = 0;
  task_head->wait_child = NULL;
  task_head->futex = NULL;
  memset(&task_head->wait, 0, sizeof(task_head->wait));
  task_head->sleep_until = 0;
  task_head->wake_hints = 0;
  task_head->held_count = 0;
  task_head->last_used_tick = apic_global_tick;
  active_pid++;

  task_head->entry_fn = NULL;
  task_head->entry_arg = NULL;
  // The BSP's boot stack: NULL tells a reaper there is nothing to free.
  task_head->kernel_stack = NULL;
  task_head->tcb.rsp0 = mmu_bsp_boot_stack_top();
  task_head->fsbase = 0;

  ticket_lock_release(&task_list_lock);

  set_current_task(task_head);

  return true;
}

WARN_UNUSED err_t task_od_dup2(struct object *alloc, int old_od, int new_od) {
  // Before the task_od_close(new_od) below, so a refused dup2 does not
  // close the caller's od on its way out.
  if (new_od < 0 || new_od >= TASK_OD_LIMIT) {
    return ERROR_INVALID_OD;
  }

  struct process *p = get_current_task()->process;

  // One critical section, so no sibling can claim new_od in between.
  lock_acquire(&p->ods_lock);
  struct object *obj = NULL;
  if (!list_object_get(&p->ods, (u32)old_od, &obj)) {
    goto err_invalid_od;
  }
  if (!obj) {
    goto err_invalid_od;
  }
  if (old_od == new_od) {
    lock_release(&p->ods_lock);
    return ERROR_SUCCESS;
  }
  struct object *prior = NULL;
  UNUSED(list_object_get(&p->ods, (u32)new_od, &prior));
  if (!list_object_set(&p->ods, alloc, (u32)new_od, obj)) {
    lock_release(&p->ods_lock);
    return ERROR_NO_MEMORY;
  }
  // Atomic: other tasks may hold the same object.
  atomic_fetch_add_u32(&obj->references, 1);
  lock_release(&p->ods_lock);

  if (prior) {
    // Listeners first, while this reference keeps the object alive.
    kpoll_close_listeners_for_od(p, new_od, prior);
    object_release(prior);
  }
  return ERROR_SUCCESS;
err_invalid_od:
  lock_release(&p->ods_lock);
  return ERROR_INVALID_OD;
}

WARN_UNUSED err_t task_od_dup(struct object *alloc, int od, int offset,
                              struct ubuf out_od) {
  if (offset < 0 || offset >= TASK_OD_LIMIT) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct object *obj;
  GET_OD(od, &obj);
  atomic_fetch_add_u32(&obj->references, 1);
  return task_od_publish_offset(alloc, obj, offset, out_od);
}

WARN_UNUSED err_t task_od_can_adjtime(int od) {
  struct object *obj;
  GET_OD(od, &obj);
  if (OBJECT_TYPE_ADJTIME != obj->type) {
    return ERROR_OD_HAS_NO_ADJTIME;
  }
  return ERROR_SUCCESS;
}

// `deadline` is absolute timer_get_ns(), or TIMEOUT_IPC_FOREVER. It must be
// the caller's own resolved deadline, not a re-derived one.
void task_set_wait(struct object *obj, int flag, u64 deadline) {
  struct task *task = get_current_task();
  task->wait.obj = obj;
  task->wait.flag = flag;
  task->wait.has_timeout = (TIMEOUT_IPC_FOREVER != deadline);
  task->wait.timeout = deadline;
  // Before the scheduler reads obj's ready flags: a rise that finds no
  // waiter wakes no core, so this order is what keeps the wakeup.
  object_add_waiter(obj, task);
  task_legacy_switch();
  object_remove_waiter(obj, task);
  // is_halted() clears this only when it sees the wait satisfied, and the
  // caller may release `obj` the moment this returns.
  task->wait.obj = NULL;
}

WARN_UNUSED err_t task_irq_ack(int od) {
  struct object *obj;
  GET_OD(od, &obj);
  return irq_ack(obj);
}

WARN_UNUSED err_t task_shm_create(u64 length, int alloc_od,
                                  struct ubuf out_od) {
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));

  struct object *obj;
  TRY(shm_object_create(length, alloc, &obj));
  return task_od_publish(alloc, obj, out_od);
}

WARN_UNUSED err_t task_set_fsbase(u64 base) {
  // WRMSR of a non-canonical base is a #GP in ring 0.
  if (!mmu_is_user_range((void *)base, 1)) {
    return ERROR_INVALID_ARGUMENT;
  }
  get_current_task()->fsbase = base;
  msr_set(MSR_FS_BASE, base);
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t task_kpoll_create(int alloc_od, struct ubuf out_od) {
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));

  struct object *obj = object_allocate(alloc, OBJECT_TYPE_KPOLL);
  if (!obj) {
    return ERROR_NO_MEMORY;
  }
  kpoll_init(obj, alloc);
  return task_od_publish(alloc, obj, out_od);
}

// Holding the od is the whole capability; the object bounds the ports.
WARN_UNUSED err_t task_io_port_read(int od, struct ubuf out_value) {
  struct object *obj;
  GET_OD(od, &obj);
  u64 value;
  TRY(io_port_read(obj, &value));
  return UBUF_PUT(out_value, value);
}

WARN_UNUSED err_t task_io_port_write(int od, u64 value) {
  struct object *obj;
  GET_OD(od, &obj);
  return io_port_write(obj, value);
}

WARN_UNUSED err_t task_io_port_read_at(int od, u16 off, u8 width,
                                       struct ubuf out_value) {
  struct object *obj;
  GET_OD(od, &obj);
  u64 value;
  TRY(io_port_read_at(obj, off, width, &value));
  return UBUF_PUT(out_value, value);
}

WARN_UNUSED err_t task_io_port_write_at(int od, u16 off, u8 width, u64 value) {
  struct object *obj;
  GET_OD(od, &obj);
  return io_port_write_at(obj, off, width, value);
}

WARN_UNUSED err_t task_framebuffer_get_info(int od, struct ubuf out_width,
                                            struct ubuf out_height,
                                            struct ubuf out_bpp,
                                            struct ubuf out_pitch) {
  struct object *obj;
  GET_OD(od, &obj);
  u32 width, height, pitch;
  u8 bpp;
  TRY(framebuffer_capability_get_info(obj, &width, &height, &bpp, &pitch));
  TRY(UBUF_PUT(out_width, width));
  TRY(UBUF_PUT(out_height, height));
  TRY(UBUF_PUT(out_bpp, bpp));
  return UBUF_PUT(out_pitch, pitch);
}

WARN_UNUSED err_t task_channel(int alloc_od, struct ubuf out_reader,
                               struct ubuf out_writer) {
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));

  struct object *reader, *writer;
  TRY(channel_object_create(alloc, &reader, &writer));

  int reader_od, writer_od;
  err_t e;
  if (ERROR_SUCCESS != (e = task_od_install(alloc, reader, &reader_od))) {
    object_release(reader);
    object_release(writer);
    return e;
  }
  if (ERROR_SUCCESS != (e = task_od_install(alloc, writer, &writer_od))) {
    // Out of the od table first, or the slot names freed memory.
    task_od_uninstall(reader_od, reader);
    object_release(writer);
    return e;
  }
  if (ERROR_SUCCESS != (e = UBUF_PUT(out_reader, reader_od))) {
    goto err_channel_put;
  }
  if (ERROR_SUCCESS != (e = UBUF_PUT(out_writer, writer_od))) {
    goto err_channel_put;
  }
  return ERROR_SUCCESS;
err_channel_put:
  task_od_uninstall(reader_od, reader);
  task_od_uninstall(writer_od, writer);
  return e;
}

WARN_UNUSED err_t task_serial_console(int *out_od) {
  struct object *obj;
  TRY(serial_object_create(&obj));

  err_t e;
  if (ERROR_SUCCESS != (e = task_od_install(&kernel_allocator, obj, out_od))) {
    object_release(obj);
    return e;
  }
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t task_ipc_send(int od, struct ubuf buffer, struct ubuf ods,
                                u64 od_count, struct ubuf out, u64 *timeout) {
  struct object *obj;
  GET_OD(od, &obj);

  if (od_count > IPC_MAX_ODS) {
    return ERROR_IPC_MESSAGE_TOO_LARGE;
  }
  int numbers[IPC_MAX_ODS];
  TRY(copyin(numbers, ods, od_count * sizeof(int)));
  struct object *objects[IPC_MAX_ODS];
  for (u64 i = 0; i < od_count; i++) {
    GET_OD(numbers[i], &objects[i]);
  }
  size_t rc = 0;
  err_t err =
      object_ipc_send(obj, buffer, objects, (u32)od_count, &rc, timeout);
  u64 sent = rc;
  TRY(UBUF_PUT(out, sent));
  return err;
}

WARN_UNUSED err_t task_ipc_call(int od, struct ubuf buffer, struct ubuf ods,
                                u64 od_count, struct ubuf out_reply,
                                u64 *timeout, int alloc_od) {
  struct object *obj;
  GET_OD(od, &obj);

  int numbers[IPC_MAX_ODS];
  TRY(copyin(numbers, ods, od_count * sizeof(int)));
  struct object *objects[IPC_MAX_ODS];
  for (u64 i = 0; i < od_count; i++) {
    GET_OD(numbers[i], &objects[i + 1]);
  }
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));

  struct object *reader;
  TRY(channel_object_create(alloc, &reader, &objects[0]));
  int reader_od;
  err_t e;
  if (ERROR_SUCCESS != (e = task_od_install(alloc, reader, &reader_od))) {
    object_release(reader);
    object_release(objects[0]);
    return e;
  }
  size_t rc;
  e = object_ipc_send(obj, buffer, objects, (u32)od_count + 1, &rc, timeout);
  object_release(objects[0]);
  if (ERROR_SUCCESS != e) {
    goto err_call;
  }
  if (ERROR_SUCCESS != (e = UBUF_PUT(out_reply, reader_od))) {
    goto err_call;
  }
  return ERROR_SUCCESS;
err_call:
  task_od_uninstall(reader_od, reader);
  return e;
}

WARN_UNUSED err_t task_ipc_recv(int od, struct ubuf buffer, struct ubuf out_len,
                                struct ubuf ods, u64 od_capacity,
                                struct ubuf out_od_count, u64 *timeout,
                                int alloc_od) {
  struct process *p = get_current_task()->process;

  struct object *obj;
  GET_OD(od, &obj);

  u32 capacity = (od_capacity < IPC_MAX_ODS) ? (u32)od_capacity : IPC_MAX_ODS;
  struct object *alloc = NULL;
  // Before the recv: once the message is consumed, an od that cannot be
  // installed has nowhere to go.
  if (0 < capacity) {
    TRY(task_alloc_resolve(alloc_od, &alloc));
    lock_acquire(&p->ods_lock);
    // An add fills the lowest hole first, so this is the furthest it reaches.
    u32 needed = list_object_num_entries(&p->ods) + capacity;
    u32 reach = (needed > p->ods.length) ? needed : p->ods.length;
    if (needed > TASK_OD_LIMIT) {
      lock_release(&p->ods_lock);
      return ERROR_NO_MEMORY;
    }
    if (!list_object_reserve(&p->ods, alloc, reach)) {
      lock_release(&p->ods_lock);
      return ERROR_NO_MEMORY;
    }
    lock_release(&p->ods_lock);
  }
  size_t rc;
  struct object *objects[IPC_MAX_ODS];
  u32 count;
  err_t err =
      object_ipc_recv(obj, buffer, &rc, objects, capacity, &count, timeout);
  if (ERROR_SUCCESS != err) {
    return err;
  }

  u32 installed = (count < capacity) ? count : capacity;
  int numbers[IPC_MAX_ODS];
  lock_acquire(&p->ods_lock);
  for (u32 i = 0; i < installed; i++) {
    u32 index;
    // Only a sibling can have used up the reservation; the od is lost.
    if (!list_object_add(&p->ods, alloc, objects[i], &index)) {
      numbers[i] = -1;
      lock_release(&p->ods_lock);
      object_release(objects[i]);
      lock_acquire(&p->ods_lock);
      continue;
    }
    numbers[i] = (int)index;
  }
  lock_release(&p->ods_lock);
  u64 length = rc;
  u64 total = count;
  if (ERROR_SUCCESS != (err = copyout(ods, numbers, installed * sizeof(int)))) {
    goto err_recv_put;
  }
  if (ERROR_SUCCESS != (err = UBUF_PUT(out_len, length))) {
    goto err_recv_put;
  }
  if (ERROR_SUCCESS != (err = UBUF_PUT(out_od_count, total))) {
    goto err_recv_put;
  }
  return ERROR_SUCCESS;
err_recv_put:
  // Nothing the caller cannot name may stay installed.
  for (u32 i = 0; i < installed; i++) {
    if (numbers[i] >= 0) {
      task_od_uninstall(numbers[i], objects[i]);
    }
  }
  return err;
}

// The handle stays valid while this waits: GET_OD holds it if the process
// is multithreaded, and otherwise nothing else can close it.
static WARN_UNUSED err_t task_join(struct object *obj,
                                   struct ubuf_optional exit_code,
                                   struct ubuf_optional tid, bool nohang) {
  while (!__atomic_load_n(&obj->ready.is_closed, __ATOMIC_ACQUIRE)) {
    if (nohang) {
      return ERROR_WAITOD_WOULD_BLOCK;
    }
    if (task_kill_pending()) {
      return ERROR_RESTART;
    }
    if (task_signal_claim()) {
      return ERROR_RESTART;
    }
    task_set_wait(obj, TASK_WAIT_READ, TIMEOUT_IPC_FOREVER);
  }
  u8 code = obj->as.thread.exit_code;
  pid_t id = (pid_t)obj->as.thread.tid;
  TRY(UBUF_PUT_OPTIONAL(exit_code, code));
  return UBUF_PUT_OPTIONAL(tid, id);
}

// *matched says whether any child `obj` names, dead or not, was found.
static struct process *get_dead_child(struct process *p, struct object *obj,
                                      bool *matched) {
  lock_acquire(&p->child_list_lock);

  *matched = false;
  struct child_list **prev_next = &p->children;
  struct child_list *entry = p->children;
  for (; entry; prev_next = &entry->next, entry = entry->next) {
    struct process *c = entry->process;
    if (obj && obj->as.process.process != c) {
      continue;
    }
    *matched = true;
    lock_acquire(&c->death_lock);
    // unretired too: is_dead is set before the dying cores have switched
    // off c's stacks and directory.
    if (!c->is_dead || 0 != atomic_load_u32(&c->unretired)) {
      lock_release(&c->death_lock);
      continue;
    }
    lock_release(&c->death_lock);

    *prev_next = entry->next;
    lock_release(&p->child_list_lock);
    return c;
  }

  lock_release(&p->child_list_lock);
  return NULL;
}

static bool handle_reaped(const struct object *obj) {
  return obj &&
         __atomic_load_n(&obj->as.process.process->reaped, __ATOMIC_ACQUIRE);
}

// A child of ours that another thread took off the list but has not marked
// reaped yet is still answered as reaped.
static err_t no_matching_child(struct process *p, struct object *obj) {
  if (!obj) {
    return ERROR_NO_CHILD;
  }
  struct process *c = obj->as.process.process;
  lock_acquire(&c->death_lock);
  bool ours = c->parent == p;
  lock_release(&c->death_lock);
  return ours ? ERROR_NOT_A_PROCESS : ERROR_NO_CHILD;
}

WARN_UNUSED err_t task_waitod(int od, struct ubuf_optional exit_code,
                              struct ubuf_optional pid, bool nohang) {
  struct task *task = get_current_task();
  struct process *p = task->process;

  if (-1 != od) {
    struct object *obj;
    GET_OD(od, &obj);
    if (OBJECT_TYPE_THREAD == obj->type) {
      return task_join(obj, exit_code, pid, nohang);
    }
    if (OBJECT_TYPE_PROCESS != obj->type) {
      return ERROR_NOT_A_PROCESS;
    }
    if (!(obj->as.process.rights & PROCESS_RIGHT_WAIT)) {
      return ERROR_PERMISSION_DENIED;
    }
    task->wait_child = obj;
  } else {
    task->wait_child = NULL;
  }

  struct process *child;
  bool matched;
  if (nohang) {
    if (handle_reaped(task->wait_child)) {
      return ERROR_NOT_A_PROCESS;
    }
    child = get_dead_child(p, task->wait_child, &matched);
    if (!child) {
      return matched ? ERROR_WAITOD_WOULD_BLOCK
                     : no_matching_child(p, task->wait_child);
    }
  } else {
    for (;;) {
      // Read before the scan, so a child that becomes reapable after it
      // still moves the count is_halted() compares against.
      task->child_gen_seen = atomic_load_u32(&p->child_gen);
      if (handle_reaped(task->wait_child)) {
        return ERROR_NOT_A_PROCESS;
      }
      child = get_dead_child(p, task->wait_child, &matched);
      if (child) {
        break;
      }
      if (!matched) {
        return no_matching_child(p, task->wait_child);
      }
      if (task_kill_pending()) {
        return ERROR_RESTART;
      }
      if (task_signal_claim()) {
        return ERROR_RESTART;
      }
      task->wait_for_child = true;
      task_legacy_switch();
      task->wait_for_child = false;
    }
  }
  u8 code = child->exit_code;
  pid_t child_pid = (pid_t)child->pid;
  usage_reap(p, child);

  ticket_lock_acquire(&task_list_lock);
  struct process **link = &process_head;
  for (; *link && *link != child; link = &(*link)->next) {
  }
  sa_assert_check(*link);
  *link = child->next;
  child->next = NULL;
  __atomic_store_n(&child->reaped, true, __ATOMIC_RELEASE);
  ticket_lock_release(&task_list_lock);
  // A sibling thread parked on this child's handle rechecks `reaped`.
  atomic_fetch_add_u32(&p->child_gen, 1);

  usage_wait_unpinned(child);
  mmu_free_directory(child->directory);
  child->directory = NULL;
  // Its tasks still hold references until task_free_retired() frees them.
  process_release(child);

  // The child is reaped either way.
  TRY(UBUF_PUT_OPTIONAL(exit_code, code));
  return UBUF_PUT_OPTIONAL(pid, child_pid);
}

void task_free_retired(void) {
  if (!__atomic_load_n(&retired_head, __ATOMIC_RELAXED)) {
    return;
  }
  ticket_lock_acquire(&task_list_lock);
  struct task *list = retired_head;
  retired_head = NULL;
  for (struct task *t = list; t; t = t->retired_next) {
    struct task **link = &task_head;
    for (; *link && *link != t; link = &(*link)->next) {
    }
    sa_assert_check(*link);
    *link = t->next;
    t->next = NULL;

    link = &t->process->threads;
    for (; *link && *link != t; link = &(*link)->thread_next) {
    }
    sa_assert_check(*link);
    *link = t->thread_next;
  }
  sa_assert_check(task_head);
  ticket_lock_release(&task_list_lock);

  while (list) {
    struct task *t = list;
    list = t->retired_next;
    if (t->kernel_stack) {
      mmu_free_kernel_guardpage_allocation(t->kernel_stack);
    }
    struct task_anchor *anchor = t->anchor;
    lock_acquire(&anchor->lock);
    anchor->task = NULL;
    lock_release(&anchor->lock);
    task_anchor_release(anchor);
    if (t->thread_obj) {
      object_release(t->thread_obj);
    }
    struct process *p = t->process;
    kfree(t);
    process_release(p);
  }
}

// The task kills itself: only a thread on the address space can tear it
// down.
void task_take_kill_request(void) {
  struct task *task = get_current_task();
  struct process *p = task->process;
  if (!p->exiting) {
    return;
  }
  // task_exit() panics for pid 1.
  if (p == pid1_process) {
    return;
  }
  task_thread_exit(p->exit_code);
}

WARN_UNUSED static bool is_halted(struct task *task, u64 current_time);

// Returns whether this call made the process exit, rather than one before.
bool process_request_exit(struct process *p, u8 exit_code) {
  lock_acquire(&p->death_lock);
  bool first = !p->exiting && !p->is_dead;
  if (first) {
    p->exiting = true;
    p->exit_code = exit_code;
  }
  lock_release(&p->death_lock);
  if (!first) {
    return false;
  }

  // is_halted() never halts a thread of an exiting process, but
  // sleep_until is a separate gate it does not check. One running in ring 3
  // on another core acts on it at its next interrupt.
  u64 running = 0;
  u8 self = core_id_get();
  ticket_lock_acquire(&task_list_lock);
  for (struct task *t = p->threads; t; t = t->thread_next) {
    t->sleep_until = 0;
    if (t->in_use && t->core != self &&
        kernel_threads[t->core].current_task == t) {
      running |= (u64)1 << t->core;
    }
  }
  ticket_lock_release(&task_list_lock);
  for (u8 c = 0; c < MAX_CORES; c++) {
    if (running & ((u64)1 << c)) {
      apic_send_reschedule_ipi(c);
    }
  }
  task_wake(TASK_WAKE_ALL);
  return true;
}

void task_anchor_signal(struct task_anchor *anchor, u64 signo) {
  bool wake = false;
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
}

void process_signal_wake(struct process *p) {
  bool wake = false;
  ticket_lock_acquire(&task_list_lock);
  for (struct task *t = p->threads; t; t = t->thread_next) {
    if (t->is_dead) {
      continue;
    }
    if (signal_deliverable(t)) {
      t->sleep_until = 0;
      wake = true;
    }
  }
  ticket_lock_release(&task_list_lock);
  if (wake) {
    task_poke_idle_core();
  }
}

u64 task_count(void) {
  u64 count = 0;
  ticket_lock_acquire(&task_list_lock);
  for (struct task *t = task_head; t; t = t->next) {
    count++;
  }
  ticket_lock_release(&task_list_lock);
  return count;
}

WARN_UNUSED err_t process_descendant_hold(struct process *root, u64 pid,
                                          struct process **out) {
  err_t e = ERROR_TASK_NOT_FOUND;
  ticket_lock_acquire(&task_list_lock);
  for (struct process *p = process_head; p; p = p->next) {
    if (pid != p->pid) {
      continue;
    }
    if (process_is_descendant(p, root)) {
      process_hold(p);
      *out = p;
      e = ERROR_SUCCESS;
    }
    break;
  }
  ticket_lock_release(&task_list_lock);
  return e;
}

// task_list_lock held.
static void process_record(struct usage_process *out, struct process *p) {
  memset(out, 0, sizeof(*out));
  out->pid = p->pid;
  out->parent_pid = p->parent ? p->parent->pid : 0;
  out->cpu_us = atomic_load_u64(&p->cpu_us);
  out->reaped_cpu_us = atomic_load_u64(&p->reaped_cpu_us);
  out->state = USAGE_STATE_WAITING;
  if (p->is_dead) {
    out->state = USAGE_STATE_DEAD;
  } else {
    for (struct task *t = p->threads; t; t = t->thread_next) {
      if (t->in_use && !t->is_dead) {
        out->state = USAGE_STATE_RUNNING;
      }
    }
  }
  size_t name_len = p->program_name.length;
  if (name_len > USAGE_NAME_MAX) {
    name_len = USAGE_NAME_MAX;
  }
  memcpy(out->name, p->program_name.s, name_len);
  out->name_length = (u32)name_len;
}

WARN_UNUSED err_t process_descendants_record(struct process *root,
                                             struct usage_process *records,
                                             u64 room, u64 *total) {
  u64 n = 0;
  ticket_lock_acquire(&task_list_lock);
  if (root->reaped) {
    ticket_lock_release(&task_list_lock);
    return ERROR_NOT_A_PROCESS;
  }
  for (struct process *p = process_head; p; p = p->next) {
    if (!process_is_descendant(p, root)) {
      continue;
    }
    if (n < room) {
      process_record(&records[n], p);
    }
    n++;
  }
  ticket_lock_release(&task_list_lock);
  *total = n;
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t process_descendant_pin(struct process *root, u64 pid,
                                         struct process **out) {
  err_t e = ERROR_TASK_NOT_FOUND;
  ticket_lock_acquire(&task_list_lock);
  if (root->reaped) {
    ticket_lock_release(&task_list_lock);
    return ERROR_NOT_A_PROCESS;
  }
  for (struct process *p = process_head; p; p = p->next) {
    if (pid != p->pid) {
      continue;
    }
    if (process_is_descendant(p, root)) {
      atomic_fetch_add_u32(&p->directory_pins, 1);
      *out = p;
      e = ERROR_SUCCESS;
    }
    break;
  }
  ticket_lock_release(&task_list_lock);
  return e;
}

// init ignores a kill request, so its `exiting` says nothing.
static bool process_is_exiting(struct process *p) {
  if (p == pid1_process) {
    return false;
  }
  lock_acquire(&p->death_lock);
  bool exiting = p->exiting;
  lock_release(&p->death_lock);
  return exiting;
}

void task_exit(u8 exit_code) {
  struct process *p = get_current_task()->process;
  if (p == pid1_process) {
    panic("init exited with code %d", (int)exit_code);
  }
  UNUSED(process_request_exit(p, exit_code));
  task_thread_exit(p->exit_code);
}

static void process_teardown(struct process *p) {
  group_leave_for_good(p);
  // Before is_dead below, which lets a parent free the directory
  // task_delete_maps() reads through.
  task_delete_maps(p);

  for (u32 i = 0; i < p->ods.length; i++) {
    struct object *obj;
    sa_assert_check(list_object_get(&p->ods, i, &obj));
    if (!obj) {
      continue;
    }
    // Listeners first, while this reference keeps the object alive.
    kpoll_close_listeners_for_od(p, (int)i, obj);
    object_release(obj);
  }

  list_object_free(&p->ods);
  list_memory_free(&p->mappings);
  kfree(p->mapping_order);
  p->mapping_order = NULL;
  p->mapping_order_length = 0;
  p->mapping_order_capacity = 0;
}

void task_thread_exit(u8 code) {
  struct task *task = get_current_task();
  struct process *p = task->process;
  task_od_put_held();
  if (p == pid1_process && 1 == p->live_threads) {
    panic("init's last thread exited");
  }

  // From here this thread never touches user memory, so a joiner may free
  // its stack as soon as this wakes it.
  if (task->thread_obj) {
    task->thread_obj->as.thread.exit_code = code;
    object_notify_is_closed(task->thread_obj);
  }

  lock_acquire(&p->death_lock);
  sa_assert_check(p->live_threads > 0);
  bool last = (0 == --p->live_threads);
  lock_release(&p->death_lock);

  if (last) {
    process_teardown(p);
  }

  // The scan and the claim below must not be split across cores.
  ticket_lock_acquire(&task_list_lock);

  task->is_dead = true;
  if (last) {
    lock_acquire(&p->death_lock);
    p->is_dead = true;
    lock_release(&p->death_lock);
  }

  // A runnable task, else any idle one: it idles in task_legacy_switch().
  struct task *new_task = NULL;
  for (;;) {
    u64 now = timer_get_ns();
    struct task *fallback = NULL;
    struct task *t = task_head;
    do {
      if (!t->is_dead && !t->in_use && t != task) {
        if (t->sleep_until <= now && !is_halted(t, now)) {
          new_task = t;
          break;
        }
        fallback = fallback ? fallback : t;
      }
      t = task_next(t);
    } while (t != task_head);
    if (!new_task) {
      new_task = fallback;
    }
    if (new_task) {
      break;
    }
    ticket_lock_release(&task_list_lock);
    // Syscall entry masks interrupts, and hlt with IF=0 never wakes for the
    // timer tick.
    __asm__("sti");
    __asm__("hlt");
    __asm__("cli");
    ticket_lock_acquire(&task_list_lock);
  }

  sa_assert_check(!new_task->in_use && !new_task->is_dead);

  // in_use stays set until the switch below: a reaper waits on it.
  task_claim(new_task);

  // Each node lives in its child, so this is a splice. init's list needs
  // init's lock.
  if (last) {
    lock_acquire(&p->child_list_lock);
    struct child_list *head = p->children;
    struct child_list *tail = NULL;
    for (struct child_list *c = head; c; c = c->next) {
      lock_acquire(&c->process->death_lock);
      c->process->parent = pid1_process;
      lock_release(&c->process->death_lock);
      tail = c;
    }
    p->children = NULL;
    lock_release(&p->child_list_lock);

    if (tail) {
      lock_acquire(&pid1_process->child_list_lock);
      tail->next = pid1_process->children;
      pid1_process->children = head;
      lock_release(&pid1_process->child_list_lock);
      // An orphan may already be reapable.
      atomic_fetch_add_u32(&pid1_process->child_gen, 1);
    }
  }

  ticket_lock_release(&task_list_lock);

  task_switch(new_task);
  panic("task_thread_exit: dead task tid %lu resumed\n", task->tid);
}

WARN_UNUSED err_t task_od_get(int od, struct object **out) {
  struct task *task = get_current_task();
  struct process *p = task->process;
  bool hold = p->ever_multithreaded;
  if (hold && TASK_HELD_MAX == task->held_count) {
    return ERROR_EXHAUSTED;
  }
  lock_acquire(&p->ods_lock);
  struct object *obj = NULL;
  if (!list_object_get(&p->ods, (u32)od, &obj)) {
    goto err_invalid_od;
  }
  if (!obj) {
    goto err_invalid_od;
  }
  if (hold) {
    atomic_fetch_add_u32(&obj->references, 1);
    task->held[task->held_count++] = obj;
  }
  lock_release(&p->ods_lock);
  *out = obj;
  return ERROR_SUCCESS;
err_invalid_od:
  lock_release(&p->ods_lock);
  return ERROR_INVALID_OD;
}

void task_od_put_held(void) {
  struct task *task = get_current_task();
  while (task->held_count > 0) {
    object_release(task->held[--task->held_count]);
  }
}

struct object *task_od_take(int od) {
  struct process *p = get_current_task()->process;
  lock_acquire(&p->ods_lock);
  struct object *obj = NULL;
  if (!list_object_get(&p->ods, (u32)od, &obj)) {
    obj = NULL;
  }
  if (obj) {
    atomic_fetch_add_u32(&obj->references, 1);
  }
  lock_release(&p->ods_lock);
  return obj;
}

void task_od_uninstall(int od, struct object *obj) {
  struct process *p = get_current_task()->process;
  lock_acquire(&p->ods_lock);
  struct object *current = NULL;
  bool ours = false;
  if (list_object_get(&p->ods, (u32)od, &current)) {
    ours = current == obj;
  }
  if (ours) {
    list_object_remove(&p->ods, (u32)od);
  }
  lock_release(&p->ods_lock);
  if (ours) {
    kpoll_close_listeners_for_od(p, od, obj);
    object_release(obj);
  }
}

WARN_UNUSED err_t task_od_publish_offset(struct object *alloc,
                                         struct object *obj, int offset,
                                         struct ubuf out) {
  int od;
  err_t e;
  if (ERROR_SUCCESS != (e = task_od_install_offset(alloc, obj, offset, &od))) {
    object_release(obj);
    return e;
  }
  if (ERROR_SUCCESS != (e = UBUF_PUT(out, od))) {
    task_od_uninstall(od, obj);
  }
  return e;
}

WARN_UNUSED err_t task_od_publish(struct object *alloc, struct object *obj,
                                  struct ubuf out) {
  return task_od_publish_offset(alloc, obj, 0, out);
}

WARN_UNUSED err_t task_od_install_offset(struct object *alloc,
                                         struct object *obj, int offset,
                                         int *out) {
  struct process *p = get_current_task()->process;
  u32 index;
  lock_acquire(&p->ods_lock);
  if (!list_object_add_from_offset(&p->ods, alloc, obj, (u32)offset, &index)) {
    lock_release(&p->ods_lock);
    return ERROR_NO_MEMORY;
  }
  if (index >= TASK_OD_LIMIT) {
    list_object_remove(&p->ods, index);
    lock_release(&p->ods_lock);
    return ERROR_NO_MEMORY;
  }
  lock_release(&p->ods_lock);
  *out = (int)index;
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t task_od_install(struct object *alloc, struct object *obj,
                                  int *out) {
  return task_od_install_offset(alloc, obj, 0, out);
}

WARN_UNUSED err_t task_od_close(int od) {
  struct process *p = get_current_task()->process;
  lock_acquire(&p->ods_lock);
  struct object *obj = NULL;
  if (!list_object_get(&p->ods, (u32)od, &obj)) {
    goto err_invalid_od;
  }
  if (!obj) {
    goto err_invalid_od;
  }
  list_object_remove(&p->ods, (u32)od);
  lock_release(&p->ods_lock);
  // Listeners first, while the table's reference keeps the object alive.
  kpoll_close_listeners_for_od(p, od, obj);
  object_release(obj);
  return ERROR_SUCCESS;
err_invalid_od:
  lock_release(&p->ods_lock);
  return ERROR_INVALID_OD;
}

WARN_UNUSED err_t task_set_name(struct sv name, struct object *alloc) {
  struct sv new_name;
  if (!sv_clone_from(alloc, name, &new_name)) {
    return ERROR_NO_MEMORY;
  }
  struct process *p = get_current_task()->process;
  // Swapped under task_list_lock: other cores copy program_name under it.
  ticket_lock_acquire(&task_list_lock);
  struct sv old_name = p->program_name;
  p->program_name = new_name;
  ticket_lock_release(&task_list_lock);
  kfree(sv_buffer(old_name));
  return ERROR_SUCCESS;
}

struct sv process_name_copy(struct process *p, char *buffer) {
  ticket_lock_acquire(&task_list_lock);
  size_t length = p->program_name.length;
  sa_assert_check(length <= PROCESS_NAME_MAX);
  memcpy(buffer, p->program_name.s, length);
  ticket_lock_release(&task_list_lock);
  return sv_init(buffer, length);
}

#define KEEP_CHUNK 32

WARN_UNUSED err_t task_od_close_all_except(struct ubuf keep, u64 count) {
  struct process *p = get_current_task()->process;
  for (u64 i = 0; i < __atomic_load_n(&p->ods.length, __ATOMIC_RELAXED); i++) {
    bool keep_this = false;
    for (u64 j = 0; j < count && !keep_this; j += KEEP_CHUNK) {
      int chunk[KEEP_CHUNK];
      u64 n = (count - j < KEEP_CHUNK) ? count - j : KEEP_CHUNK;
      struct ubuf part;
      TRY(ubuf_slice(keep, j * sizeof(int), n * sizeof(int), &part));
      TRY(copyin(chunk, part, n * sizeof(int)));
      for (u64 k = 0; k < n; k++) {
        keep_this |= ((u64)chunk[k] == i);
      }
    }
    if (!keep_this) {
      UNUSED(task_od_close((int)i));
    }
  }
  return ERROR_SUCCESS;
}

// Where asm_syscall_handler() would have pushed it, so the ordinary sysret
// epilogue runs unmodified.
static struct syscall_arguments *task_user_frame(struct task *task) {
  return (struct syscall_arguments *)(task->tcb.rsp0 -
                                      sizeof(struct syscall_arguments));
}

void syscall_return_to_user(struct syscall_arguments *frame, u64 result)
    __attribute__((noreturn));

__attribute__((noreturn)) static void task_first_run(void) {
  __asm__("cli");
  task_release_predecessor();

  struct task *me = get_current_task();
  fpu_restore(me->fpu_state);

  if (me->entry_fn) {
    me->entry_fn(me->entry_arg);
    panic("kernel task tid=%lu returned from its entry", me->tid);
  }

  // A process killed before its first thread ran never reaches ring 3.
  task_take_kill_request();
  syscall_return_to_user(task_user_frame(me), ERROR_SUCCESS);
}

// Six callee-saved slots for switch_to_task() to pop, then its `ret` target.
// rsp is 8 mod 16 at task_first_run()'s entry, as after a real call.
static void task_prepare_first_run(struct task *task, void *top) {
  u64 *p = top;
  *--p = (u64)task_first_run;
  // Zeroed: a garbage rbp sends dump_backtrace() into unrelated memory.
  for (int i = 0; i < 6; i++) {
    *--p = 0;
  }
  task->tcb.rsp = (u64)p;
}

// The per-thread half: a task in `p`, not yet on any list. `alloc` pays.
static WARN_UNUSED err_t task_new(struct object *alloc, struct process *p,
                                  struct task **out) {
  struct task *parent = get_current_task();
  struct task *task = kmalloc_from(alloc, sizeof(*task));
  if (!task) {
    return ERROR_NO_MEMORY;
  }
  task->anchor = task_anchor_new(alloc, task);
  if (!task->anchor) {
    kfree(task);
    return ERROR_NO_MEMORY;
  }
  task->kernel_stack =
      mmu_alloc_kernel_with_guardpage(KERNEL_STACK_SIZE, alloc);
  if (!task->kernel_stack) {
    task_anchor_release(task->anchor);
    kfree(task);
    return ERROR_NO_MEMORY;
  }
  task->tcb.rsp0 = (u64)task->kernel_stack + KERNEL_STACK_SIZE;
  task->fsbase = parent->fsbase;

  // kmalloc_from() scrambles what it returns: a new field is set here too.
  fpu_state_copy(task->fpu_state, parent->fpu_state);
  task->process = p;
  task->thread_next = NULL;
  task->thread_obj = NULL;
  task->in_use = false;
  task->core = 0;
  task->left_runnable = false;
  task->switch_predecessor = NULL;
  task->entry_fn = NULL;
  task->entry_arg = NULL;
  task->is_dead = false;
  task->retired_next = NULL;
  task->signal_pending = 0;
  // The child is mid-handler if the parent was.
  task->signal_blocked = parent->signal_blocked;
  task->sleep_until = 0;
  task->last_used_tick = apic_global_tick;
  task->wake_hints = 0;
  task->wait_for_child = false;
  task->child_gen_seen = 0;
  task->wait_child = NULL;
  task->futex = NULL;
  memset(&task->wait, 0, sizeof(task->wait));
  task->active_kpoll = NULL;
  task->held_count = 0;
  task->next = NULL;
  *out = task;
  return ERROR_SUCCESS;
}

static void task_new_undo(struct task *task) {
  mmu_free_kernel_guardpage_allocation(task->kernel_stack);
  // A handle to the task may outlive it: task_thread_create() installs one
  // before its last failure point.
  struct task_anchor *anchor = task->anchor;
  lock_acquire(&anchor->lock);
  anchor->task = NULL;
  lock_release(&anchor->lock);
  task_anchor_release(anchor);
  kfree(task);
}

// The process half of a fork, with `task` as its one thread. `alloc` pays
// for whatever the child does not share. Every allocation comes before the
// first irreversible step, so the ladder below is the whole unwind.
static WARN_UNUSED err_t process_fork(struct object *alloc, struct task *task,
                                      struct process **out) {
  struct process *parent = get_current_task()->process;

  err_t err;
  struct process *p = kmalloc_from(alloc, sizeof(*p));
  if (!p) {
    return ERROR_NO_MEMORY;
  }
  char name_buffer[PROCESS_NAME_MAX];
  struct sv name = process_name_copy(parent, name_buffer);
  if (!sv_clone_from(alloc, name, &p->program_name)) {
    err = ERROR_NO_MEMORY;
    goto fail_process;
  }
  // References as the table is copied, while the lock keeps a sibling's
  // close from freeing what the copy names.
  lock_acquire(&parent->ods_lock);
  bool ods_cloned = list_object_clone(&p->ods, &parent->ods, alloc);
  if (ods_cloned) {
    for (u32 i = 0; i < p->ods.length; i++) {
      struct object *obj;
      if (!list_object_get(&p->ods, i, &obj) || !obj) {
        continue;
      }
      atomic_fetch_add_u32(&obj->references, 1);
    }
  }
  lock_release(&parent->ods_lock);
  if (!ods_cloned) {
    err = ERROR_NO_MEMORY;
    goto fail_name;
  }
  // Held until the directory is copied: the list and the page tables have
  // to be one snapshot, and a sibling's munmap frees tables the copy walks.
  task_mappings_lock(parent);
  if (!list_memory_clone(&p->mappings, &parent->mappings, alloc)) {
    err = ERROR_NO_MEMORY;
    goto fail_ods;
  }
  if (!task_clone_mapping_order(p, parent, alloc)) {
    err = ERROR_NO_MEMORY;
    goto fail_copies;
  }
  err = task_copy_mappings(p, alloc);
  if (ERROR_SUCCESS != err) {
    goto fail_copies;
  }

  // Before the directory is built, so a refusal costs nothing to undo.
  err = task_charge_child_mappings(p, alloc);
  if (ERROR_SUCCESS != err) {
    goto fail_copies;
  }
  p->directory = mmu_directory_create(alloc);
  if (!p->directory) {
    err = ERROR_NO_MEMORY;
    goto fail_charge_mappings;
  }
  if (!task_fork_mapped_pages(p, alloc)) {
    mmu_fork_abort(p->directory);
    err = ERROR_NO_MEMORY;
    goto fail_charge_mappings;
  }
  task->tcb.cr3 = p->directory->physical;

  // References only now that nothing can fail, so the ladder needs none.
  for (u32 i = 0; i < p->mappings.length; i++) {
    struct memory_mapping *map;
    if (!list_memory_get(&p->mappings, i, &map) || !map) {
      continue;
    }
    atomic_fetch_add_u32(&map->allocator->references, 1);
    if (map->obj) {
      atomic_fetch_add_u32(&map->obj->references, 1);
    }
  }
  task_mappings_unlock(parent);

  // One for `task`, one until the parent reaps it.
  p->references = 2;
  lock_init(&p->death_lock);
  lock_init(&p->child_list_lock);
  lock_init(&p->ods_lock);
  lock_init(&p->mappings_lock);
  p->mappings_holder = NULL;
  p->ever_multithreaded = false;
  p->signal_pending = 0;
  p->signal_handled = parent->signal_handled;
  p->signal_dispatch = parent->signal_dispatch;
  p->threads = task;
  p->unretired = 1;
  p->child_gen = 0;
  p->children = NULL;
  p->sibling.process = p;
  p->sibling.next = NULL;
  p->live_threads = 1;
  p->exiting = false;
  p->is_dead = false;
  p->exit_code = 0;
  p->parent = parent;
  p->reaped = false;
  p->group = NULL;
  p->group_next = NULL;
  p->group_prev = NULL;
  p->group_sealed = false;
  p->cpu_us = 0;
  p->reaped_cpu_us = 0;
  p->directory_pins = 0;
  p->next = NULL;

  p->pid = atomic_fetch_add_u64(&active_pid, 1);
  task->tid = p->pid;
  if (1 == p->pid && !pid1_process) {
    pid1_process = p;
  }

  *out = p;
  return ERROR_SUCCESS;

fail_charge_mappings:
  task_credit_child_mappings(p, p->mappings.length);
fail_copies:
  task_free_mapping_copies(p, parent);
  list_memory_free(&p->mappings);
  kfree(p->mapping_order);
fail_ods:
  task_mappings_unlock(parent);
  for (u32 i = 0; i < p->ods.length; i++) {
    struct object *obj;
    if (list_object_get(&p->ods, i, &obj) && obj) {
      object_release(obj);
    }
  }
  list_object_free(&p->ods);
fail_name:
  kfree(p->program_name.s);
fail_process:
  kfree(p);
  return err;
}

static WARN_UNUSED err_t task_spawn(struct object *alloc, struct task **out) {
  struct task *task;
  TRY(task_new(alloc, NULL, &task));
  struct process *p;
  err_t err = process_fork(alloc, task, &p);
  if (ERROR_SUCCESS != err) {
    task_new_undo(task);
    return err;
  }
  task->process = p;
  *out = task;
  return ERROR_SUCCESS;
}

// Last step of a spawn: from here another core may resume the task.
static void task_publish(struct task *task) {
  struct process *p = task->process;
  ticket_lock_acquire(&task_list_lock);

  lock_acquire(&p->parent->child_list_lock);
  p->sibling.next = p->parent->children;
  p->parent->children = &p->sibling;
  lock_release(&p->parent->child_list_lock);

  p->next = process_head;
  process_head = p;

  task->next = task_head;
  task_head = task;

  ticket_lock_release(&task_list_lock);
}

WARN_UNUSED err_t task_spawn_kernel(struct object *alloc, void (*fn)(void *),
                                    void *arg, u64 *pid) {
  struct task *task;
  TRY(task_spawn(alloc, &task));

  task->entry_fn = fn;
  task->entry_arg = arg;
  task_prepare_first_run(task, (void *)task->tcb.rsp0);
  task_publish(task);

  ASSIGN_PTR(pid, task->process->pid);
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t task_fork(struct syscall_arguments *regs, int alloc_od,
                            int handle_alloc_od, struct ubuf pid,
                            struct ubuf_optional out_child_od) {
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  // Before the clone, which carries the zero into the child's copy: the
  // child never runs the write below.
  pid_t zero = 0;
  TRY(UBUF_PUT(pid, zero));
  // Before anything irreversible, so a failure has nothing to undo.
  struct object *proc_obj = NULL;
  int child_od = 0;
  if (out_child_od.present) {
    struct object *handle_alloc;
    TRY(task_alloc_resolve(handle_alloc_od, &handle_alloc));
    proc_obj = object_allocate(handle_alloc, OBJECT_TYPE_PROCESS);
    if (!proc_obj) {
      return ERROR_NO_MEMORY;
    }
    proc_obj->as.process.process = NULL;
    // Ours besides the table's, held to the end: a sibling's close of
    // child_od must not free what is filled in below.
    atomic_fetch_add_u32(&proc_obj->references, 1);
    err_t e;
    if (ERROR_SUCCESS !=
        (e = task_od_install(handle_alloc, proc_obj, &child_od))) {
      object_release(proc_obj);
      object_release(proc_obj);
      return e;
    }
  }

  struct task *task;
  err_t err = task_spawn(alloc, &task);
  if (ERROR_SUCCESS != err) {
    if (proc_obj) {
      task_od_uninstall(child_od, proc_obj);
      object_release(proc_obj);
    }
    return err;
  }

  if (proc_obj) {
    // A process never holds a handle to itself; drop the child's copy.
    struct object *copy = NULL;
    if (list_object_get(&task->process->ods, (u32)child_od, &copy)) {
      if (copy == proc_obj) {
        list_object_remove(&task->process->ods, (u32)child_od);
        object_release(proc_obj);
      }
    }
  }

  // By value: `regs` is on the parent's kernel stack.
  *task_user_frame(task) = *regs;
  task_prepare_first_run(task, task_user_frame(task));

  struct process *child = task->process;
  // Before the parent's `exiting` is read below: a group signal either
  // reaches the child or has already marked the parent. Before the handle
  // names the child too, or this would undo a sibling's group_attach()
  // through it.
  group_inherit(child->parent, child);

  if (proc_obj) {
    process_hold(task->process);
    __atomic_store_n(&proc_obj->as.process.process, task->process,
                     __ATOMIC_RELAXED);
    // The handle is already in the od table: rights are what say `process`
    // is set.
    __atomic_store_n(&proc_obj->as.process.rights, PROCESS_RIGHTS_ALL,
                     __ATOMIC_RELEASE);
  }

  // Before the child can run. If the caller cannot be told about it, it
  // never runs: it exits at its first run and init reaps it.
  pid_t child_pid = (pid_t)child->pid;
  if (ERROR_SUCCESS != (err = UBUF_PUT(pid, child_pid))) {
    goto err_untold;
  }
  if (ERROR_SUCCESS != (err = UBUF_PUT_OPTIONAL(out_child_od, child_od))) {
    goto err_untold;
  }
  if (process_is_exiting(child->parent)) {
    // The parent was killed before the child existed, so the child dies too.
    child->exiting = true;
    child->exit_code = TASK_KILL_EXIT_CODE;
  }
  if (proc_obj) {
    object_release(proc_obj);
  }
  task_publish(task);
  return ERROR_SUCCESS;
err_untold:
  child->exiting = true;
  child->exit_code = TASK_KILL_EXIT_CODE;
  child->parent = pid1_process;
  if (proc_obj) {
    task_od_uninstall(child_od, proc_obj);
    object_release(proc_obj);
  }
  task_publish(task);
  return err;
}

static struct object *task_thread_object_create(struct object *alloc,
                                                struct task *task) {
  struct object *obj = object_allocate(alloc, OBJECT_TYPE_THREAD);
  if (!obj) {
    return NULL;
  }
  obj->as.thread.anchor = task_anchor_hold(task);
  process_hold(task->process);
  obj->as.thread.process = task->process;
  obj->as.thread.tid = task->tid;
  obj->as.thread.exit_code = 0;
  return obj;
}

WARN_UNUSED err_t task_thread_create(const struct thread_start *start,
                                     int alloc_od, int handle_alloc_od,
                                     struct ubuf out_od, struct ubuf out_tid) {
  if (!mmu_is_user_range((void *)start->entry, 1)) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (!mmu_is_user_range((void *)start->stack, 1)) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (!mmu_is_user_range((void *)start->fsbase, 1)) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct task *me = get_current_task();
  struct process *p = me->process;
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  struct object *handle_alloc;
  TRY(task_alloc_resolve(handle_alloc_od, &handle_alloc));

  // The creator's live FPU state, not what its last switch saved.
  fpu_save(me->fpu_state);
  struct task *task;
  err_t err = task_new(alloc, p, &task);
  if (ERROR_SUCCESS != err) {
    return err;
  }
  task->tid = atomic_fetch_add_u64(&active_pid, 1);
  task->fsbase = start->fsbase;
  task->tcb.cr3 = p->directory->physical;

  struct object *obj = task_thread_object_create(handle_alloc, task);
  if (!obj) {
    task_new_undo(task);
    return ERROR_NO_MEMORY;
  }
  atomic_fetch_add_u32(&obj->references, 1);
  task->thread_obj = obj;

  struct syscall_arguments *frame = task_user_frame(task);
  memset(frame, 0, sizeof(*frame));
  // What sysret loads rip and rflags from.
  frame->rcx = start->entry;
  frame->r11 = 0x202;
  frame->rsp = start->stack;
  frame->rdi = start->arg;
  task_prepare_first_run(task, frame);

  int od;
  if (ERROR_SUCCESS != (err = task_od_install(handle_alloc, obj, &od))) {
    object_release(obj);
    object_release(obj);
    task_new_undo(task);
    return err;
  }
  // Before the thread can run, so one the caller cannot be told about is
  // never started.
  u64 tid = task->tid;
  if (ERROR_SUCCESS != (err = UBUF_PUT(out_od, od))) {
    goto err_uninstall;
  }
  if (ERROR_SUCCESS != (err = UBUF_PUT(out_tid, tid))) {
    goto err_uninstall;
  }

  lock_acquire(&p->death_lock);
  bool ending = p->exiting || p->is_dead;
  if (!ending) {
    p->live_threads++;
    // Before the thread can run: from here GET_OD holds what it returns.
    p->ever_multithreaded = true;
  }
  lock_release(&p->death_lock);
  if (ending) {
    err = ERROR_RESTART;
    goto err_uninstall;
  }

  process_hold(p);
  ticket_lock_acquire(&task_list_lock);
  atomic_fetch_add_u32(&p->unretired, 1);
  task->thread_next = p->threads;
  p->threads = task;
  task->next = task_head;
  task_head = task;
  ticket_lock_release(&task_list_lock);
  task_poke_idle_core();
  return ERROR_SUCCESS;
err_uninstall:
  task_od_uninstall(od, obj);
  object_release(obj);
  task_new_undo(task);
  return err;
}

WARN_UNUSED err_t task_thread_self(int alloc_od, struct ubuf out_od,
                                   struct ubuf out_tid) {
  struct task *me = get_current_task();
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  if (!me->thread_obj) {
    me->thread_obj = task_thread_object_create(alloc, me);
    if (!me->thread_obj) {
      return ERROR_NO_MEMORY;
    }
  }
  u64 tid = me->tid;
  TRY(UBUF_PUT(out_tid, tid));
  atomic_fetch_add_u32(&me->thread_obj->references, 1);
  return task_od_publish(alloc, me->thread_obj, out_od);
}

void task_switch(struct task *task) {
  struct task *old = get_current_task();
  usage_charge(old);
  set_current_task(task);
  sa_assert_check(task != old);

  mmu_lazy_set_directory(task->process->directory);

  // Safe before the switch: only an entry from ring 3 reads either, and
  // none can happen until this core sysrets.
  gdt_change_rsp0(task->tcb.rsp0);
  set_kernel_stack((void *)task->tcb.rsp0);
  if (!old || old->fsbase != task->fsbase) {
    msr_set(MSR_FS_BASE, task->fsbase);
  }

  // `old` is NULL on a core that has no current task yet.
  if (old) {
    fpu_save(old->fpu_state);
  }

  switch_to_task(old, task);

  // Any task may resume here, so get_current_task() is the only identity
  // left; `task` and `old` are stale.
  {
    struct task *resumed = get_current_task();
    if (resumed) {
      fpu_restore(resumed->fpu_state);
    }
  }

  // Only after the hardware switch may the predecessor's in_use drop.
  task_release_predecessor();
}

WARN_UNUSED static struct task *task_next(struct task *task) {
  task = task->next;
  if (!task) {
    task = task_head;
  }
  return task;
}

// A task with a kill pending is never halted, so its waits must check this.
bool task_kill_pending(void) {
  struct task *task = get_current_task();
  // No death_lock: set once and never cleared, so a stale read costs a lap.
  return task->process->exiting && !task->is_dead;
}

WARN_UNUSED static bool is_halted(struct task *task, u64 current_time) {
  // Before the wait checks, so a task parked forever can still be killed.
  if (task->process->exiting) {
    return false;
  }
  // Likewise a handler to run, or a parked service never gets its signal.
  if (signal_deliverable(task)) {
    return false;
  }

  if (task->wait_for_child &&
      atomic_load_u32(&task->process->child_gen) == task->child_gen_seen) {
    return true;
  }
  if (futex_halted(task, current_time)) {
    return true;
  }

  // Unlocked: a stale answer costs one spurious wake or one more scan, as
  // kpoll() rechecks both under kpoll->lock once the task runs.
  struct kpoll *kpoll = task->active_kpoll;
  if (kpoll && current_time < task->kpoll_deadline &&
      0 == atomic_load_u32(&kpoll->updates.entries)) {
    return true;
  }
  if (task->wait.obj) {
    struct object *obj = task->wait.obj;
    // Past the deadline it runs, so the wait itself returns ERROR_TIMEOUT.
    bool timed_out =
        task->wait.has_timeout && current_time >= task->wait.timeout;
    if (!timed_out && !obj->ready.is_closed) {
      if (TASK_WAIT_READ == task->wait.flag && !obj->ready.can_read) {
        return true;
      }
      if (TASK_WAIT_WRITE == task->wait.flag && !obj->ready.can_write) {
        return true;
      }
    }
    task->wait.obj = NULL;
    task->wait.has_timeout = false;
  }
  return false;
}

WARN_UNUSED err_t task_ipc_getfl(int od, struct ubuf out) {
  struct object *obj;
  GET_OD(od, &obj);
  int flags = (0 == object_timeout(obj)) ? O_NONBLOCK : 0;
  return UBUF_PUT(out, flags);
}

WARN_UNUSED err_t task_ipc_control(int od, int cmd, int arg) {
  struct object *obj;
  GET_OD(od, &obj);

  // SETFL and SET_TIMEOUT share one field: O_NONBLOCK is a zero timeout.
  if (IPC_CONTROL_SETFL == cmd) {
    object_set_timeout(obj, (arg & O_NONBLOCK) ? 0 : OBJECT_DEFAULT_TIMEOUT);
    return ERROR_SUCCESS;
  }
  return ERROR_IPC_CONTROL_INVALID_CMD;
}

WARN_UNUSED err_t task_ipc_set_timeout(int od, u64 ns) {
  struct object *obj;
  GET_OD(od, &obj);
  object_set_timeout(obj, ns);
  return ERROR_SUCCESS;
}

u64 task_sleep(u64 ns) {
  struct task *task = get_current_task();
  u64 deadline =
      (TIMEOUT_IPC_FOREVER == ns) ? TIMEOUT_IPC_FOREVER : timer_get_ns() + ns;
  // Under the lock a kill or signal sender clears it with, so neither is lost.
  ticket_lock_acquire(&task_list_lock);
  u64 until = deadline;
  if (task_kill_pending()) {
    until = 0;
  } else if (task_signal_claim()) {
    until = 0;
  }
  task->sleep_until = until;
  ticket_lock_release(&task_list_lock);
  task_legacy_switch();

  if (TIMEOUT_IPC_FOREVER == deadline) {
    return TIMEOUT_IPC_FOREVER;
  }
  u64 now = timer_get_ns();
  return (deadline > now) ? deadline - now : 0;
}

// Cores parked in task_legacy_switch()'s hlt, by local APIC id. Unlocked: a
// stale read costs one tick of delay or one spurious IPI.
static volatile bool core_is_idle[MAX_CORES];

// A core spinning in task_legacy_switch() instead of halting; a waker that
// sees it polling sets core_kick rather than sending an IPI.
static volatile bool core_is_polling[MAX_CORES];
static volatile bool core_kick[MAX_CORES];

#define IDLE_SPIN_NS 100000

// The kick store before the polling reload pairs with idle_spin() clearing
// polling before its kick reload: one side always sees the other.
static void reschedule_core(u8 c) {
  if (core_is_polling[c]) {
    core_kick[c] = true;
    atomic_fence();
    if (core_is_polling[c]) {
      return;
    }
  }
  apic_send_reschedule_ipi(c);
}

// A broadcast costs every core a scan under task_list_lock.
#define RESCHED_IPI_MIN_INTERVAL_MS 1

bool task_poke_an_idle_core(void) {
  u8 self = core_id_get();
  for (u8 c = 0; c < MAX_CORES; c++) {
    if (c != self && core_is_idle[c]) {
      reschedule_core(c);
      return true;
    }
  }
  return false;
}

void task_poke_idle_core(void) {
  if (task_poke_an_idle_core()) {
    return;
  }

  // All busy: choosing one to preempt would need task_list_lock.
  static volatile u64 last_broadcast_ms;
  u64 now_ms = timer_get_ms();
  if (now_ms - last_broadcast_ms >= RESCHED_IPI_MIN_INTERVAL_MS) {
    last_broadcast_ms = now_ms;
    apic_broadcast_reschedule_ipi();
  }
}

int task_wake_target(struct task *t) {
  // Pairs with the fence after a scan marks its core idle: either this
  // sees the core idle, or that core sees the store that ended the wait.
  atomic_fence();
  if (!t->in_use) {
    return TASK_WAKE_ANY;
  }
  u8 c = t->core;
  // in_use outlives the decision to switch away from t: a core already
  // running something else leaves t to be queued, for any core to take.
  if (kernel_threads[c].current_task != t) {
    return TASK_WAKE_ANY;
  }
  if (c == core_id_get() || !core_is_idle[c]) {
    return TASK_WAKE_NONE;
  }
  return c;
}

void task_wake(int target) {
  if (TASK_WAKE_NONE == target) {
    return;
  }
  if (TASK_WAKE_ANY == target) {
    task_poke_idle_core();
    return;
  }
  if (TASK_WAKE_ALL == target) {
    u8 self = core_id_get();
    for (u8 c = 0; c < MAX_CORES; c++) {
      if (c != self && core_is_idle[c]) {
        reschedule_core(c);
      }
    }
    return;
  }
  reschedule_core((u8)target);
}

// Per idle core, the deadline its armed timer wakes it for.
static volatile u64 core_idle_deadline[MAX_CORES];

// Deadlines are only caught promptly by an idle core's armed timer. If no
// idle core covers `d`, wake one to rescan and arm it.
static void watch_deadline(u64 d) {
  u8 self = core_id_get();
  int candidate = -1;
  for (u8 c = 0; c < MAX_CORES; c++) {
    if (c == self || !core_is_idle[c]) {
      continue;
    }
    if (core_idle_deadline[c] <= d) {
      return;
    }
    candidate = c;
  }
  if (candidate >= 0) {
    reschedule_core((u8)candidate);
  }
}

// When a halted task's wait gives up on its own, in timer_get_ns() units.
static u64 wait_deadline(struct task *t) {
  u64 d = (u64)-1;
  if (t->wait.obj && t->wait.has_timeout) {
    d = t->wait.timeout;
  }
  if (t->active_kpoll && t->kpoll_deadline < d) {
    d = t->kpoll_deadline;
  }
  if (t->futex && t->futex_deadline < d) {
    d = t->futex_deadline;
  }
  return d;
}

// In this order: apic_take_need_resched() consumes its flag and is_halted()
// clears a satisfied wait, so neither may run once an earlier check is true.
static bool idle_spin_woken(struct task *cur, u8 core, u64 now, u64 deadline) {
  if (core_kick[core]) {
    return true;
  }
  if (now >= deadline) {
    return true;
  }
  if (apic_take_need_resched()) {
    return true;
  }
  if (cur->sleep_until > now) {
    return false;
  }
  return !is_halted(cur, now);
}

// Returns with polling cleared: true if something may have become runnable.
static bool idle_spin(struct task *cur, u64 deadline) {
  u8 core = core_id_get();
  u64 start = timer_get_ns();
  bool woke = false;
  __asm__("sti");
  for (;;) {
    u64 now = timer_get_ns();
    if (idle_spin_woken(cur, core, now, deadline)) {
      woke = true;
      break;
    }
    if (now - start >= IDLE_SPIN_NS) {
      break;
    }
    __asm__ volatile("pause");
  }
  __asm__("cli");
  core_is_polling[core] = false;
  atomic_fence();
  return woke || core_kick[core];
}

#define SCHEDULER_MAX_LAPS 20

void task_legacy_switch(void) {
  // Masked until the hlt, or a wakeup IPI taken during the scan is consumed
  // and the hlt sleeps until the timer.
  __asm__("cli");

  // The scan also claims, so two cores must not run it at once.
  ticket_lock_acquire(&task_list_lock);

  struct task *cur = get_current_task();
  u64 current_time = timer_get_ns();
  struct task *new_task = NULL;

  for (size_t lap = 0; !new_task && lap < SCHEDULER_MAX_LAPS; lap++) {
    // Idle before the scan, so a wakeup during it ends the hlt at once.
    core_kick[core_id_get()] = false;
    core_is_polling[core_id_get()] = smp_cores_alive() > 1;
    core_is_idle[core_id_get()] = true;
    // Before any wait condition is read; pairs with task_wake_target()'s fence.
    atomic_fence();
    current_time = timer_get_ns();
    struct task *best_ready = NULL;
    u64 best_score = 0;
    u64 next_deadline = (u64)-1;
    u64 current_tick = apic_global_tick;

    struct task *t = cur;
    for (;;) {
      t = task_next(t);
      if (t == cur) {
        break;
      }

      if (t->sleep_until > current_time) {
        if (!t->is_dead && t->sleep_until < next_deadline) {
          next_deadline = t->sleep_until;
        }
        continue;
      }
      if (t->is_dead || t->in_use) {
        continue;
      }

      if (is_halted(t, current_time)) {
        u64 d = wait_deadline(t);
        next_deadline = d < next_deadline ? d : next_deadline;
        continue;
      }

      u64 hint_credit = atomic_load_u32(&t->wake_hints) * WAKE_HINT_WEIGHT_US;
      if (hint_credit > WAKE_HINT_MAX_CREDIT_US) {
        hint_credit = WAKE_HINT_MAX_CREDIT_US;
      }
      // Ticks scaled to the microseconds WAKE_HINT_WEIGHT_US is in.
      u64 wait_us =
          (current_tick - t->last_used_tick) * (APIC_TIMER_TICK_MS * 1000ULL);
      u64 score = hint_credit + wait_us;
      if (!best_ready || score > best_score) {
        best_ready = t;
        best_score = score;
      }
    }

    if (cur->sleep_until > current_time && cur->sleep_until < next_deadline) {
      next_deadline = cur->sleep_until;
    }
    u64 own = wait_deadline(cur);
    next_deadline = own < next_deadline ? own : next_deadline;

    new_task = best_ready;
    if (new_task) {
      if (!cur->is_dead && cur->sleep_until <= current_time &&
          !is_halted(cur, current_time)) {
        cur->left_runnable = true;
      }
      if ((u64)-1 != next_deadline) {
        watch_deadline(next_deadline);
      }
      atomic_store_u32(&new_task->wake_hints, 0);
      break;
    }

    // The scan skips cur, so its own wait is rechecked here.
    if (cur->sleep_until <= current_time && !is_halted(cur, current_time)) {
      if ((u64)-1 != next_deadline) {
        watch_deadline(next_deadline);
      }
      new_task = cur;
      break;
    }

    current_time = timer_get_ns();
    if (next_deadline <= current_time) {
      continue;
    }
    core_idle_deadline[core_id_get()] = next_deadline;
    ticket_lock_release(&task_list_lock);
    usage_charge(cur);
    if (serial_drain_some()) {
      usage_idle_end();
      ticket_lock_acquire(&task_list_lock);
      lap = 0;
      continue;
    }
    if (core_is_polling[core_id_get()]) {
      if (idle_spin(cur, next_deadline)) {
        usage_idle_end();
        ticket_lock_acquire(&task_list_lock);
        lap = 0;
        continue;
      }
    }
    tlb_idle_enter();
    if ((u64)-1 != next_deadline) {
      apic_idle_deadline_begin((next_deadline - current_time + 999) / 1000);
    }
    // hlt with IF=0 only wakes on NMI/SMI/INIT, never the deadline timer.
    __asm__("sti");
    __asm__("hlt");
    __asm__("cli");
    apic_idle_deadline_end();
    tlb_idle_exit();
    usage_idle_end();
    ticket_lock_acquire(&task_list_lock);
  }
  core_is_polling[core_id_get()] = false;
  atomic_fence();
  // A kick that skipped its IPI may have been for cur, which is being left.
  if (core_kick[core_id_get()] && new_task && new_task != cur &&
      !cur->is_dead) {
    cur->left_runnable = true;
  }
  core_is_idle[core_id_get()] = false;

  // Nothing else runnable: resume the caller rather than hang.
  if (!new_task) {
    new_task = cur;
  }

  if (new_task == cur) {
    ticket_lock_release(&task_list_lock);
    tlb_quiesce();
    return;
  }

  sa_assert_check(!new_task->in_use && !new_task->is_dead);
  task_claim(new_task);

  ticket_lock_release(&task_list_lock);
  task_switch(new_task);
}

void task_new_core_init(void) {
  struct task *new_task;
  for (;;) {
    ticket_lock_acquire(&task_list_lock);
    for (new_task = task_head; new_task; new_task = new_task->next) {
      if (!new_task->is_dead && !new_task->in_use) {
        break;
      }
    }
    if (new_task) {
      break;
    }
    ticket_lock_release(&task_list_lock);
    // Interrupts are masked, so this is the only way a shootdown waiting
    // on this core gets its flush.
    tlb_quiesce();
    __asm__ volatile("pause");
  }
  task_claim(new_task);
  ticket_lock_release(&task_list_lock);
  task_switch(new_task);
}
