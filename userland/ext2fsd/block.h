// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
// Block pools: caches of disk blocks, read and written without waiting.
// Each pool has its own slots, LRU list, reads in flight and write-backs.
#ifndef EXT2FSD_BLOCK_H
#define EXT2FSD_BLOCK_H
#include <error.h>
#include <fs_buffer.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <typedefs.h>

#define BLOCK_NONE UINT32_MAX

// Reads in flight per pool, and the most one of them asks for.
#define BLOCK_FETCH_MAX 8
#define BLOCK_FETCH_BYTES (256u << 10)
// The blocks of one read at the smallest block size.
#define BLOCK_FETCH_BLOCKS (BLOCK_FETCH_BYTES / 1024)
// Write-backs in flight per pool.
#define BLOCK_WRITE_MAX 32

struct block_slot {
  bool valid;
  // The device is reading into it, or was when its read timed out and may
  // yet: never claimed while set.
  bool loading;
  bool dirty;
  u32 block_num;
  // The step that last fetched it; see block_step().
  u64 pinned_step;
  u32 hash_next;
  u32 lru_prev; // toward the most recently used end
  u32 lru_next;
  u8 *data;
};

struct block_fetch {
  bool in_use;
  u32 block_num;
  u32 count;
  struct fs_buffer_request request;
  // Where block block_num + b is read into.
  u32 slot[BLOCK_FETCH_BLOCKS];
  // Bit b: block block_num + b was given new contents after the read was
  // sent, so the read copy is older and must not be installed.
  u64 superseded[BLOCK_FETCH_BLOCKS / 64];
};

struct block_write {
  bool in_use;
  int reply_od;
  u32 block_num;
  // Submission order, for block_flush_wait().
  u64 seq;
};

struct block_pool {
  struct block_pool *next; // every pool, for routing replies
  int dev;
  u32 block_size;

  // The slots' memory, shared with `dev` so it reads blocks straight into
  // them.
  struct fs_buffer cache;
  struct block_slot *slot;
  u32 slots;
  // Slots with `loading` set.
  u32 loading;
  u32 *buckets; // hash table: block number -> slot index
  u32 bucket_mask;
  u32 lru_head; // most recently used
  u32 lru_tail; // next to evict

  struct block_fetch fetch[BLOCK_FETCH_MAX];
  // Blocks per read: BLOCK_FETCH_BYTES worth until the device answers short,
  // then what it answered. 1 once the device has refused a read into
  // several ranges.
  u32 fetch_run_max;

  // Uncollected writes. Their bytes are already copied; they are tracked
  // for errors, for block_flush_wait(), and because only pwrite_result()
  // closes their reply ods.
  struct block_write write[BLOCK_WRITE_MAX];
  u64 write_seq;
  u32 write_failures;
};

// A pool of `bytes` worth of `block_size` blocks of device `dev`.
bool block_pool_init(struct block_pool *p, int dev, u32 block_size,
                     size_t bytes);

// Starts a new step. Every block fetched before it may be evicted again.
void block_step(void);

// ERROR_SUCCESS: *data is the cached block, kept until the next
// block_step(). ERROR_COMPLETES_LATER: a read of it is on its way, or no
// more reads fit; either way a completion calls ext2fsd_pump(). Any other
// error: no read could be sent.
err_t block_fetch(struct block_pool *p, u32 block_num, u8 **data);
err_t block_fetch_hint(struct block_pool *p, u32 block_num, u32 *hint,
                       u8 **data);

// A block whose every byte the caller is about to define, so nothing is
// read: its cached copy, or a slot claimed for it. Dirty, and kept until
// the next block_step().
u8 *block_replace(struct block_pool *p, u32 block_num);

// The caller changed a block it fetched in this step.
void block_dirty(struct block_pool *p, u32 block_num);

// Reads ahead the runs of disk-contiguous blocks among `blocks` that are
// neither cached nor being read, as many as fit. 0 is a hole and is
// skipped.
void block_prefetch(struct block_pool *p, const u32 *blocks, u32 n);
bool block_prefetch_has_room(const struct block_pool *p);

// Submits every dirty block without waiting. Returns a mark for
// block_flush_wait().
u64 block_flush(struct block_pool *p);

// ERROR_COMPLETES_LATER while a write submitted before `mark` is
// outstanding. Then ERROR_SUCCESS, or ERROR_GENERIC_TODO if a write-back
// has ever failed.
err_t block_flush_wait(struct block_pool *p, u64 mark);

// Defined by ext2fsd: steps every started request again.
void ext2fsd_pump(void);

#endif
