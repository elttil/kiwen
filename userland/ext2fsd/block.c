// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include "block.h"

#include <async_fs.h>
#include <errno.h>
#include <log.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"

#define LOG(fmt, ...) logmsg("ext2fsd", fmt, ##__VA_ARGS__)

// Reads are frequent enough that logging them perturbs timing.
#define BLOCK_FETCH_DIAG_LOGGING 0

#define BLOCK_SIZE_MAX 4096

// Every pool, so a reply od can be traced to the pool that sent it.
static struct block_pool *pools;

// A step is one call of a request's step function, or one part of a long
// one. A step first fetches every block it needs, and only once all are
// cached changes any, so a step that has to wait has changed nothing. A
// block a step fetched stays cached until the next step begins:
// slot_claim() never takes it.
static u64 step_id = 1;

void block_step(void) {
  step_id++;
}

// --- Write-backs. ---

// Blocking; for a write that cannot be sent without waiting.
static bool dev_write(struct block_pool *p, const void *buf, size_t length,
                      size_t offset) {
  const u8 *at = buf;
  for (; length > 0;) {
    size_t chunk = length > FS_DATA_MAX ? FS_DATA_MAX : length;
    ssize_t n = pwrite(p->dev, at, chunk, (off_t)offset);
    if (n < 0) {
      LOG("write at %lu failed: %s (errno %d)\n", (unsigned long)offset,
          strerror(errno), errno);
      return false;
    }
    if ((ssize_t)chunk != n) {
      LOG("write at %lu: wrote %ld of %lu bytes\n", (unsigned long)offset,
          (long)n, (unsigned long)chunk);
      return false;
    }
    at += chunk;
    offset += chunk;
    length -= chunk;
  }
  return true;
}

static void write_collect(struct block_pool *p, int reply_od, u32 block_num) {
  if (pwrite_result(reply_od) < 0) {
    // Unrecoverable: the slot that held these bytes belongs to another
    // block by now.
    p->write_failures++;
    LOG("write-back of block %u failed: %s (errno %d), %u total\n", block_num,
        strerror(errno), errno, p->write_failures);
  }
}

static void on_write_done(int od) {
  for (struct block_pool *p = pools; p; p = p->next) {
    for (int i = 0; i < BLOCK_WRITE_MAX; i++) {
      struct block_write *w = &p->write[i];
      if (!w->in_use) {
        continue;
      }
      if (w->reply_od != od) {
        continue;
      }
      w->in_use = false;
      write_collect(p, od, w->block_num);
      // A sync may have been waiting for it.
      ext2fsd_pump();
      return;
    }
  }
  // Watched only while a slot holds it: write_drain() unwatches before it
  // frees one.
  LOG("write-back reply od %d is in no slot\n", od);
  abort();
}

// Waits for every outstanding write of `p` to be acknowledged, releasing
// its tracking slot and its reply od.
static void write_drain(struct block_pool *p) {
  for (int i = 0; i < BLOCK_WRITE_MAX; i++) {
    struct block_write *w = &p->write[i];
    if (!w->in_use) {
      continue;
    }
    w->in_use = false;
    fs_server_unwatch_od(w->reply_od);
    write_collect(p, w->reply_od, w->block_num);
  }
}

// Hands one block to the device without waiting for it. Never drops the
// block: if there is nowhere to track the request it drains what is
// outstanding first, and failing that writes synchronously.
static bool write_submit(struct block_pool *p, u32 block_num,
                         const void *data) {
  int slot = -1;
  for (int i = 0; i < BLOCK_WRITE_MAX; i++) {
    if (!p->write[i].in_use) {
      slot = i;
      break;
    }
  }
  if (-1 == slot) {
    write_drain(p);
    slot = 0;
  }

  size_t offset = (size_t)block_num * p->block_size;
  int reply_od;
  if (-1 == pwrite_async(p->dev, data, p->block_size, offset, &reply_od)) {
    if (!dev_write(p, data, p->block_size, offset)) {
      p->write_failures++;
      return false;
    }
    return true;
  }

  // Unwatched, the reply would never be collected and its reply od would
  // leak.
  if (!fs_server_watch_od(reply_od, on_write_done)) {
    write_collect(p, reply_od, block_num);
    return true;
  }

  p->write[slot].in_use = true;
  p->write[slot].reply_od = reply_od;
  p->write[slot].block_num = block_num;
  p->write[slot].seq = p->write_seq++;
  return true;
}

// --- Slots: a hash table to find a block, an LRU list to evict one. ---

// Knuth's multiplicative hash.
static u32 bucket_of(const struct block_pool *p, u32 block_num) {
  return (block_num * 2654435761u) & p->bucket_mask;
}

static void lru_unlink(struct block_pool *p, u32 i) {
  struct block_slot *s = &p->slot[i];
  if (BLOCK_NONE != s->lru_prev) {
    p->slot[s->lru_prev].lru_next = s->lru_next;
  } else {
    p->lru_head = s->lru_next;
  }
  if (BLOCK_NONE != s->lru_next) {
    p->slot[s->lru_next].lru_prev = s->lru_prev;
  } else {
    p->lru_tail = s->lru_prev;
  }
}

static void lru_push_front(struct block_pool *p, u32 i) {
  p->slot[i].lru_prev = BLOCK_NONE;
  p->slot[i].lru_next = p->lru_head;
  if (BLOCK_NONE != p->lru_head) {
    p->slot[p->lru_head].lru_prev = i;
  } else {
    p->lru_tail = i;
  }
  p->lru_head = i;
}

static void hash_remove(struct block_pool *p, u32 i) {
  u32 *link = &p->buckets[bucket_of(p, p->slot[i].block_num)];
  for (; BLOCK_NONE != *link && *link != i;) {
    link = &p->slot[*link].hash_next;
  }
  if (*link == i) {
    *link = p->slot[i].hash_next;
  }
}

// A hit becomes the most recently used block.
static u32 slot_find(struct block_pool *p, u32 block_num) {
  for (u32 i = p->buckets[bucket_of(p, block_num)]; BLOCK_NONE != i;
       i = p->slot[i].hash_next) {
    if (p->slot[i].block_num == block_num) {
      lru_unlink(p, i);
      lru_push_front(p, i);
      return i;
    }
  }
  return BLOCK_NONE;
}

// Takes the least recently used slot the running step has not fetched,
// submitting its write-back first if it is dirty; the submit does not
// wait. The slot is invalid until slot_install() names its block.
static u32 slot_claim(struct block_pool *p) {
  u32 i = p->lru_tail;
  for (; p->slot[i].valid && step_id == p->slot[i].pinned_step;) {
    i = p->slot[i].lru_prev;
    if (BLOCK_NONE == i) {
      // A step fetches a few blocks of a pool, never all of them.
      LOG("every slot of a pool is held by one step\n");
      abort();
    }
  }
  struct block_slot *s = &p->slot[i];
  if (s->valid) {
    if (s->dirty) {
      (void)write_submit(p, s->block_num, s->data);
    }
    hash_remove(p, i);
  }
  s->valid = false;
  s->dirty = false;
  lru_unlink(p, i);
  lru_push_front(p, i);
  return i;
}

static void slot_install(struct block_pool *p, u32 i, u32 block_num) {
  struct block_slot *s = &p->slot[i];
  s->valid = true;
  s->dirty = false;
  s->block_num = block_num;
  s->pinned_step = step_id;
  u32 b = bucket_of(p, block_num);
  s->hash_next = p->buckets[b];
  p->buckets[b] = i;
}

// --- Fetches: blocks read from the device into a pool without waiting. A
// completion steps every started request again. ---

static void slot_store(struct block_pool *p, u32 block_num, const void *data) {
  // A cached copy is at least as new, and newer if dirty.
  if (BLOCK_NONE != slot_find(p, block_num)) {
    return;
  }
  u32 i = slot_claim(p);
  memcpy(p->slot[i].data, data, p->block_size);
  slot_install(p, i, block_num);
}

static bool fetch_in_flight(const struct block_pool *p, u32 block_num) {
  for (int i = 0; i < BLOCK_FETCH_MAX; i++) {
    if (!p->fetch[i].in_use) {
      continue;
    }
    if (block_num - p->fetch[i].block_num < p->fetch[i].count) {
      return true;
    }
  }
  return false;
}

static void fetch_collect(struct block_pool *p, int i) {
  struct block_fetch *f = &p->fetch[i];
  size_t n = 0;
  err_t e = pread_buf_result(f->reply_od, &n);
#if BLOCK_FETCH_DIAG_LOGGING
  LOG("DIAG fetch complete reply_od=%d block_num=%u count=%u n=%lu "
      "status=%d\n",
      f->reply_od, f->block_num, f->count, (unsigned long)n, e);
#endif
  f->in_use = false;
  // On failure, whoever still needs these blocks fetches them again.
  if (ERROR_SUCCESS != e) {
    f->retired = ERROR_TIMEOUT == e;
    return;
  }
  u32 got = (u32)(n / p->block_size);
  if (got > f->count) {
    got = f->count;
  }
  if (got > 0 && got < f->count) {
    p->fetch_run_max = got;
  }
  const u8 *from = p->fetch_buf + (size_t)i * BLOCK_FETCH_SLOT_BYTES;
  for (u32 b = 0; b < got; b++) {
    if (f->superseded[b / 64] & ((u64)1 << (b % 64))) {
      continue;
    }
    slot_store(p, f->block_num + b, from + (size_t)b * p->block_size);
  }
}

// `block_num` gets new contents while a read of it may still be in flight.
static void fetch_supersede(struct block_pool *p, u32 block_num) {
  for (int i = 0; i < BLOCK_FETCH_MAX; i++) {
    if (!p->fetch[i].in_use) {
      continue;
    }
    u32 b = block_num - p->fetch[i].block_num;
    if (b >= p->fetch[i].count) {
      continue;
    }
    p->fetch[i].superseded[b / 64] |= (u64)1 << (b % 64);
  }
}

static void on_fetch_ready(int od) {
  for (struct block_pool *p = pools; p; p = p->next) {
    for (int i = 0; i < BLOCK_FETCH_MAX; i++) {
      if (!p->fetch[i].in_use) {
        continue;
      }
      if (p->fetch[i].reply_od != od) {
        continue;
      }
      fetch_collect(p, i);
      ext2fsd_pump();
      return;
    }
  }
  // Watched only while a slot holds it.
  LOG("fetch reply od %d is in no slot\n", od);
  abort();
}

static bool fetch_slot_free(const struct block_pool *p) {
  for (int i = 0; i < BLOCK_FETCH_MAX; i++) {
    if (!p->fetch[i].in_use && !p->fetch[i].retired) {
      return true;
    }
  }
  return false;
}

// Reads `count` disk-contiguous blocks into `p` without waiting. False if
// no completion will arrive for the request; with every fetch slot busy it
// sends nothing, and the caller's retry comes from whichever read completes
// first.
static bool fetch_start(struct block_pool *p, u32 block_num, u32 count) {
  int slot = -1;
  for (int i = 0; i < BLOCK_FETCH_MAX; i++) {
    if (!p->fetch[i].in_use && !p->fetch[i].retired) {
      slot = i;
      break;
    }
  }
  if (-1 == slot) {
    return true;
  }
  int reply_od;
  err_t e = pread_buf_async(p->dev, p->fetch_buffer,
                            (size_t)slot * BLOCK_FETCH_SLOT_BYTES,
                            (size_t)count * p->block_size,
                            (size_t)block_num * p->block_size, &reply_od);
  if (ERROR_SUCCESS != e) {
    LOG("fetch of block %u failed: %s (%d)\n", block_num, error_name(e), e);
    return false;
  }
#if BLOCK_FETCH_DIAG_LOGGING
  LOG("DIAG fetch create reply_od=%d block_num=%u count=%u\n", reply_od,
      block_num, count);
#endif
  struct block_fetch *f = &p->fetch[slot];
  f->in_use = true;
  f->block_num = block_num;
  f->count = count;
  f->reply_od = reply_od;
  memset(f->superseded, 0, sizeof(f->superseded));
  // Unwatched, nothing would ever collect the reply or free the slot.
  if (!fs_server_watch_od(reply_od, on_fetch_ready)) {
    fetch_collect(p, slot);
    return false;
  }
  return true;
}

static bool fetch_needed(struct block_pool *p, u32 block_num) {
  if (0 == block_num) {
    return false;
  }
  if (BLOCK_NONE != slot_find(p, block_num)) {
    return false;
  }
  return !fetch_in_flight(p, block_num);
}

// --- The interface. ---

bool block_pool_init(struct block_pool *p, int dev, u32 block_size,
                     size_t bytes) {
  size_t fetch_bytes = (size_t)BLOCK_FETCH_MAX * BLOCK_FETCH_SLOT_BYTES;
  u8 *arena;
  int shm;
  void *mapped;
  err_t e;
  if (block_size > BLOCK_SIZE_MAX) {
    LOG("block size %u too large for a block pool\n", block_size);
    return false;
  }
  memset(p, 0, sizeof(*p));
  p->dev = dev;
  p->block_size = block_size;
  p->slots = (u32)(bytes / block_size);
  u32 buckets = 1;
  for (; buckets < p->slots;) {
    buckets <<= 1;
  }
  p->bucket_mask = buckets - 1;
  p->slot = calloc(p->slots, sizeof(*p->slot));
  if (!p->slot) {
    goto err_block_pool_init_memory;
  }
  p->buckets = malloc(buckets * sizeof(*p->buckets));
  if (!p->buckets) {
    goto err_block_pool_init_memory;
  }
  arena = malloc((size_t)p->slots * block_size);
  if (!arena) {
    goto err_block_pool_init_memory;
  }
  for (u32 b = 0; b < buckets; b++) {
    p->buckets[b] = BLOCK_NONE;
  }
  p->lru_head = BLOCK_NONE;
  p->lru_tail = BLOCK_NONE;
  for (u32 i = 0; i < p->slots; i++) {
    p->slot[i].data = arena + (size_t)i * block_size;
    p->slot[i].hash_next = BLOCK_NONE;
    lru_push_front(p, i);
  }

  e = sa_shm_create(fetch_bytes, &shm);
  if (ERROR_SUCCESS != e) {
    goto err_block_pool_init_fetch;
  }
  e = sa_mmap(NULL, fetch_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0,
              &mapped);
  if (ERROR_SUCCESS != e) {
    goto err_block_pool_init_fetch;
  }
  e = fs_attach_once(dev, shm, fetch_bytes, &p->fetch_buffer);
  if (ERROR_SUCCESS != e) {
    goto err_block_pool_init_fetch;
  }
  p->fetch_buf = mapped;
  p->fetch_run_max = BLOCK_FETCH_SLOT_BYTES / block_size;
  p->next = pools;
  pools = p;
  return true;
err_block_pool_init_memory:
  LOG("no memory for a block pool of %lu bytes\n", (unsigned long)bytes);
  return false;
err_block_pool_init_fetch:
  LOG("fetch buffer setup failed: %s (%d)\n", error_name(e), e);
  return false;
}

err_t block_fetch(struct block_pool *p, u32 block_num, u8 **data) {
  if (0 == block_num) {
    // Nothing on an ext2 disk points at block 0; a pointer that does is
    // corrupt, or our reading of it is wrong.
    LOG("asked for block 0\n");
    abort();
  }
  u32 i = slot_find(p, block_num);
  if (BLOCK_NONE != i) {
    p->slot[i].pinned_step = step_id;
    *data = p->slot[i].data;
    return ERROR_SUCCESS;
  }
  if (fetch_in_flight(p, block_num)) {
    return ERROR_COMPLETES_LATER;
  }
  if (!fetch_start(p, block_num, 1)) {
    return ERROR_GENERIC_TODO;
  }
  return ERROR_COMPLETES_LATER;
}

u8 *block_replace(struct block_pool *p, u32 block_num) {
  u32 i = slot_find(p, block_num);
  if (BLOCK_NONE == i) {
    fetch_supersede(p, block_num);
    i = slot_claim(p);
    slot_install(p, i, block_num);
  }
  p->slot[i].pinned_step = step_id;
  p->slot[i].dirty = true;
  return p->slot[i].data;
}

void block_dirty(struct block_pool *p, u32 block_num) {
  u32 i = slot_find(p, block_num);
  if (BLOCK_NONE == i) {
    LOG("block %u changed without being fetched first\n", block_num);
    abort();
  }
  p->slot[i].dirty = true;
}

void block_prefetch(struct block_pool *p, const u32 *blocks, u32 n) {
  for (u32 i = 0; i < n;) {
    if (!fetch_slot_free(p)) {
      return;
    }
    if (!fetch_needed(p, blocks[i])) {
      i++;
      continue;
    }
    u32 count = 1;
    for (; i + count < n && count < p->fetch_run_max; count++) {
      if (blocks[i + count] != blocks[i] + count) {
        break;
      }
      if (!fetch_needed(p, blocks[i + count])) {
        break;
      }
    }
    // A read that cannot be sent is reported by the block_fetch() of a
    // block in it.
    if (!fetch_start(p, blocks[i], count)) {
      return;
    }
    i += count;
  }
}

u64 block_flush(struct block_pool *p) {
  for (u32 i = 0; i < p->slots; i++) {
    struct block_slot *s = &p->slot[i];
    if (!s->valid) {
      continue;
    }
    if (!s->dirty) {
      continue;
    }
    if (write_submit(p, s->block_num, s->data)) {
      s->dirty = false;
    }
  }
  return p->write_seq;
}

err_t block_flush_wait(struct block_pool *p, u64 mark) {
  for (int i = 0; i < BLOCK_WRITE_MAX; i++) {
    if (!p->write[i].in_use) {
      continue;
    }
    if (p->write[i].seq < mark) {
      return ERROR_COMPLETES_LATER;
    }
  }
  if (0 != p->write_failures) {
    return ERROR_GENERIC_TODO;
  }
  return ERROR_SUCCESS;
}
