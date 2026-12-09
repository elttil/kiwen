// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <arch/amd64/smp.h>
#include <atomic.h>
#include <drivers/serial.h>
#include <frame.h>
#include <kheap.h>
#include <kmalloc.h>
#include <mmu.h>
#include <string.h>
#include <syscalls.h>
#include <task.h>
#include <ticket_lock.h>
#include <timer.h>
#include <usage.h>

extern ticket_lock_t task_list_lock;
extern struct task *task_head;
extern struct process *process_head;

// Per core, touched only by that core with interrupts masked.
static u64 core_stamp_us[USAGE_MAX_CORES];
static u64 core_busy_us[USAGE_MAX_CORES];
static u64 core_idle_us[USAGE_MAX_CORES];

static u64 usage_advance(u8 core) {
  u64 now = timer_get_us();
  u64 since = core_stamp_us[core];
  core_stamp_us[core] = now;
  if (0 == since || now < since) {
    return 0;
  }
  return now - since;
}

void usage_charge(struct task *t) {
  u8 core = core_id_get();
  if (core >= USAGE_MAX_CORES) {
    return;
  }
  u64 elapsed = usage_advance(core);
  if (t) {
    atomic_fetch_add_u64(&t->process->cpu_us, elapsed);
    core_busy_us[core] += elapsed;
  }
}

void usage_idle_end(void) {
  u8 core = core_id_get();
  if (core >= USAGE_MAX_CORES) {
    return;
  }
  core_idle_us[core] += usage_advance(core);
}

void usage_wait_unpinned(struct process *p) {
  while (0 != atomic_load_u32(&p->directory_pins)) {
    __asm__("pause");
  }
}

void usage_reap(struct process *parent, struct process *child) {
  atomic_fetch_add_u64(&parent->reaped_cpu_us,
                       atomic_load_u64(&child->cpu_us) +
                           atomic_load_u64(&child->reaped_cpu_us));
}

WARN_UNUSED err_t usage_process_self(int alloc_od, struct ubuf out_od) {
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  struct object *obj = object_allocate(alloc, OBJECT_TYPE_PROCESS);
  if (!obj) {
    return ERROR_NO_MEMORY;
  }
  struct process *self = get_current_task()->process;
  process_hold(self);
  obj->as.process.process = self;
  obj->as.process.rights = PROCESS_RIGHTS_ALL;
  return task_od_publish(alloc, obj, out_od);
}

WARN_UNUSED err_t usage_process_mint(int od, u32 rights, int alloc_od,
                                     struct ubuf out_od) {
  if (rights & ~PROCESS_RIGHTS_ALL) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct object *from;
  GET_OD(od, &from);
  if (OBJECT_TYPE_PROCESS != from->type) {
    return ERROR_NOT_A_PROCESS;
  }
  u32 held = __atomic_load_n(&from->as.process.rights, __ATOMIC_ACQUIRE);
  if (rights & ~held) {
    return ERROR_PERMISSION_DENIED;
  }
  // NULL while task_fork() is still filling in its handle.
  struct process *target =
      __atomic_load_n(&from->as.process.process, __ATOMIC_RELAXED);
  if (!target) {
    return ERROR_NOT_A_PROCESS;
  }

  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  struct object *obj = object_allocate(alloc, OBJECT_TYPE_PROCESS);
  if (!obj) {
    return ERROR_NO_MEMORY;
  }
  process_hold(target);
  obj->as.process.process = target;
  obj->as.process.rights = rights;
  return task_od_publish(alloc, obj, out_od);
}

// Held even once it has exited, so a handle names it until it is reaped.
static WARN_UNUSED err_t descendant_hold(struct process *root, u64 pid,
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

WARN_UNUSED err_t usage_process_from_pid(int od, i64 pid, int alloc_od,
                                         struct ubuf out_od) {
  if (pid <= 0) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct process *root;
  u32 rights;
  if (OD_SELF == od) {
    root = get_current_task()->process;
    rights = PROCESS_RIGHTS_ALL;
  } else {
    struct object *from;
    GET_OD(od, &from);
    if (OBJECT_TYPE_PROCESS != from->type) {
      return ERROR_NOT_A_PROCESS;
    }
    rights = __atomic_load_n(&from->as.process.rights, __ATOMIC_ACQUIRE);
    // NULL while task_fork() is still filling in its handle.
    root = __atomic_load_n(&from->as.process.process, __ATOMIC_RELAXED);
    if (!root) {
      return ERROR_NOT_A_PROCESS;
    }
  }

  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  struct process *target;
  TRY(descendant_hold(root, (u64)pid, &target));
  struct object *obj = object_allocate(alloc, OBJECT_TYPE_PROCESS);
  if (!obj) {
    process_release(target);
    return ERROR_NO_MEMORY;
  }
  obj->as.process.process = target;
  obj->as.process.rights = rights;
  return task_od_publish(alloc, obj, out_od);
}

WARN_UNUSED err_t usage_process_pid(int od, struct ubuf out_pid) {
  if (OD_SELF == od) {
    u64 pid = get_current_task()->process->pid;
    return UBUF_PUT(out_pid, pid);
  }
  struct object *obj;
  GET_OD(od, &obj);
  if (OBJECT_TYPE_PROCESS != obj->type) {
    return ERROR_NOT_A_PROCESS;
  }
  if (!(obj->as.process.rights & PROCESS_RIGHT_INSPECT)) {
    return ERROR_PERMISSION_DENIED;
  }
  // NULL while task_fork() is still filling in its handle.
  struct process *p =
      __atomic_load_n(&obj->as.process.process, __ATOMIC_RELAXED);
  if (!p) {
    return ERROR_NOT_A_PROCESS;
  }
  u64 pid = p->pid;
  return UBUF_PUT(out_pid, pid);
}

// task_list_lock held. `out` is a kernel record.
static void fill_record(struct usage_process *out, struct process *p) {
  struct usage_process r;
  memset(&r, 0, sizeof(r));
  r.pid = p->pid;
  r.parent_pid = p->parent ? p->parent->pid : 0;
  r.cpu_us = atomic_load_u64(&p->cpu_us);
  r.reaped_cpu_us = atomic_load_u64(&p->reaped_cpu_us);
  r.state = USAGE_STATE_WAITING;
  if (p->is_dead) {
    r.state = USAGE_STATE_DEAD;
  } else {
    for (struct task *t = p->threads; t; t = t->thread_next) {
      if (t->in_use && !t->is_dead) {
        r.state = USAGE_STATE_RUNNING;
      }
    }
  }
  size_t name_len = p->program_name.length;
  if (name_len > USAGE_NAME_MAX) {
    name_len = USAGE_NAME_MAX;
  }
  memcpy(r.name, p->program_name.s, name_len);
  r.name_length = (u32)name_len;
  memcpy(out, &r, sizeof(r));
}

// Gathered into a kernel copy under task_list_lock and copied out after it,
// so no copy to user memory runs under the scheduler's lock.
WARN_UNUSED err_t usage_process_snapshot(int od, struct ubuf buf, u64 capacity,
                                         struct ubuf out_total, int alloc_od) {
  if (capacity > USAGE_SNAPSHOT_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct object *obj;
  GET_OD(od, &obj);
  if (OBJECT_TYPE_PROCESS != obj->type) {
    return ERROR_NOT_A_PROCESS;
  }
  if (!(obj->as.process.rights & PROCESS_RIGHT_INSPECT)) {
    return ERROR_PERMISSION_DENIED;
  }
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));

  // NULL while task_fork() is still filling in its handle.
  struct process *root =
      __atomic_load_n(&obj->as.process.process, __ATOMIC_RELAXED);
  if (!root) {
    return ERROR_NOT_A_PROCESS;
  }
  struct usage_process *records = NULL;
  u64 room = 0;
  u64 total;
  for (;;) {
    total = 0;
    ticket_lock_acquire(&task_list_lock);
    if (root->reaped) {
      ticket_lock_release(&task_list_lock);
      kfree(records);
      return ERROR_NOT_A_PROCESS;
    }
    for (struct process *p = process_head; p; p = p->next) {
      if (!process_is_descendant(p, root)) {
        continue;
      }
      if (total < room) {
        fill_record(&records[total], p);
      }
      total++;
    }
    ticket_lock_release(&task_list_lock);
    u64 want = total < capacity ? total : capacity;
    if (want <= room) {
      break;
    }
    kfree(records);
    room = want;
    if (!(records = kmalloc_from(alloc, room * sizeof(*records)))) {
      return ERROR_NO_MEMORY;
    }
  }

  u64 filled = total < capacity ? total : capacity;
  for (u64 i = 0; i < filled; i++) {
    struct mmu_user_frame_counts counts = {0};
    struct process *target = NULL;
    ticket_lock_acquire(&task_list_lock);
    if (root->reaped) {
      ticket_lock_release(&task_list_lock);
      break;
    }
    for (struct process *p = process_head; p; p = p->next) {
      if (p->pid == records[i].pid) {
        if (process_is_descendant(p, root)) {
          target = p;
          atomic_fetch_add_u32(&p->directory_pins, 1);
        }
        break;
      }
    }
    ticket_lock_release(&task_list_lock);
    if (target) {
      mmu_count_user_frames(target->directory, &counts);
      atomic_fetch_sub_u32(&target->directory_pins, 1);
    }
    records[i].private_frames = counts.private_frames;
    records[i].shared_frames = counts.shared_frames;
    records[i].virtual_pages = counts.virtual_pages;
  }

  err_t e = copyout(buf, records, filled * sizeof(*records));
  kfree(records);
  TRY(e);
  return UBUF_PUT(out_total, total);
}

WARN_UNUSED struct object *
usage_system_info_object_create(struct object *alloc) {
  return object_allocate(alloc, OBJECT_TYPE_SYSTEM_INFO);
}

WARN_UNUSED err_t usage_system(int od, struct ubuf out) {
  struct object *obj;
  GET_OD(od, &obj);
  if (OBJECT_TYPE_SYSTEM_INFO != obj->type) {
    return ERROR_INVALID_OD;
  }

  struct usage_system r;
  memset(&r, 0, sizeof(r));
  r.uptime_us = timer_get_us();
  for (u64 c = 0; c < USAGE_MAX_CORES; c++) {
    if (0 != core_stamp_us[c]) {
      r.cores_online |= (u64)1 << c;
    }
    r.core_busy_us[c] = core_busy_us[c];
    r.core_idle_us[c] = core_idle_us[c];
  }
  r.total_frames = frame_count_total();
  r.free_frames = frame_count_free();
  kheap_stats(&r.kheap_pages, &r.kheap_extents);
  r.page_table_bytes = mmu_pt_meta_held_bytes();
  r.frame_owner_bytes = frame_owner_bytes();
  r.live_objects = object_live_count();

  ticket_lock_acquire(&task_list_lock);
  for (struct task *t = task_head; t; t = t->next) {
    r.task_count++;
  }
  ticket_lock_release(&task_list_lock);

  return UBUF_PUT(out, r);
}

#define LOG_CHUNK 256

WARN_UNUSED err_t usage_system_log(int od, u64 position, struct ubuf buf,
                                   struct ubuf out) {
  struct object *obj;
  GET_OD(od, &obj);
  if (OBJECT_TYPE_SYSTEM_INFO != obj->type) {
    return ERROR_INVALID_OD;
  }
  // In chunks through a kernel buffer; the span is where the first chunk
  // started and how much followed it without a gap.
  struct usage_log_span span = {.position = position, .length = 0};
  char chunk[LOG_CHUNK];
  for (u64 done = 0; done < buf.length;) {
    u64 want = buf.length - done < LOG_CHUNK ? buf.length - done : LOG_CHUNK;
    u64 at, got;
    serial_history_read(span.position + done, chunk, want, &at, &got);
    if (0 == done) {
      span.position = at;
    } else if (at != span.position + done) {
      break;
    }
    struct ubuf part;
    TRY(ubuf_slice(buf, done, got, &part));
    TRY(copyout(part, chunk, got));
    done += got;
    span.length = done;
    if (got < want) {
      break;
    }
  }
  return UBUF_PUT(out, span);
}
