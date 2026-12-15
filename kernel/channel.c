// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <atomic.h>
#include <channel.h>
#include <error.h>
#include <kmalloc.h>
#include <lock.h>
#include <log.h>
#include <mmu.h>
#include <object.h>
#include <string.h>
#include <syscalls.h>
#include <task.h>

// One allocation of queue_cost(): `objects` is followed by `length` payload
// bytes. Each object holds a reference from the send that queued it. A recv
// hands it to the receiver or closes it; a teardown closes it.
struct ipc_message {
  struct ipc_message *next;
  u32 length;
  u32 object_count;
  struct object *objects[];
};

static u8 *message_payload(struct ipc_message *m) {
  return (u8 *)(m->objects + m->object_count);
}

struct ipc_queue {
  // Node headers as well as payloads, so IPC_QUEUE_CAPACITY bounds what
  // the queue costs rather than what it carries.
  size_t used;
  // OBJECT_TYPE_CHANNEL_READERs across all queued messages; would_cycle()
  // reads it, so every append and pop keeps it exact.
  u32 readers;
  struct ipc_message *head;
  struct ipc_message *tail;
};

static void queue_init(struct ipc_queue *q) {
  q->used = 0;
  q->readers = 0;
  q->head = NULL;
  q->tail = NULL;
}

// The capacity check and `used` must agree, so neither computes this
// itself.
static size_t queue_cost(size_t length, u32 object_count) {
  return sizeof(struct ipc_message) + object_count * sizeof(struct object *) +
         length;
}

static u32 count_readers(struct object *const *objects, u32 object_count) {
  u32 n = 0;
  for (u32 i = 0; i < object_count; i++) {
    n += OBJECT_TYPE_CHANNEL_READER == objects[i]->type;
  }
  return n;
}

// Links nothing until the payload is copied, so a failure queues nothing.
static WARN_UNUSED err_t queue_append(struct ipc_queue *q, struct object *alloc,
                                      struct ubuf payload,
                                      struct object *const *objects,
                                      u32 object_count) {
  size_t length = payload.length;
  struct ipc_message *m = kmalloc_from(alloc, queue_cost(length, object_count));
  if (!m) {
    return ERROR_NO_MEMORY;
  }
  m->next = NULL;
  m->length = (u32)length;
  m->object_count = object_count;
  // Before any reference is taken, so a failure has only `m` to free, and
  // after object_count, which places the payload.
  err_t e;
  if (ERROR_SUCCESS != (e = copyin(message_payload(m), payload, length))) {
    kfree(m);
    return e;
  }
  for (u32 i = 0; i < object_count; i++) {
    // Atomic: the object may already be shared with another task, and
    // c->lock has no relationship to its refcount.
    atomic_fetch_add_u32(&objects[i]->references, 1);
    m->objects[i] = objects[i];
  }
  if (q->tail) {
    q->tail->next = m;
  } else {
    q->head = m;
  }
  q->tail = m;
  q->used += queue_cost(length, object_count);
  q->readers += count_readers(objects, object_count);
  return ERROR_SUCCESS;
}

// The caller owns the returned node and frees it.
static struct ipc_message *queue_pop(struct ipc_queue *q) {
  struct ipc_message *m = q->head;
  if (!m) {
    return NULL;
  }
  q->head = m->next;
  if (!q->head) {
    q->tail = NULL;
  }
  q->used -= queue_cost(m->length, m->object_count);
  q->readers -= count_readers(m->objects, m->object_count);
  m->next = NULL;
  return m;
}

static void queue_free(struct ipc_queue *q) {
  struct ipc_message *m = q->head;
  while (m) {
    struct ipc_message *next = m->next;
    for (u32 i = 0; i < m->object_count; i++) {
      object_release(m->objects[i]);
    }
    kfree(m);
    m = next;
  }
  queue_init(q);
}

// One reader end and one writer end, one queue flowing writer to reader.
struct channel {
  lock_t lock;
  int references;

  // Pays for struct channel and every queued message, with a reference
  // held.
  struct object *allocator;

  struct ipc_queue queue;

  // The two ends, freed with the channel. An end is linked while its type
  // is still a channel end's; channel_close() unlinks it under c->lock.
  _Alignas(struct object) u8 reader_storage[OBJECT_SIZE(channel)];
  _Alignas(struct object) u8 writer_storage[OBJECT_SIZE(channel)];
};

// Past 160 the next slab class is 256.
_Static_assert(sizeof(struct channel) <= 160,
               "struct channel no longer fits the 160-byte slab class");

static struct object *reader_end(struct channel *c) {
  return (struct object *)c->reader_storage;
}

static struct object *writer_end(struct channel *c) {
  return (struct object *)c->writer_storage;
}

// Under c->lock. NULL once channel_close() has unlinked the end.
static struct object *channel_reader(struct channel *c) {
  return (OBJECT_TYPE_CHANNEL_READER == reader_end(c)->type) ? reader_end(c)
                                                             : NULL;
}

static struct object *channel_writer(struct channel *c) {
  return (OBJECT_TYPE_CHANNEL_WRITER == writer_end(c)->type) ? writer_end(c)
                                                             : NULL;
}

struct object *channel_allocator(struct object *obj) {
  if (OBJECT_TYPE_CHANNEL_READER != obj->type &&
      OBJECT_TYPE_CHANNEL_WRITER != obj->type) {
    return NULL;
  }
  return obj->as.channel.c->allocator;
}

static void channel_free(struct channel *c) {
  lock_acquire(&c->lock);
  sa_assert_check(0 != atomic_load_i32(&c->references));
  int prior = atomic_fetch_sub_i32(&c->references, 1);
  if (1 != prior) {
    lock_release(&c->lock);
    return;
  }

  queue_free(&c->queue);

  // Released after the kfree: it can take alloc_tree_lock, which must not
  // nest inside c->lock.
  struct object *alloc = c->allocator;
  kfree(c);
  alloc_release(alloc);
}

void channel_close(struct object *obj) {
  struct channel *c = obj->as.channel.c;

  // Under c->lock: a peer mid-IPC reads whether this end is linked.
  lock_acquire(&c->lock);
  struct object *other;
  struct ipc_queue unread;
  queue_init(&unread);
  if (obj == reader_end(c)) {
    other = channel_writer(c);
    unread = c->queue;
    queue_init(&c->queue);
  } else {
    other = channel_reader(c);
  }
  obj->type = OBJECT_TYPE_NONE;
  // No pin: `other` lives in the channel, and its own release unlinks it
  // under c->lock.
  if (other) {
    object_notify_is_closed(other);
  }
  lock_release(&c->lock);

  // Outside c->lock: a queued object can be this channel's own writer.
  queue_free(&unread);
}

void channel_release(struct object *obj) {
  channel_free(obj->as.channel.c);
}

static void channel_notify_after_append(struct channel *c) {
  struct object *reader = channel_reader(c);
  struct object *writer = channel_writer(c);
  if (reader) {
    object_notify_can_read(reader, c->queue.used > 0);
  }
  if (writer) {
    object_notify_can_write(writer, c->queue.used < IPC_QUEUE_CAPACITY);
  }
}

static void channel_notify_after_consume(struct channel *c) {
  struct object *reader = channel_reader(c);
  struct object *writer = channel_writer(c);
  if (writer) {
    object_notify_can_write(writer, c->queue.used < IPC_QUEUE_CAPACITY);
  }
  if (reader) {
    object_notify_can_read(reader, c->queue.used > 0);
  }
}

static WARN_UNUSED err_t channel_enqueue(struct channel *c, struct ubuf buffer,
                                         struct object *const *objects,
                                         u32 object_count, size_t *rc);

// Held from would_cycle() through the append, by every send carrying a
// reader, so two sends cannot each pass the check and close a cycle together.
static lock_t channel_flight_lock;

// The send that closes a cycle always carries a reader holding a reader.
static bool would_cycle(struct channel *c, struct object *const *objects,
                        u32 object_count) {
  for (u32 i = 0; i < object_count; i++) {
    if (OBJECT_TYPE_CHANNEL_READER != objects[i]->type) {
      continue;
    }
    struct channel *x = objects[i]->as.channel.c;
    lock_acquire(&x->lock);
    u32 held = x->queue.readers;
    lock_release(&x->lock);
    if (x == c || 0 != held) {
      struct process *p = get_current_task()->process;
      char name_buffer[PROCESS_NAME_MAX];
      struct sv name = process_name_copy(p, name_buffer);
      klog(LOG_NOTE, "%.*s (pid %llu): ipc_send refused a reader %s",
           (int)name.length, name.s, (unsigned long long)p->pid,
           x == c ? "over its own channel" : "with readers queued in it");
      return true;
    }
  }
  return false;
}

WARN_UNUSED err_t channel_ipc_send(struct object *obj, struct ubuf buffer,
                                   struct object *const *objects,
                                   u32 object_count, size_t *rc) {
  size_t length = buffer.length;
  if (length > IPC_MAX_MSG_SIZE || object_count > IPC_MAX_ODS) {
    return ERROR_IPC_MESSAGE_TOO_LARGE;
  }

  struct channel *c = obj->as.channel.c;
  sa_assert_check(obj == writer_end(c));

  if (0 == count_readers(objects, object_count)) {
    return channel_enqueue(c, buffer, objects, object_count, rc);
  }
  lock_acquire(&channel_flight_lock);
  if (would_cycle(c, objects, object_count)) {
    lock_release(&channel_flight_lock);
    return ERROR_IPC_WOULD_CYCLE;
  }
  err_t e = channel_enqueue(c, buffer, objects, object_count, rc);
  lock_release(&channel_flight_lock);
  return e;
}

static WARN_UNUSED err_t channel_enqueue(struct channel *c, struct ubuf buffer,
                                         struct object *const *objects,
                                         u32 object_count, size_t *rc) {
  size_t length = buffer.length;
  lock_acquire(&c->lock);

  if (!channel_reader(c)) {
    lock_release(&c->lock);
    return ERROR_IPC_CHANNEL_CLOSED;
  }

  struct ipc_queue *q = &c->queue;
  if (queue_cost(length, object_count) > IPC_QUEUE_CAPACITY - q->used) {
    lock_release(&c->lock);
    ASSIGN_PTR(rc, 0);
    return ERROR_WRITE_WOULD_BLOCK;
  }

  err_t append_err =
      queue_append(q, c->allocator, buffer, objects, object_count);
  if (ERROR_SUCCESS != append_err) {
    lock_release(&c->lock);
    return append_err;
  }

  channel_notify_after_append(c);

  lock_release(&c->lock);

  ASSIGN_PTR(rc, length);
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t channel_ipc_recv(struct object *obj, struct ubuf buffer,
                                   size_t *rc, struct object **out_objects,
                                   u32 capacity, u32 *out_count) {
  struct channel *c = obj->as.channel.c;
  sa_assert_check(obj == reader_end(c));

  lock_acquire(&c->lock);

  struct ipc_queue *q = &c->queue;
  struct ipc_message *m = q->head;
  if (!m) {
    // Under c->lock: a send and the writer's close can both land after the
    // release, and the close would then read as one with nothing queued.
    err_t empty =
        channel_writer(c) ? ERROR_READ_WOULD_BLOCK : ERROR_IPC_CHANNEL_CLOSED;
    lock_release(&c->lock);
    ASSIGN_PTR(rc, 0);
    return empty;
  }

  if (m->length > buffer.length) {
    lock_release(&c->lock);
    return ERROR_BUFFER_TOO_SMALL;
  }

  // Before the pop: a refusal has to leave the message queued.
  err_t copied = copyout(buffer, message_payload(m), m->length);
  if (ERROR_SUCCESS != copied) {
    lock_release(&c->lock);
    return copied;
  }
  UNUSED(queue_pop(q));

  channel_notify_after_consume(c);

  lock_release(&c->lock);

  // After the release: the last reference to an attached object can be
  // this channel's own writer, whose close takes c->lock.
  for (u32 i = 0; i < m->object_count; i++) {
    if (i < capacity) {
      out_objects[i] = m->objects[i];
    } else {
      object_release(m->objects[i]);
    }
  }
  ASSIGN_PTR(rc, m->length);
  ASSIGN_PTR(out_count, m->object_count);
  kfree(m);

  return ERROR_SUCCESS;
}

static struct object *channel_end(struct channel *c, struct object *obj,
                                  enum object_type type) {
  object_init(obj, type);
  obj->as.channel.c = c;
  object_set_timeout(obj, OBJECT_DEFAULT_TIMEOUT);
  return obj;
}

WARN_UNUSED err_t channel_object_create(struct object *alloc,
                                        struct object **out_reader,
                                        struct object **out_writer) {
  sa_assert_check(alloc);

  struct channel *c = kmalloc_from(alloc, sizeof(*c));
  if (!c) {
    return ERROR_NO_MEMORY;
  }

  c->allocator = alloc;
  alloc_hold(alloc);
  lock_init(&c->lock);
  queue_init(&c->queue);
  struct object *reader =
      channel_end(c, reader_end(c), OBJECT_TYPE_CHANNEL_READER);
  struct object *writer =
      channel_end(c, writer_end(c), OBJECT_TYPE_CHANNEL_WRITER);
  // No listener can exist yet, so there is no notify to drive.
  writer->ready.can_write = true;
  atomic_store_i32(&c->references, 2);

  *out_reader = reader;
  *out_writer = writer;
  return ERROR_SUCCESS;
}
