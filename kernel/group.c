// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <atomic.h>
#include <group.h>
#include <lock.h>
#include <object.h>
#include <sys/usage.h>
#include <syscalls.h>
#include <task.h>

// Taken before death_lock and task_list_lock, never under either.
static lock_t group_lock;

// group_lock held. The caller owns the returned group's reference.
static struct object *unlink_member(struct process *p) {
  struct object *g = p->group;
  if (!g) {
    return NULL;
  }
  if (p->group_prev) {
    p->group_prev->group_next = p->group_next;
  } else {
    g->as.group.members = p->group_next;
  }
  if (p->group_next) {
    p->group_next->group_prev = p->group_prev;
  }
  p->group = NULL;
  p->group_next = NULL;
  p->group_prev = NULL;
  return g;
}

// group_lock held.
static void link_member(struct process *p, struct object *g) {
  atomic_fetch_add_u32(&g->references, 1);
  p->group = g;
  p->group_prev = NULL;
  p->group_next = g->as.group.members;
  if (p->group_next) {
    p->group_next->group_prev = p;
  }
  g->as.group.members = p;
}

static WARN_UNUSED err_t resolve_process(int od, u32 rights,
                                         struct process **out) {
  if (OD_SELF == od) {
    *out = get_current_task()->process;
    return ERROR_SUCCESS;
  }
  struct object *obj;
  GET_OD(od, &obj);
  if (OBJECT_TYPE_PROCESS != obj->type) {
    return ERROR_NOT_A_PROCESS;
  }
  u32 held = __atomic_load_n(&obj->as.process.rights, __ATOMIC_ACQUIRE);
  if (rights != (held & rights)) {
    return ERROR_PERMISSION_DENIED;
  }
  // NULL while task_fork() is still filling in its handle.
  struct process *p =
      __atomic_load_n(&obj->as.process.process, __ATOMIC_RELAXED);
  if (!p) {
    return ERROR_NOT_A_PROCESS;
  }
  *out = p;
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t group_create(int alloc_od, struct ubuf out_od) {
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  struct object *obj = object_allocate(alloc, OBJECT_TYPE_PROCESS_GROUP);
  if (!obj) {
    return ERROR_NO_MEMORY;
  }
  obj->as.group.members = NULL;
  return task_od_publish(alloc, obj, out_od);
}

// SIGNAL too: joining lets the group's holders signal the process.
WARN_UNUSED err_t group_attach(int group_od, int process_od) {
  struct object *g;
  GET_OD(group_od, &g);
  if (OBJECT_TYPE_PROCESS_GROUP != g->type) {
    return ERROR_NOT_A_GROUP;
  }
  struct process *p;
  TRY(resolve_process(process_od, PROCESS_RIGHT_GROUPING | PROCESS_RIGHT_SIGNAL,
                      &p));
  err_t e = ERROR_SUCCESS;
  struct object *left = NULL;
  lock_acquire(&group_lock);
  if (p->group_sealed) {
    e = ERROR_TASK_NOT_FOUND;
  } else if (p->group != g) {
    left = unlink_member(p);
    link_member(p, g);
  }
  lock_release(&group_lock);
  if (left) {
    object_release(left);
  }
  return e;
}

WARN_UNUSED err_t group_detach(int process_od) {
  struct process *p;
  TRY(resolve_process(process_od, PROCESS_RIGHT_GROUPING, &p));
  lock_acquire(&group_lock);
  struct object *left = unlink_member(p);
  lock_release(&group_lock);
  if (left) {
    object_release(left);
  }
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t group_self(int alloc_od, struct ubuf out_od) {
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  struct process *self = get_current_task()->process;
  lock_acquire(&group_lock);
  struct object *g = self->group;
  if (g) {
    atomic_fetch_add_u32(&g->references, 1);
  }
  lock_release(&group_lock);
  if (!g) {
    return ERROR_NO_GROUP;
  }
  return task_od_publish(alloc, g, out_od);
}

WARN_UNUSED err_t group_signal(struct object *group, u64 signo) {
  err_t e = ERROR_TASK_NOT_FOUND;
  lock_acquire(&group_lock);
  for (struct process *p = group->as.group.members; p; p = p->group_next) {
    e = ERROR_SUCCESS;
    if (0 != signo) {
      UNUSED(process_signal_send(p, signo));
    }
  }
  lock_release(&group_lock);
  return e;
}

void group_inherit(struct process *parent, struct process *child) {
  lock_acquire(&group_lock);
  if (parent->group) {
    link_member(child, parent->group);
  }
  lock_release(&group_lock);
}

void group_leave_for_good(struct process *p) {
  lock_acquire(&group_lock);
  struct object *left = unlink_member(p);
  p->group_sealed = true;
  lock_release(&group_lock);
  if (left) {
    object_release(left);
  }
}
