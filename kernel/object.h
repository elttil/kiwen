// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef OBJECT_H
#define OBJECT_H
#include <dirent.h>
#include <error.h>
#include <kpoll.h>
#include <lock.h>
#include <stdbool.h>
#include <stddef.h>
#include <sv.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <syscalls.h>
#include <ubuf.h>

struct task;
struct task_anchor;
struct process;
struct pci_function;

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

// A switch on this names every value (-Wswitch-enum) and panics in default:.
enum __attribute__((packed)) object_type {
  OBJECT_TYPE_NONE = 0,
  OBJECT_TYPE_CHANNEL_READER,
  OBJECT_TYPE_CHANNEL_WRITER,
  OBJECT_TYPE_KPOLL,
  OBJECT_TYPE_IO_PORT,
  OBJECT_TYPE_DMA,
  OBJECT_TYPE_DMA_MAP,
  OBJECT_TYPE_MMIO,
  OBJECT_TYPE_IRQ,
  OBJECT_TYPE_FRAMEBUFFER,
  OBJECT_TYPE_PROCESS,
  OBJECT_TYPE_ALLOCATOR,
  OBJECT_TYPE_SYSTEM_INFO,
  OBJECT_TYPE_PCI_BUS,
  // At most one is live per function, so its last release is the device's
  // teardown.
  OBJECT_TYPE_PCI_FUNCTION,
  OBJECT_TYPE_SHM,
  OBJECT_TYPE_THREAD,
  OBJECT_TYPE_PROCESS_GROUP,
  OBJECT_TYPE_ADJTIME,
  OBJECT_TYPE_SERIAL,
};

// enum alloc_tier and ALLOC_NO_LIMIT live in syscalls.h: userland names
// them too, to mint an allocator for a child.

struct object_readiness {
  bool can_read;
  bool can_write;
  bool is_closed;
};

// A channel end's timeout until IPC_CONTROL_SET_TIMEOUT changes it: how long
// a blocking ipc_send/ipc_recv waits before the call gives up with
// ERROR_TIMEOUT. Blocking means waiting until it can complete, as POSIX has
// it.
#define OBJECT_DEFAULT_TIMEOUT TIMEOUT_IPC_FOREVER
// as.channel.timeout_ms for TIMEOUT_IPC_FOREVER.
#define OBJECT_TIMEOUT_FOREVER_MS UINT32_MAX

struct object {
  enum object_type type;
  struct object_readiness ready;
  u32 references;

  lock_t listeners_lock;
  // Tasks blocked on this object through wait.obj, which have no listener,
  // and one of them. Both under listeners_lock.
  u32 waiters;
  struct task *waiter;
  // Inline slot for the common single-listener case; `listeners` is allocated
  // only when a second concurrent listener attaches. Both under listeners_lock.
  struct listener *inline_listener;
  struct list_listener_ctx *listeners;

  // Last: an object is allocated only up to its own type's member, see
  // OBJECT_SIZE().
  //
  // `device` on io_port, dma, mmio and irq is the OBJECT_TYPE_PCI_FUNCTION
  // it was derived from, with a reference held, or NULL.
  union {
    struct {
      struct channel *c;
      u32 timeout_ms;
    } channel;
    struct kpoll kpoll;
    struct {
      u16 base;
      // Size of the range in bytes of I/O space. A single-port mint
      // (io_port_object_create) sets this to its own width, so a width-4 port
      // legitimately covers the 4 bytes it addresses.
      u16 count;
      // Fixed width for io_port_read/write, which address `base`
      // directly. Zero for a range mint, whose accesses must carry
      // their own offset and width (io_port_read_at/write_at).
      u8 width; // 1, 2, or 4 bytes, or 0 for range-only.
      struct object *device;
    } io_port;
    struct {
      paddr_t physical;
      size_t size;
      struct object *device;
      u64 device_address; // where `device` reaches it
    } dma;
    struct {
      // Held, so its frames outlive the device's reach of them.
      struct object *shm;
      struct object *device;
      // Where `device` reaches the first page when a unit translates for
      // it, and the bytes mapped from there.
      u64 device_address;
      u64 size;
    } dma_map;
    struct {
      u64 pages;
      // Physical frame per page index, 0 until that page is first
      // mapped. Read or grown only under `lock`: growing moves it.
      paddr_t *frames;
      u64 capacity;
      struct object *allocator;
      lock_t lock;
    } shm;
    struct {
      paddr_t physical;
      size_t size;
      struct object *device;
    } mmio;
    struct {
      u8 vector;
      struct object *device;
    } irq;
    struct {
      struct pci_function *function;
      u8 write_level; // enum pci_write_level
    } pci;
    struct display_info *framebuffer;
    // Minted by task_fork() when the caller asks for one, and the only way
    // to waitod() on a specific child or signal it. The child never
    // inherits one: fork() clones the parent's od table before the install.
    // Holds a reference, so `process` outlives its reap.
    struct {
      struct process *process;
      u32 rights; // PROCESS_RIGHT_*, sys/usage.h
    } process;
    // Linked through struct process's group_next, under group_lock.
    struct {
      struct process *members;
    } group;
    // `anchor` stops naming the task once it is freed; `process` is held.
    struct {
      struct task_anchor *anchor;
      struct process *process;
      u64 tid;
      u8 exit_code; // valid once ready.is_closed
    } thread;
    struct {
      enum alloc_tier tier;
      // In frames, the frame allocator's unit. `usage` counts the frames
      // charged to this allocator and to every allocator minted below it,
      // so `limit` bounds the whole subtree. Both guarded by frame_lock -
      // frame.c is the only accessor once the allocator is minted.
      u64 limit;
      u64 usage;
      // The allocator this one was minted from, with a reference held, so
      // every ancestor a charge walks through is alive. NULL only on
      // kernel_allocator, which has nothing above it.
      struct object *minter;
      // Set once the last reference is gone, so nothing will charge it
      // again. The object is freed once `usage` reaches 0 as well, by
      // alloc_reap() through `dead_next`. Guarded by frame_lock.
      bool closed;
      struct object *dead_next;
      // What ALLOC_TIER_RESERVED means: `reserve_frames` frames from
      // `reserve_base`, taken out of the frame allocator at mint and held
      // until a reduce gives back their idle end or this object is closed,
      // with one bit per frame in
      // `reserve_bits` saying which are handed out. `reserve_bits` is NULL
      // on a best-effort allocator and on a closed reserve, and testing it
      // is what tells the frame allocator which pool to draw from. Guarded
      // by frame_lock - frame.c's reserve helpers are the only accessors.
      paddr_t reserve_base;
      u64 *reserve_bits;
      u64 reserve_frames;
      // This allocator's kernel heap, created on its first kernel
      // allocation. Its slab pages are charged to this allocator, so it
      // outlives the close until the last object in it is freed. Opaque
      // here; kheap.c is the only accessor.
      struct kheap *kheap;
    } allocator;
  } as;
};

// Live objects kernel-wide; for the memory census.
u64 object_live_count(void);

// The kernel's own allocator, at the top of the tree: every other one is
// minted from it, and it is never released.
extern struct object kernel_allocator;

// Bytes an object whose type uses `member` of `as` occupies.
#define OBJECT_SIZE(member)                                                    \
  (offsetof(struct object, as) + sizeof(((struct object *)0)->as.member))

WARN_UNUSED struct object *object_allocate(struct object *alloc,
                                           enum object_type type);
// `obj` lives inside another allocation: object_release() must not kfree()
// its type.
void object_init(struct object *obj, enum object_type type);
// A channel end's timeout in ns, rounded up to whole ms. Anything else has
// none and ignores it.
void object_set_timeout(struct object *obj, u64 ns);
u64 object_timeout(const struct object *obj);
void object_release(struct object *obj);
WARN_UNUSED bool object_try_pin(struct object *obj);
// A pin is an ordinary reference, so dropping one is object_release().
static inline void object_unpin(struct object *obj) {
  object_release(obj);
}
void object_notify_listeners(struct object *obj);
void object_add_waiter(struct object *obj, struct task *t);
void object_remove_waiter(struct object *obj, struct task *t);
void object_notify_can_read(struct object *obj, bool can_read);
void object_notify_can_write(struct object *obj, bool can_write);
void object_notify_is_closed(struct object *obj);
// `alloc` pays if obj's listener list has to grow. Does not notify: the
// caller calls object_notify_listeners() once it holds no kpoll->lock.
WARN_UNUSED err_t object_add_listener(struct object *obj,
                                      struct listener *listener,
                                      struct object *alloc);
// `timeout` is in-out, in ns: the wait allowed going in, what is left coming
// out.
WARN_UNUSED err_t object_ipc_send(struct object *obj, struct ubuf buffer,
                                  struct object *const *objects,
                                  u32 object_count, size_t *rc, u64 *timeout);
WARN_UNUSED err_t object_ipc_recv(struct object *obj, struct ubuf buffer,
                                  size_t *rc, struct object **out_objects,
                                  u32 capacity, u32 *out_count, u64 *timeout);
WARN_UNUSED err_t object_mmap(struct object *obj, void *addr, size_t length,
                              int prot, int flags, size_t offset,
                              size_t *out_mapped, void **out,
                              struct object *payer);

#endif // OBJECT_H
