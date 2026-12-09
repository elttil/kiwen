// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
// Userspace ext2 driver, without triple-indirect blocks. Its only
// capabilities are the argv paths: the block device and an attach point.
#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uptime.h>
#include <tb/sv.h>
#include <typedefs.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"

#define LOG(fmt, ...) logmsg("ext2fsd", fmt, ##__VA_ARGS__)

#define SECTOR_SIZE 512
#define EXT2_SUPERBLOCK_SECTOR 2
#define EXT2_ROOT_INODE 2

#define TYPE_INDICATOR_DIRECTORY 2

// --- On-disk structures ---

typedef struct ExtendedSuperblock {
  u32 num_inodes;
  u32 num_blocks;
  u32 num_blocks_reserved;
  u32 num_blocks_unallocated;
  u32 num_inodes_unallocated;
  u32 superblock_block_num;
  u32 block_size;
  u32 fragment_size;
  u32 num_blocks_group;
  u32 num_fragments_group;
  u32 num_inodes_group;
  u32 last_mount;
  u32 last_write;
  u16 num_mounts_since_fsck;
  u16 num_mounts_allowed;
  u16 ext2_signature; // 0xEF53
  u16 fs_state;
  u16 when_error;
  u16 minor_version;
  u32 last_fsck;
  u32 interval_fsck;
  u32 os_id;
  u32 major_version;
  u16 userid_reserved_blocks;
  u16 groupid_reserved_blocks;
  u32 pad;
  u16 inode_size;
} __attribute__((packed)) ext_superblock_t;

typedef struct BlockGroupDescriptorTable {
  u32 block_usage_bitmap;
  u32 inode_usage_bitmap;
  u32 starting_inode_table;
  u16 num_unallocated_blocks_in_group;
  u16 num_unallocated_inodes_in_group;
  u16 num_directories_group;
  u16 padding;
  u8 reserved[12];
} __attribute__((packed)) bgdt_t;

typedef struct INode {
  u16 types_permissions;
  u16 user_id;
  u32 low_32size;
  u32 last_access_time;
  u32 creation_time;
  u32 last_modification_time;
  u32 deletion_time;
  u16 group_id;
  u16 num_hard_links;
  u32 num_disk_sectors;
  u32 flags;
  u32 os_specific;
  u32 block_pointers[12];
  u32 single_indirect_block_pointer;
  u32 double_indirect_block_pointer;
  u32 triple_indirect_block_pointer;
  u32 gen_number;
  u32 _extended_attribute_block;
  u32 _upper_32size;
  u32 address_fragment;
  u32 os_specific2;
} __attribute__((packed)) inode_t;

typedef struct DirectoryEntryHeader {
  u32 inode;
  u16 size;
  u8 name_length;
  u8 type_indicator;
} __attribute__((packed)) direntry_header_t;

// --- Global state. Single-threaded, so no locks. ---

static int sda_fd = -1;

// Kept whole so a flush writes back the fields ext_superblock_t does not
// model; `superblock` is a decoded copy of its head.
#define EXT2_SUPERBLOCK_BYTES 1024
static u8 superblock_raw[EXT2_SUPERBLOCK_BYTES];
static ext_superblock_t superblock;
static u32 block_byte_size;
static u32 inode_size;

// Blocking; the client read path uses pread_async() itself instead.
static bool sda_read(void *buf, size_t length, size_t offset) {
  u8 *p = buf;
  while (length > 0) {
    size_t chunk = length > FS_DATA_MAX ? FS_DATA_MAX : length;
    u64 request_id;
    if (-1 == pread_async(sda_fd, chunk, offset, &request_id)) {
      LOG("read at %lu failed: %s (errno %d)\n", (unsigned long)offset,
          strerror(errno), errno);
      return false;
    }
    ssize_t n = pread_result(request_id, p, chunk);
    if (n < 0) {
      LOG("read at %lu failed: %s (errno %d)\n", (unsigned long)offset,
          strerror(errno), errno);
      return false;
    }
    if (n != (ssize_t)chunk) {
      LOG("read at %lu: got %ld of %lu bytes\n", (unsigned long)offset, (long)n,
          (unsigned long)chunk);
      return false;
    }
    p += chunk;
    offset += chunk;
    length -= chunk;
  }
  return true;
}

// Cache-miss fetches are frequent enough that logging them perturbs timing.
#define EXT2FSD_FETCH_DIAG_LOGGING 0

// Request-lifecycle tracing (creation/completion keyed by request_id).
#define EXT2FSD_DIAG_LOGGING 0

// LRU, and every block read or written goes through it.
#define BLOCK_CACHE_BYTES (4u << 20)
#define BLOCK_CACHE_BLOCK_MAX 4096

// Flush order: the bitmap marking a block used, then the block, then the
// inode pointing at it. The superblock goes last, separately.
enum {
  CACHE_KIND_ALLOC = 0, // bitmaps, group descriptors
  CACHE_KIND_DATA,      // file and directory contents
  CACHE_KIND_INODE,     // inode table
  CACHE_KIND_COUNT
};

struct cache_slot {
  bool valid;
  bool dirty;
  u8 kind;
  u32 block_num;
  int hash_next;
  int lru_prev; // toward the most recently used end
  int lru_next;
  u8 *data;
};
static struct cache_slot *block_cache;
static int block_cache_slots;
static int *cache_buckets;
static u32 cache_bucket_mask;
static int lru_head = -1; // most recently used
static int lru_tail = -1; // next to evict
static bool superblock_dirty = false;

// Uncollected writes. Their buffers are already copied; they are tracked
// for errors, for durability, and because only *_result() frees async_fs's
// pending slot.
#define WRITEBACK_MAX 32
static struct {
  bool in_use;
  u64 request_id;
  u32 block_num;
} writebacks[WRITEBACK_MAX];
static u32 writeback_failures;

static bool sda_write(const void *buf, size_t length, size_t offset);

static void writeback_collect(u64 request_id, u32 block_num) {
  if (pwrite_result(request_id) < 0) {
    // Unrecoverable: the slot that held these bytes belongs to another
    // block by now.
    writeback_failures++;
    LOG("write-back of block %u failed: %s (errno %d), %u total\n", block_num,
        strerror(errno), errno, writeback_failures);
  }
}

static void ext2fsd_on_writeback_done(int od) {
  for (int i = 0; i < WRITEBACK_MAX; i++) {
    if (!writebacks[i].in_use ||
        async_fs_pending_od(writebacks[i].request_id) != od) {
      continue;
    }
    u64 request_id = writebacks[i].request_id;
    u32 block_num = writebacks[i].block_num;
    writebacks[i].in_use = false;
    writeback_collect(request_id, block_num);
    return;
  }
}

// Waits for every outstanding write to be acknowledged, releasing its
// tracking slot and its async_fs pending slot.
static void writeback_drain(void) {
  for (int i = 0; i < WRITEBACK_MAX; i++) {
    if (!writebacks[i].in_use) {
      continue;
    }
    u64 request_id = writebacks[i].request_id;
    u32 block_num = writebacks[i].block_num;
    writebacks[i].in_use = false;
    int od = async_fs_pending_od(request_id);
    if (-1 != od) {
      fs_server_unwatch_od(od);
    }
    writeback_collect(request_id, block_num);
  }
}

// Hands one block to the device without waiting for it. Never drops
// the block: if there is nowhere to track the request it drains what
// is outstanding first, and failing that writes synchronously.
static bool writeback_submit(u32 block_num, const void *data) {
  int slot = -1;
  for (int i = 0; i < WRITEBACK_MAX; i++) {
    if (!writebacks[i].in_use) {
      slot = i;
      break;
    }
  }
  if (-1 == slot) {
    writeback_drain();
    slot = 0;
  }

  u64 request_id;
  if (-1 == pwrite_async(sda_fd, data, block_byte_size,
                         (size_t)block_num * block_byte_size, &request_id)) {
    return sda_write(data, block_byte_size,
                     (size_t)block_num * block_byte_size);
  }

  int pending_od = async_fs_pending_od(request_id);
  if (-1 == pending_od ||
      !fs_server_watch_od(pending_od, ext2fsd_on_writeback_done)) {
    // Unwatched, the reply would never be collected and its pending slot
    // would leak.
    writeback_collect(request_id, block_num);
    return true;
  }

  writebacks[slot].in_use = true;
  writebacks[slot].request_id = request_id;
  writebacks[slot].block_num = block_num;
  return true;
}

static u32 cache_bucket(u32 block_num) {
  return (block_num * 2654435761u) & cache_bucket_mask;
}

static void lru_unlink(int i) {
  struct cache_slot *c = &block_cache[i];
  if (-1 != c->lru_prev) {
    block_cache[c->lru_prev].lru_next = c->lru_next;
  } else {
    lru_head = c->lru_next;
  }
  if (-1 != c->lru_next) {
    block_cache[c->lru_next].lru_prev = c->lru_prev;
  } else {
    lru_tail = c->lru_prev;
  }
}

static void lru_push_front(int i) {
  block_cache[i].lru_prev = -1;
  block_cache[i].lru_next = lru_head;
  if (-1 != lru_head) {
    block_cache[lru_head].lru_prev = i;
  } else {
    lru_tail = i;
  }
  lru_head = i;
}

static void hash_remove(int i) {
  int *pp = &cache_buckets[cache_bucket(block_cache[i].block_num)];
  while (-1 != *pp && *pp != i) {
    pp = &block_cache[*pp].hash_next;
  }
  if (*pp == i) {
    *pp = block_cache[i].hash_next;
  }
}

// Needs block_byte_size, so it runs from parse_superblock().
static bool cache_init(void) {
  if (block_byte_size > BLOCK_CACHE_BLOCK_MAX) {
    LOG("block size %u too large for block cache\n", block_byte_size);
    return false;
  }
  block_cache_slots = (int)(BLOCK_CACHE_BYTES / block_byte_size);
  u32 buckets = 1;
  while (buckets < (u32)block_cache_slots) {
    buckets <<= 1;
  }
  cache_bucket_mask = buckets - 1;
  block_cache = calloc((size_t)block_cache_slots, sizeof(*block_cache));
  cache_buckets = malloc(buckets * sizeof(*cache_buckets));
  u8 *arena = malloc((size_t)block_cache_slots * block_byte_size);
  if (!block_cache || !cache_buckets || !arena) {
    return false;
  }
  for (u32 b = 0; b < buckets; b++) {
    cache_buckets[b] = -1;
  }
  for (int i = 0; i < block_cache_slots; i++) {
    block_cache[i].data = arena + (size_t)i * block_byte_size;
    block_cache[i].hash_next = -1;
    lru_push_front(i);
  }
  return true;
}

// A hit becomes the most recently used block.
static int cache_find(u32 block_num) {
  for (int i = cache_buckets[cache_bucket(block_num)]; -1 != i;
       i = block_cache[i].hash_next) {
    if (block_cache[i].block_num == block_num) {
      lru_unlink(i);
      lru_push_front(i);
      return i;
    }
  }
  return -1;
}

// Takes the least recently used slot, submitting its write-back first if
// it is dirty; the submit does not wait. The slot is invalid until
// cache_install() names its block.
static int cache_claim_slot(void) {
  int i = lru_tail;
  struct cache_slot *c = &block_cache[i];
  if (c->valid) {
    if (c->dirty) {
      (void)writeback_submit(c->block_num, c->data);
    }
    hash_remove(i);
  }
  c->valid = false;
  c->dirty = false;
  lru_unlink(i);
  lru_push_front(i);
  return i;
}

static void cache_install(int i, u32 block_num) {
  struct cache_slot *c = &block_cache[i];
  c->valid = true;
  c->dirty = false;
  c->kind = CACHE_KIND_DATA;
  c->block_num = block_num;
  u32 b = cache_bucket(block_num);
  c->hash_next = cache_buckets[b];
  cache_buckets[b] = i;
}

static u8 *get_cached_block(u32 block_num) {
  int slot = cache_find(block_num);
  if (-1 != slot) {
    return block_cache[slot].data;
  }
  slot = cache_claim_slot();
  if (!sda_read(block_cache[slot].data, block_byte_size,
                (size_t)block_num * block_byte_size)) {
    return NULL;
  }
  cache_install(slot, block_num);
  return block_cache[slot].data;
}

// For a resident block mutated in place, like a bitmap.
static void cache_mark_dirty(u32 block_num, u8 kind) {
  int slot = cache_find(block_num);
  if (-1 == slot) {
    return;
  }
  block_cache[slot].dirty = true;
  block_cache[slot].kind = kind;
}

// Reads `size` bytes from byte `offset` of `block_num` on, continuing into
// the blocks that follow it on disk.
static bool read_block(u32 block_num, void *address, size_t size,
                       size_t offset) {
  u8 *dst = address;
  while (size > 0) {
    u8 *cached = get_cached_block(block_num);
    if (!cached) {
      return false;
    }
    size_t chunk =
        (offset + size > block_byte_size) ? (block_byte_size - offset) : size;
    memcpy(dst, cached + offset, chunk);
    dst += chunk;
    size -= chunk;
    offset = 0;
    block_num++;
  }
  return true;
}

static void get_group_descriptor(u32 group_index, bgdt_t *block_group) {
  u32 starting_block = (1024 == block_byte_size) ? 2 : 1;
  u32 block_index = (group_index * sizeof(bgdt_t)) / block_byte_size;
  u32 block_offset = (group_index * sizeof(bgdt_t)) % block_byte_size;
  read_block(starting_block + block_index, block_group, sizeof(bgdt_t),
                    block_offset);
}

static void get_block_containing_inode(u32 inode_index, u32 *block_index,
                                       u32 *offset) {
  bgdt_t block_group;
  get_group_descriptor((inode_index - 1) / superblock.num_inodes_group,
                       &block_group);

  u64 full_offset =
      ((inode_index - 1) % superblock.num_inodes_group) * inode_size;
  *block_index = block_group.starting_inode_table +
                 (full_offset >> (superblock.block_size + 10));
  *offset = full_offset & (block_byte_size - 1);
}

static u32 get_singly_block_index(u32 singly_block_ptr, u32 i) {
  if (0 == singly_block_ptr) {
    return 0;
  }
  u32 index = 0;
  read_block(singly_block_ptr, &index, sizeof(index), i * (32 / 8));
  return index;
}

static u32 get_block(inode_t *inode, u32 i) {
  if (i < 12) {
    return inode->block_pointers[i];
  }

  i -= 12;
  u32 singly_block_byte_size = block_byte_size / (32 / 8);
  u32 double_block_byte_size = (singly_block_byte_size * singly_block_byte_size);
  if (i < singly_block_byte_size) {
    return get_singly_block_index(inode->single_indirect_block_pointer, i);
  } else if (i < double_block_byte_size) {
    i -= singly_block_byte_size;
    u32 singly_entry = get_singly_block_index(
        inode->double_indirect_block_pointer, i / singly_block_byte_size);
    u32 offset_in_entry = i % singly_block_byte_size;
    return get_singly_block_index(singly_entry, offset_in_entry);
  }
  return 0; // no triple indirect
}

// No dedicated inode cache: an inode header is just bytes inside the
// inode table's blocks, which the block cache already serves.
static void get_inode_header(u32 inode_index, inode_t *inode) {
  u32 block_index;
  u32 block_offset;
  get_block_containing_inode(inode_index, &block_index, &block_offset);
  read_block(block_index, inode, sizeof(inode_t), block_offset);
}

static size_t read_inode(u32 inode_num, u8 *data, u64 size, u64 offset) {
  inode_t inode;
  get_inode_header(inode_num, &inode);

  u64 fsize = (u64)(((u64)inode._upper_32size << 32) | (u64)inode.low_32size);

  if (offset >= fsize) {
    return 0;
  }
  if (size > fsize - offset) {
    size = fsize - offset;
  }

  size_t bytes_read = 0;
  while (size > 0) {
    u32 i = (u32)(offset / block_byte_size);
    u32 block_offset = (u32)(offset % block_byte_size);
    size_t len = ((size + block_offset) > block_byte_size)
                     ? (block_byte_size - block_offset)
                     : size;
    u32 block = get_block(&inode, i);
    if (0 == block) {
      memset(data + bytes_read, 0, len); // sparse hole
    } else if (!read_block(block, data + bytes_read, len, block_offset)) {
      // Short read rather than reporting full length over whatever was
      // already in the client's buffer.
      return bytes_read;
    }
    bytes_read += len;
    offset += len;
    size -= len;
  }
  return bytes_read;
}

// --- Async read path, for ext2fsd_read()/ext2fsd_read_into(). A miss
// fires a fetch and returns; ext2fsd_resolve() reruns from p->bytes_done
// once it lands. Nothing pins cache entries: each retry re-derives from
// the inode header, so eviction under a parked request costs a round trip.

#define FETCH_MAX 8
static struct {
  bool in_use;
  // Its fetch timed out, so the device may still write the slot: never
  // handed out again.
  bool retired;
  u32 block_num;
  u32 count;
  u64 request_id;
} fetches[FETCH_MAX];

// fetches[i] reads into slot i of a shared-memory object attached to the
// block device as sda_buffer.
#define FETCH_SLOT_BYTES (256u << 10)
static u8 *fetch_slots;
static u64 sda_buffer;
// Blocks per fetch: a whole slot until the device answers short, then what
// it answered.
static u32 fetch_run_max;

// Bounds concurrency, not admission: past it, reads wait in queued_reads.
// Worst case ACTIVE_MAX * FS_DATA_MAX of staged[].
#define ACTIVE_MAX 256
#define PENDING_STAGED_MAX FS_DATA_MAX
struct pending_request {
  bool in_use;
  u32 inode_num;
  u64 total_count;
  u64 start_offset;
  u64 client_request_id;
  int client_reply;
  u64 dispatch_start_ms; // for EXT2FSD_REQUEST_LOGGING

  u64 bytes_done;
  // NULL when into_shm or empty; freed in ext2fsd_finish().
  u8 *staged;

  // FS_OP_READ_INTO. A whole-file total_count is only known once the inode
  // resolves, so the client's object is mapped then; an empty result maps
  // nothing.
  bool into_shm;
  bool whole_file;
  bool sized;
  int shm;
  u8 *shm_mapped;

  // A READ_INTO too long to cache: the object is attached to the block
  // device, which reads into it directly.
  u8 pass;
  bool pass_refused;
  u8 pass_restarts;
  u64 pass_attach_request;
  u64 pass_buffer;
  u64 pass_issued; // bytes of the request copied or handed to the device
  u32 pass_in_flight;
  // The file lost blocks after some were handed to the device, which may
  // since have read one the file no longer owns.
  bool pass_stale;
  err_t pass_error;
};
static struct pending_request pending[ACTIVE_MAX];

enum { PASS_NONE = 0, PASS_ATTACHING, PASS_ATTACHED };

// Longer reads than this go to the client's object without being cached:
// they would push everything else out and still not fit.
#define PASS_MIN_BYTES BLOCK_CACHE_BYTES

#define PASS_MAX 8
static struct {
  bool in_use;
  struct pending_request *p;
  u64 request_id;
  u64 buffer_offset;
  u64 disk_offset;
  u64 length;
} passes[PASS_MAX];

// Before any block of `inode_num` is freed.
static void pass_invalidate(u32 inode_num) {
  for (int i = 0; i < ACTIVE_MAX; i++) {
    if (pending[i].in_use && PASS_NONE != pending[i].pass &&
        pending[i].inode_num == inode_num) {
      pending[i].pass_stale = true;
    }
  }
}

static void ext2fsd_resolve(struct pending_request *p);

// A read arriving with every active slot busy waits here, unallocated,
// until ext2fsd_promote_queued() gives it a slot.
struct queued_read {
  bool into_shm;
  bool whole_file;
  int shm;
  u32 inode_num;
  u64 total_count;
  u64 start_offset;
  u64 client_request_id;
  int client_reply;
};
#define QUEUED_READ_INITIAL_CAP 32
static struct queued_read *queued_reads;
static size_t queued_read_count;
static size_t queued_read_cap;

static bool queued_read_push(struct queued_read entry) {
  if (queued_read_count == queued_read_cap) {
    size_t new_cap =
        queued_read_cap ? queued_read_cap * 2 : QUEUED_READ_INITIAL_CAP;
    struct queued_read *grown =
        realloc(queued_reads, new_cap * sizeof(*grown));
    if (!grown) {
      return false;
    }
    queued_reads = grown;
    queued_read_cap = new_cap;
  }
  queued_reads[queued_read_count++] = entry;
  return true;
}

static bool queued_read_pop(struct queued_read *out) {
  if (0 == queued_read_count) {
    return false;
  }
  *out = queued_reads[0];
  memmove(&queued_reads[0], &queued_reads[1],
          (queued_read_count - 1) * sizeof(*queued_reads));
  queued_read_count--;
  return true;
}

static struct pending_request *pending_find_free_slot(void) {
  for (int i = 0; i < ACTIVE_MAX; i++) {
    if (!pending[i].in_use) {
      return &pending[i];
    }
  }
  return NULL;
}

static void pending_dispatch(struct pending_request *p, bool into_shm,
                             bool whole_file, int shm, u32 inode_num,
                             u64 total_count, u64 start_offset,
                             u64 client_request_id, int client_reply) {
  memset(p, 0, sizeof(*p));
  p->in_use = true;
  p->into_shm = into_shm;
  p->whole_file = whole_file;
  p->shm = shm;
  p->inode_num = inode_num;
  p->total_count = total_count;
  p->start_offset = start_offset;
  p->client_request_id = client_request_id;
  p->client_reply = client_reply;
  p->dispatch_start_ms = uptime_ms();

  if (!into_shm && total_count > 0) {
    p->staged = malloc(total_count);
    if (!p->staged) {
      fs_server_reply(client_request_id, client_reply, ERROR_NO_MEMORY, NULL, 0,
                      -1);
      p->in_use = false;
      return;
    }
  }

  ext2fsd_resolve(p);
}

// Hands `p`, just freed, to the oldest queued read.
static void ext2fsd_promote_queued(struct pending_request *p) {
  struct queued_read q;
  if (!queued_read_pop(&q)) {
    return;
  }
  pending_dispatch(p, q.into_shm, q.whole_file, q.shm, q.inode_num,
                   q.total_count, q.start_offset, q.client_request_id,
                   q.client_reply);
}

static void ext2fsd_retry_pending_opens(void);

static u8 *block_cache_lookup(u32 block_num) {
  int slot = cache_find(block_num);
  return (-1 == slot) ? NULL : block_cache[slot].data;
}

static void block_cache_store(u32 block_num, const void *data) {
  // A resident copy is at least as new, and newer if dirty.
  if (-1 != cache_find(block_num)) {
    return;
  }
  int slot = cache_claim_slot();
  memcpy(block_cache[slot].data, data, block_byte_size);
  cache_install(slot, block_num);
}

static bool fetch_in_flight(u32 block_num) {
  for (int i = 0; i < FETCH_MAX; i++) {
    if (fetches[i].in_use && block_num - fetches[i].block_num < fetches[i].count) {
      return true;
    }
  }
  return false;
}

static void fetch_collect(int i) {
  size_t n = 0;
  err_t e = pread_buf_result(fetches[i].request_id, &n);
#if EXT2FSD_FETCH_DIAG_LOGGING
  LOG("DIAG fetch complete request_id=%lu block_num=%u count=%u n=%lu "
      "status=%d\n",
      (unsigned long)fetches[i].request_id, fetches[i].block_num,
      fetches[i].count, (unsigned long)n, e);
#endif
  fetches[i].in_use = false;
  // On failure, whoever still needs these blocks refetches on retry.
  if (ERROR_SUCCESS != e) {
    fetches[i].retired = ERROR_TIMEOUT == e;
    return;
  }
  u32 got = (u32)(n / block_byte_size);
  if (got > fetches[i].count) {
    got = fetches[i].count;
  }
  if (got > 0 && got < fetches[i].count) {
    fetch_run_max = got;
  }
  const u8 *slot = fetch_slots + (size_t)i * FETCH_SLOT_BYTES;
  for (u32 b = 0; b < got; b++) {
    block_cache_store(fetches[i].block_num + b, slot + b * block_byte_size);
  }
}

static void ext2fsd_on_block_fetch_ready(int od) {
  for (int i = 0; i < FETCH_MAX; i++) {
    if (fetches[i].in_use && async_fs_pending_od(fetches[i].request_id) == od) {
      fetch_collect(i);
      break;
    }
  }

  for (int i = 0; i < ACTIVE_MAX; i++) {
    if (pending[i].in_use) {
      ext2fsd_resolve(&pending[i]);
    }
  }
  ext2fsd_retry_pending_opens();
}

// Reads `count` disk-contiguous blocks into the cache without waiting.
// False if no completion will arrive for the request; with every fetch
// slot busy it sends nothing, and the caller's retry comes from whichever
// fetch completes first.
static bool fetch_start(u32 block_num, u32 count) {
  int slot = -1;
  for (int i = 0; i < FETCH_MAX; i++) {
    if (!fetches[i].in_use && !fetches[i].retired) {
      slot = i;
      break;
    }
  }
  if (-1 == slot) {
    return true;
  }
  u64 request_id;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = pread_buf_async(sda_fd, sda_buffer, (size_t)slot * FETCH_SLOT_BYTES,
                           (size_t)count * block_byte_size,
                           (size_t)block_num * block_byte_size, &request_id))) {
    LOG("fetch of block %u failed: %s (%d)\n", block_num, error_name(e), e);
    return false;
  }
#if EXT2FSD_FETCH_DIAG_LOGGING
  LOG("DIAG fetch create request_id=%lu block_num=%u count=%u\n",
      (unsigned long)request_id, block_num, count);
#endif
  fetches[slot].in_use = true;
  fetches[slot].block_num = block_num;
  fetches[slot].count = count;
  fetches[slot].request_id = request_id;
  int pending_od = async_fs_pending_od(request_id);
  if (-1 == pending_od ||
      !fs_server_watch_od(pending_od, ext2fsd_on_block_fetch_ready)) {
    // Unwatched, nothing would ever collect the reply or free the slot.
    fetch_collect(slot);
    return false;
  }
  return true;
}

// Cache-backed, async: on a miss, fires the fetch (unless one's
// already in flight for this exact block) and reports "parked" via
// *out_parked instead of blocking. NULL without *out_parked only if the
// fetch could not be sent.
static u8 *get_cached_block_async(u32 block_num, bool *out_parked) {
  u8 *hit = block_cache_lookup(block_num);
  if (hit) {
    return hit;
  }
  if (!fetch_in_flight(block_num) && !fetch_start(block_num, 1)) {
    return NULL;
  }
  *out_parked = true;
  return NULL;
}

static u32 get_singly_block_index_async(u32 singly_block_ptr, u32 i,
                                        bool *out_parked) {
  if (0 == singly_block_ptr) {
    return 0;
  }
  u8 *block = get_cached_block_async(singly_block_ptr, out_parked);
  if (!block) {
    return 0;
  }
  u32 index;
  memcpy(&index, block + i * (32 / 8), sizeof(index));
  return index;
}

static u32 get_block_async(inode_t *inode, u32 i, bool *out_parked) {
  if (i < 12) {
    return inode->block_pointers[i];
  }

  i -= 12;
  u32 singly_block_byte_size = block_byte_size / (32 / 8);
  u32 double_block_byte_size = (singly_block_byte_size * singly_block_byte_size);
  if (i < singly_block_byte_size) {
    return get_singly_block_index_async(inode->single_indirect_block_pointer,
                                        i, out_parked);
  } else if (i < double_block_byte_size) {
    i -= singly_block_byte_size;
    u32 singly_entry = get_singly_block_index_async(
        inode->double_indirect_block_pointer, i / singly_block_byte_size,
        out_parked);
    if (*out_parked) {
      return 0;
    }
    u32 offset_in_entry = i % singly_block_byte_size;
    return get_singly_block_index_async(singly_entry, offset_in_entry,
                                        out_parked);
  }
  return 0;
}

// An inode header can straddle one block boundary, never two.
static void get_inode_header_async(u32 inode_index, inode_t *inode,
                                   bool *out_parked) {
  u32 block_index;
  u32 block_offset;
  get_block_containing_inode(inode_index, &block_index, &block_offset);

  u8 *cached = get_cached_block_async(block_index, out_parked);
  if (!cached) {
    return;
  }

  size_t first_len = block_byte_size - block_offset;
  if (first_len >= sizeof(inode_t)) {
    memcpy(inode, cached + block_offset, sizeof(inode_t));
    return;
  }

  u8 *next_cached = get_cached_block_async(block_index + 1, out_parked);
  if (!next_cached) {
    return;
  }
  memcpy(inode, cached + block_offset, first_len);
  memcpy((u8 *)inode + first_len, next_cached, sizeof(inode_t) - first_len);
}

static bool fetch_slot_free(void) {
  for (int i = 0; i < FETCH_MAX; i++) {
    if (!fetches[i].in_use && !fetches[i].retired) {
      return true;
    }
  }
  return false;
}

// With the runs at their longest, a quarter of the block cache.
#define FETCH_AHEAD_RUNS 4

// Fetches the uncached runs among blocks [i, end) of `inode`, stopping
// FETCH_AHEAD_RUNS runs past i or when every fetch slot is busy. False
// only if a fetch could not be sent.
static bool fetch_ahead(inode_t *inode, u32 i, u32 end) {
  u32 max_run = fetch_run_max;
  u32 limit = i + FETCH_AHEAD_RUNS * max_run;
  if (end > limit) {
    end = limit;
  }
  while (i < end && fetch_slot_free()) {
    bool parked = false;
    u32 block = get_block_async(inode, i, &parked);
    if (parked) {
      return true;
    }
    if (0 == block || block_cache_lookup(block) || fetch_in_flight(block)) {
      i++;
      continue;
    }
    u32 count = 1;
    while (i + count < end && count < max_run) {
      u32 next = get_block_async(inode, i + count, &parked);
      if (parked || next != block + count || block_cache_lookup(next) ||
          fetch_in_flight(next)) {
        break;
      }
      count++;
    }
    if (!fetch_start(block, count)) {
      return false;
    }
    i += count;
  }
  return true;
}

// One line per completed client read.
#define EXT2FSD_REQUEST_LOGGING 0

static void ext2fsd_finish(struct pending_request *p, err_t status,
                          size_t len) {
  #if EXT2FSD_DIAG_LOGGING
  LOG("DIAG client %s complete request_id=%lu status=%d len=%lu\n",
      p->into_shm ? "read_into" : "read", (unsigned long)p->client_request_id,
      status, (unsigned long)len);
  #endif
#if EXT2FSD_REQUEST_LOGGING
  LOG("request(count=%lu) -> %lu bytes, status=%d, %lums wall (dispatch to "
      "reply - may span other clients' requests too, this isn't blocked "
      "time)\n",
      (unsigned long)p->total_count, (unsigned long)len, status,
      (unsigned long)(uptime_ms() - p->dispatch_start_ms));
#endif
  if (p->into_shm) {
    fs_server_reply(p->client_request_id, p->client_reply, status, NULL, len,
                    -1);
    if (p->shm_mapped) {
      (void)sa_munmap(p->shm_mapped, p->total_count);
      p->shm_mapped = NULL;
    }
    close(p->shm);
    p->in_use = false;
    ext2fsd_promote_queued(p);
    return;
  }
  fs_server_reply(p->client_request_id, p->client_reply, status, p->staged, len,
                  -1);
  free(p->staged);
  p->staged = NULL;
  p->in_use = false;
  ext2fsd_promote_queued(p);
}

// Backs the pages on the client's allocator, never ext2fsd's.
static err_t pending_map_shm(struct pending_request *p) {
  void *mapped;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_mmap(NULL, p->total_count, PROT_READ | PROT_WRITE, MAP_SHARED,
                   p->shm, 0, &mapped))) {
    return (ERROR_INVALID_ARGUMENT == e) ? ERROR_BUFFER_TOO_SMALL : e;
  }
  p->shm_mapped = mapped;
  return ERROR_SUCCESS;
}

static void pass_attach_collect(struct pending_request *p) {
  err_t e = fs_attach_result(p->pass_attach_request, &p->pass_buffer);
  if (ERROR_SUCCESS == e) {
    p->pass = PASS_ATTACHED;
  } else {
    p->pass = PASS_NONE;
    p->pass_refused = true;
  }
}

static void ext2fsd_on_pass_attached(int od) {
  for (int i = 0; i < ACTIVE_MAX; i++) {
    struct pending_request *p = &pending[i];
    if (p->in_use && PASS_ATTACHING == p->pass &&
        async_fs_pending_od(p->pass_attach_request) == od) {
      pass_attach_collect(p);
      ext2fsd_resolve(p);
      return;
    }
  }
}

// A refusal leaves the request on the cached path.
static void pass_begin(struct pending_request *p) {
  if (p->pass_refused ||
      ERROR_SUCCESS != fs_attach_async(sda_fd, p->shm, p->total_count,
                                       &p->pass_attach_request)) {
    p->pass_refused = true;
    return;
  }
  p->pass = PASS_ATTACHING;
  p->pass_error = ERROR_SUCCESS;
  int od = async_fs_pending_od(p->pass_attach_request);
  if (-1 == od || !fs_server_watch_od(od, ext2fsd_on_pass_attached)) {
    pass_attach_collect(p);
  }
}

static void pass_detach(struct pending_request *p) {
  u64 request_id;
  if (ERROR_SUCCESS == fs_detach_async(sda_fd, p->pass_buffer, &request_id)) {
    async_fs_cancel(request_id);
  }
  p->pass = PASS_NONE;
}

static bool pass_slot_free(void) {
  for (int i = 0; i < PASS_MAX; i++) {
    if (!passes[i].in_use) {
      return true;
    }
  }
  return false;
}

static void ext2fsd_on_pass_ready(int od);

// Needs a free slot. False if no completion will arrive for it.
static bool pass_send(struct pending_request *p, u64 buffer_offset,
                      u64 disk_offset, u64 length) {
  int slot = -1;
  for (int i = 0; i < PASS_MAX; i++) {
    if (!passes[i].in_use) {
      slot = i;
      break;
    }
  }
  u64 request_id;
  err_t e;
  if (-1 == slot ||
      ERROR_SUCCESS != (e = pread_buf_async(sda_fd, p->pass_buffer,
                                            buffer_offset, length, disk_offset,
                                            &request_id))) {
    return false;
  }
  passes[slot].in_use = true;
  passes[slot].p = p;
  passes[slot].request_id = request_id;
  passes[slot].buffer_offset = buffer_offset;
  passes[slot].disk_offset = disk_offset;
  passes[slot].length = length;
  p->pass_in_flight++;
  int od = async_fs_pending_od(request_id);
  if (-1 == od || !fs_server_watch_od(od, ext2fsd_on_pass_ready)) {
    // Unwatched, nothing would ever collect the reply.
    size_t n;
    (void)pread_buf_result(request_id, &n);
    passes[slot].in_use = false;
    p->pass_in_flight--;
    return false;
  }
  return true;
}

static void ext2fsd_on_pass_ready(int od) {
  int slot = -1;
  for (int i = 0; i < PASS_MAX; i++) {
    if (passes[i].in_use && async_fs_pending_od(passes[i].request_id) == od) {
      slot = i;
      break;
    }
  }
  if (-1 == slot) {
    return;
  }
  struct pending_request *p = passes[slot].p;
  u64 buffer_offset = passes[slot].buffer_offset;
  u64 disk_offset = passes[slot].disk_offset;
  u64 length = passes[slot].length;
  size_t n = 0;
  err_t e = pread_buf_result(passes[slot].request_id, &n);
  passes[slot].in_use = false;
  p->pass_in_flight--;

  if (ERROR_SUCCESS != e || 0 == n) {
    p->pass_error = (ERROR_SUCCESS != e) ? e : ERROR_GENERIC_TODO;
  } else if (n < length) {
    u32 blocks = (u32)(n / block_byte_size);
    if (blocks > 0 && blocks < fetch_run_max) {
      fetch_run_max = blocks;
    }
    if (ERROR_SUCCESS == p->pass_error &&
        !pass_send(p, buffer_offset + n, disk_offset + n, length - n)) {
      p->pass_error = ERROR_GENERIC_TODO;
    }
  }

  // Every pass-through read, since any of them may be waiting on the slot.
  for (int i = 0; i < ACTIVE_MAX; i++) {
    if (pending[i].in_use && PASS_ATTACHED == pending[i].pass) {
      ext2fsd_resolve(&pending[i]);
    }
  }
}

// Hands the request to the device run by run. Blocks the cache holds are
// copied from it, since a dirty one is newer than the disk.
static void pass_resolve(struct pending_request *p, inode_t *inode,
                         u64 fsize) {
  if (PASS_ATTACHING == p->pass) {
    return;
  }
  while (ERROR_SUCCESS == p->pass_error && p->pass_issued < p->total_count) {
    u64 file_offset = p->start_offset + p->pass_issued;
    u64 left = p->total_count - p->pass_issued;
    u32 i = (u32)(file_offset / block_byte_size);
    u32 block_offset = (u32)(file_offset % block_byte_size);
    u64 len = block_byte_size - block_offset;
    if (len > left) {
      len = left;
    }

    bool parked = false;
    u32 block = get_block_async(inode, i, &parked);
    if (parked) {
      return;
    }
    u8 *cached = block ? block_cache_lookup(block) : NULL;
    if (0 == block || cached) {
      if (!p->shm_mapped &&
          ERROR_SUCCESS != (p->pass_error = pending_map_shm(p))) {
        break;
      }
      if (cached) {
        memcpy(p->shm_mapped + p->pass_issued, cached + block_offset, len);
      } else {
        memset(p->shm_mapped + p->pass_issued, 0, len); // sparse hole
      }
      p->pass_issued += len;
      continue;
    }
    if (!pass_slot_free()) {
      return;
    }
    u64 run = len;
    for (u32 n = 1; run < left && n < fetch_run_max; n++) {
      u32 next = get_block_async(inode, i + n, &parked);
      if (parked || next != block + n || block_cache_lookup(next)) {
        break;
      }
      u64 more = left - run;
      run += (more > block_byte_size) ? block_byte_size : more;
    }
    if (!pass_send(p, p->pass_issued,
                   (u64)block * block_byte_size + block_offset, run)) {
      p->pass_error = ERROR_GENERIC_TODO;
      break;
    }
    p->pass_issued += run;
  }
  if (p->pass_in_flight > 0) {
    return;
  }
  if (ERROR_SUCCESS != p->pass_error) {
    err_t e = p->pass_error;
    pass_detach(p);
    ext2fsd_finish(p, e, 0);
    return;
  }
  if (p->pass_stale) {
    u64 avail = (p->start_offset >= fsize) ? 0 : (fsize - p->start_offset);
    if (p->total_count > avail) {
      if (p->shm_mapped) {
        (void)sa_munmap(p->shm_mapped, p->total_count);
        p->shm_mapped = NULL;
      }
      p->total_count = avail;
    }
    p->pass_issued = 0;
    p->pass_stale = false;
    // The cached path rereads the block map on every step instead.
    if (++p->pass_restarts > 2) {
      pass_detach(p);
      p->pass_refused = true;
    }
    ext2fsd_resolve(p);
    return;
  }
  pass_detach(p);
  ext2fsd_finish(p, ERROR_SUCCESS, p->total_count);
}

// Resumable read_inode(): finishes, or parks on one new fetch.
static void ext2fsd_resolve(struct pending_request *p) {
  inode_t inode;
  bool parked = false;
  get_inode_header_async(p->inode_num, &inode, &parked);
  if (parked) {
    return;
  }

  u64 fsize = (u64)(((u64)inode._upper_32size << 32) | (u64)inode.low_32size);

  // Once per READ_INTO request: the count is only final once fsize is known.
  if (p->into_shm && !p->sized) {
    u64 avail = (p->start_offset >= fsize) ? 0 : (fsize - p->start_offset);
    p->total_count = p->whole_file ? avail
                     : (p->total_count > avail) ? avail
                                                 : p->total_count;
    if (0 == p->total_count) {
      ext2fsd_finish(p, ERROR_SUCCESS, 0);
      return;
    }
    p->sized = true;
    if (p->total_count > PASS_MIN_BYTES) {
      pass_begin(p);
    }
  }
  if (PASS_NONE != p->pass) {
    pass_resolve(p, &inode, fsize);
    return;
  }
  if (p->into_shm && !p->shm_mapped) {
    err_t e;
    if (ERROR_SUCCESS != (e = pending_map_shm(p))) {
      ext2fsd_finish(p, e, 0);
      return;
    }
  }

  u8 *dest_base = p->into_shm ? p->shm_mapped : p->staged;
  for (;;) {
    u64 current_offset = p->start_offset + p->bytes_done;
    u64 still_want = p->total_count - p->bytes_done;
    if (current_offset >= fsize || 0 == still_want) {
      ext2fsd_finish(p, ERROR_SUCCESS, p->bytes_done);
      return;
    }
    u64 remaining = (still_want > fsize - current_offset)
                        ? (fsize - current_offset)
                        : still_want;
    u32 i = (u32)(current_offset / block_byte_size);
    u32 block_offset = (u32)(current_offset % block_byte_size);
    size_t len = ((remaining + block_offset) > block_byte_size)
                     ? (block_byte_size - block_offset)
                     : remaining;

    u32 block = get_block_async(&inode, i, &parked);
    if (parked) {
      return;
    }
    u8 *dest = dest_base + p->bytes_done;
    if (0 == block) {
      memset(dest, 0, len); // sparse hole
      p->bytes_done += len;
      continue;
    }
    u8 *cached = block_cache_lookup(block);
    if (cached) {
      memcpy(dest, cached + block_offset, len);
      p->bytes_done += len;
      continue;
    }
    u32 end = (u32)((current_offset + remaining + block_byte_size - 1) /
                    block_byte_size);
    if (!fetch_ahead(&inode, i, end)) {
      ext2fsd_finish(p, ERROR_GENERIC_TODO, p->bytes_done);
    }
    return;
  }
}

// The type nibble of i_mode.
#define EXT2_TYPE_MASK 0xF000
#define EXT2_S_IFDIR 0x4000

// Synchronous; client opens use ext2fsd_find_in_directory_async().
static bool find_inode_in_directory(u32 directory_inode, struct sv file,
                                    u32 *inode, direntry_header_t *entry) {
  if (sv_isempty(file)) {
    if (inode) {
      *inode = directory_inode;
    }
    return true;
  }

  u64 file_size;
  {
    inode_t dir_inode;
    get_inode_header(directory_inode, &dir_inode);
    if (EXT2_S_IFDIR != (dir_inode.types_permissions & EXT2_TYPE_MASK)) {
      return false;
    }
    file_size =
        (u64)(((u64)dir_inode._upper_32size << 32) | (u64)dir_inode.low_32size);
  }

  u8 block[4096];
  if (block_byte_size > sizeof(block)) {
    LOG("block size %u too large for static buffer\n",
           block_byte_size);
    return false;
  }
  (void)read_inode(directory_inode, block, block_byte_size, 0);

  direntry_header_t *dir;
  uintptr_t ptr = 0;
  uintptr_t block_offset = 0;

  for (; ptr + sizeof(direntry_header_t) <= file_size;
       ptr += dir->size, block_offset += dir->size) {
    if (block_offset >= block_byte_size) {
      block_offset %= block_byte_size;
      (void)read_inode(directory_inode, block, block_byte_size,
                       ptr - block_offset);
    }
    u8 *data_p = block + block_offset;

    dir = (direntry_header_t *)data_p;
    if (0 == dir->size) {
      break;
    }
    if (0 == dir->inode || 0 == dir->name_length) {
      continue;
    }
    if (sv_length(file) != dir->name_length) {
      continue;
    }
    if (0 == memcmp(data_p + sizeof(direntry_header_t), sv_buffer(file),
                    dir->name_length)) {
      if (entry) {
        memcpy(entry, data_p, sizeof(direntry_header_t));
      }
      if (inode) {
        *inode = dir->inode;
      }
      return true;
    }
  }
  return false;
}

static bool find_inode_from(u32 start, struct sv file, u32 *out_inode) {
  u32 cur_path_inode = start;

  if (sv_eq(file, C_TO_SV("/")) || sv_isempty(file)) {
    *out_inode = cur_path_inode;
    return true;
  }

  sv_try_eat(file, &file, C_TO_SV("/"));
  for (;;) {
    bool final = false;
    struct sv start = sv_split_delim(file, &file, '/');
    if (sv_isempty(file)) {
      final = true;
    }

    direntry_header_t entry;
    u32 new_inode;
    if (!find_inode_in_directory(cur_path_inode, start, &new_inode, &entry)) {
      return false;
    }
    cur_path_inode = new_inode;

    if (final) {
      break;
    }
    if (TYPE_INDICATOR_DIRECTORY != entry.type_indicator) {
      return false;
    }
  }
  *out_inode = cur_path_inode;
  return true;
}

static bool find_inode(struct sv file, u32 *out_inode) {
  return find_inode_from(EXT2_ROOT_INODE, file, out_inode);
}

static err_t parse_superblock(void) {
  if (!sda_read(superblock_raw, sizeof(superblock_raw),
               EXT2_SUPERBLOCK_SECTOR * SECTOR_SIZE)) {
    return ERROR_GENERIC_TODO;
  }
  memcpy(&superblock, superblock_raw, sizeof(superblock));

  block_byte_size = 1024 << superblock.block_size;

  if (0xEF53 != superblock.ext2_signature) {
    LOG("bad ext2 signature: %04x\n", superblock.ext2_signature);
    return ERROR_INVALID_FORMAT;
  }

  inode_size = (1 <= superblock.major_version) ? superblock.inode_size : 128;
  if (!cache_init()) {
    return ERROR_NO_MEMORY;
  }
  return ERROR_SUCCESS;
}

// --- Write path. Mutations only dirty cached blocks, so an allocation
// whose bitmap is resident has no yield point, which is what makes it
// atomic. ---

static bool sda_write(const void *buf, size_t length, size_t offset) {
  const u8 *p = buf;
  while (length > 0) {
    size_t chunk = length > FS_DATA_MAX ? FS_DATA_MAX : length;
    ssize_t n = pwrite(sda_fd, p, chunk, (off_t)offset);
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
    p += chunk;
    offset += chunk;
    length -= chunk;
  }
  return true;
}

// `kind` decides where this block sits in the flush order.
static bool write_block(u32 block, const void *buf, size_t size,
                        size_t offset, u8 kind) {
  int slot = cache_find(block);
  if (-1 == slot) {
    slot = cache_claim_slot();
    // A partial write has to start from what is already on disk; a
    // whole-block write defines every byte, so skip the read.
    if (!(0 == offset && size == block_byte_size) &&
        !sda_read(block_cache[slot].data, block_byte_size,
                  (size_t)block * block_byte_size)) {
      return false;
    }
    cache_install(slot, block);
  }
  memcpy(block_cache[slot].data + offset, buf, size);
  block_cache[slot].dirty = true;
  block_cache[slot].kind = kind;
  return true;
}

// A freshly allocated block's contents are defined entirely here, so
// this never reads the old block - it just installs zeroes.
static bool zero_block(u32 block) {
  int slot = cache_find(block);
  if (-1 == slot) {
    slot = cache_claim_slot();
    cache_install(slot, block);
  }
  memset(block_cache[slot].data, 0, block_byte_size);
  block_cache[slot].dirty = true;
  block_cache[slot].kind = CACHE_KIND_DATA;
  return true;
}

static bool flush_superblock(void) {
  superblock_dirty = true;
  return true;
}

// Submission order is device order: everything travels the one sda_fd
// channel, which ahcid takes in ring order.
static void ext2fsd_flush_dirty(void) {
  for (u8 kind = 0; kind < CACHE_KIND_COUNT; kind++) {
    for (int i = 0; i < block_cache_slots; i++) {
      if (!block_cache[i].valid || !block_cache[i].dirty ||
          block_cache[i].kind != kind) {
        continue;
      }
      if (writeback_submit(block_cache[i].block_num, block_cache[i].data)) {
        block_cache[i].dirty = false;
      }
    }
  }

  if (superblock_dirty) {
    memcpy(superblock_raw, &superblock, sizeof(superblock));
    if (sda_write(superblock_raw, sizeof(superblock_raw),
                  EXT2_SUPERBLOCK_SECTOR * SECTOR_SIZE)) {
      superblock_dirty = false;
    }
  }
}

static void ext2fsd_flush_all(void) {
  ext2fsd_flush_dirty();
  writeback_drain();
}

static bool write_group_descriptor(u32 group_index, const bgdt_t *bg) {
  u32 starting_block = (1024 == block_byte_size) ? 2 : 1;
  u32 block_index = (group_index * sizeof(bgdt_t)) / block_byte_size;
  u32 block_offset = (group_index * sizeof(bgdt_t)) % block_byte_size;
  return write_block(starting_block + block_index, bg, sizeof(bgdt_t),
                     block_offset, CACHE_KIND_ALLOC);
}

static u32 num_block_groups(void) {
  u32 usable = superblock.num_blocks - superblock.superblock_block_num;
  return (usable + superblock.num_blocks_group - 1) /
         superblock.num_blocks_group;
}

// i_blocks counts 512-byte sectors, indirect blocks included; e2fsck
// checks it.
static u32 sectors_per_block(void) { return block_byte_size / SECTOR_SIZE; }

static bool write_inode_header(u32 inode_index, const inode_t *inode) {
  u32 block_index;
  u32 block_offset;
  get_block_containing_inode(inode_index, &block_index, &block_offset);
  return write_block(block_index, inode, sizeof(inode_t), block_offset,
                     CACHE_KIND_INODE);
}

// Zeroed because an indirect block is read as pointers the moment it is
// linked in.
static bool alloc_block(u32 *out_block) {
  u32 groups = num_block_groups();
  u32 bpg = superblock.num_blocks_group;

  for (u32 g = 0; g < groups; g++) {
    bgdt_t bg;
    get_group_descriptor(g, &bg);
    if (0 == bg.num_unallocated_blocks_in_group) {
      continue;
    }
    u8 *bitmap = get_cached_block(bg.block_usage_bitmap);
    if (!bitmap) {
      return false;
    }

    // Bits past a short final group's real block count read as free.
    u32 group_first = superblock.superblock_block_num + g * bpg;
    u32 in_group = bpg;
    if (group_first + in_group > superblock.num_blocks) {
      in_group = superblock.num_blocks - group_first;
    }

    for (u32 bit = 0; bit < in_group; bit++) {
      if (bitmap[bit / 8] & (1 << (bit % 8))) {
        continue;
      }
      bitmap[bit / 8] |= (u8)(1 << (bit % 8));
      cache_mark_dirty(bg.block_usage_bitmap, CACHE_KIND_ALLOC);
      bg.num_unallocated_blocks_in_group--;
      if (!write_group_descriptor(g, &bg)) {
        return false;
      }
      superblock.num_blocks_unallocated--;
      if (!flush_superblock()) {
        return false;
      }
      *out_block = group_first + bit;
      return zero_block(*out_block);
    }
  }
  return false;
}

static bool free_block(u32 block) {
  u32 bpg = superblock.num_blocks_group;
  u32 rel = block - superblock.superblock_block_num;
  u32 g = rel / bpg;
  u32 bit = rel % bpg;

  bgdt_t bg;
  get_group_descriptor(g, &bg);
  u8 *bitmap = get_cached_block(bg.block_usage_bitmap);
  if (!bitmap) {
    return false;
  }
  if (!(bitmap[bit / 8] & (1 << (bit % 8)))) {
    return true; // already free
  }
  bitmap[bit / 8] &= (u8)~(1 << (bit % 8));
  cache_mark_dirty(bg.block_usage_bitmap, CACHE_KIND_ALLOC);
  bg.num_unallocated_blocks_in_group++;
  if (!write_group_descriptor(g, &bg)) {
    return false;
  }
  superblock.num_blocks_unallocated++;
  return flush_superblock();
}

static bool alloc_inode(u32 *out_inode, bool is_directory) {
  static u8 zeros[256];
  u32 groups = num_block_groups();
  u32 ipg = superblock.num_inodes_group;

  for (u32 g = 0; g < groups; g++) {
    bgdt_t bg;
    get_group_descriptor(g, &bg);
    if (0 == bg.num_unallocated_inodes_in_group) {
      continue;
    }
    u8 *bitmap = get_cached_block(bg.inode_usage_bitmap);
    if (!bitmap) {
      return false;
    }

    for (u32 bit = 0; bit < ipg; bit++) {
      if (bitmap[bit / 8] & (1 << (bit % 8))) {
        continue;
      }
      u32 inode_num = g * ipg + bit + 1; // inode numbers are 1-based
      if (inode_num <= superblock.num_inodes - superblock.num_inodes_unallocated
          && inode_num < EXT2_ROOT_INODE) {
        continue; // never hand out the reserved low inodes
      }
      bitmap[bit / 8] |= (u8)(1 << (bit % 8));
      cache_mark_dirty(bg.inode_usage_bitmap, CACHE_KIND_ALLOC);
      bg.num_unallocated_inodes_in_group--;
      if (is_directory) {
        bg.num_directories_group++;
      }
      if (!write_group_descriptor(g, &bg)) {
        return false;
      }
      superblock.num_inodes_unallocated--;
      if (!flush_superblock()) {
        return false;
      }

      // Clear all of inode_size, which exceeds inode_t, or the tail keeps
      // the last user's bytes.
      u32 block_index;
      u32 block_offset;
      get_block_containing_inode(inode_num, &block_index, &block_offset);
      size_t left = inode_size;
      while (left > 0) {
        size_t chunk = left > sizeof(zeros) ? sizeof(zeros) : left;
        if (!write_block(block_index, zeros, chunk, block_offset,
                         CACHE_KIND_INODE)) {
          return false;
        }
        block_offset += chunk;
        left -= chunk;
      }

      *out_inode = inode_num;
      return true;
    }
  }
  return false;
}

// One slot of an indirect block, allocating it on first use.
static u32 indirect_entry_get_or_alloc(u32 indirect_block, u32 index,
                                       inode_t *inode, bool *out_err) {
  u32 ptr = 0;
  if (!read_block(indirect_block, &ptr, sizeof(ptr),
                         index * sizeof(u32))) {
    *out_err = true;
    return 0;
  }
  if (0 != ptr) {
    return ptr;
  }
  if (!alloc_block(&ptr)) {
    *out_err = true;
    return 0;
  }
  if (!write_block(indirect_block, &ptr, sizeof(ptr), index * sizeof(u32),
                   CACHE_KIND_DATA)) {
    *out_err = true;
    return 0;
  }
  inode->num_disk_sectors += sectors_per_block();
  return ptr;
}

// get_block() that allocates what is missing. The caller writes the inode
// back.
static u32 get_or_alloc_block(inode_t *inode, u32 i, bool *out_err) {
  *out_err = false;
  u32 per_block = block_byte_size / sizeof(u32);

  if (i < 12) {
    if (0 == inode->block_pointers[i]) {
      u32 b;
      if (!alloc_block(&b)) {
        *out_err = true;
        return 0;
      }
      inode->block_pointers[i] = b;
      inode->num_disk_sectors += sectors_per_block();
    }
    return inode->block_pointers[i];
  }
  i -= 12;

  if (i < per_block) {
    if (0 == inode->single_indirect_block_pointer) {
      u32 b;
      if (!alloc_block(&b)) {
        *out_err = true;
        return 0;
      }
      inode->single_indirect_block_pointer = b;
      inode->num_disk_sectors += sectors_per_block();
    }
    return indirect_entry_get_or_alloc(inode->single_indirect_block_pointer, i,
                                       inode, out_err);
  }
  i -= per_block;

  if (i < per_block * per_block) {
    if (0 == inode->double_indirect_block_pointer) {
      u32 b;
      if (!alloc_block(&b)) {
        *out_err = true;
        return 0;
      }
      inode->double_indirect_block_pointer = b;
      inode->num_disk_sectors += sectors_per_block();
    }
    u32 mid = indirect_entry_get_or_alloc(
        inode->double_indirect_block_pointer, i / per_block, inode, out_err);
    if (*out_err) {
      return 0;
    }
    return indirect_entry_get_or_alloc(mid, i % per_block, inode, out_err);
  }

  *out_err = true; // no triple indirect
  return 0;
}

static void free_inode_block(u32 block, inode_t *inode) {
  free_block(block);
  u32 sectors = sectors_per_block();
  inode->num_disk_sectors =
      inode->num_disk_sectors > sectors ? inode->num_disk_sectors - sectors : 0;
}

static void free_indirect_tree(u32 indirect_block, int levels,
                               inode_t *inode) {
  if (0 == indirect_block) {
    return;
  }
  u32 per_block = block_byte_size / sizeof(u32);
  for (u32 i = 0; i < per_block; i++) {
    u32 ptr = 0;
    if (!read_block(indirect_block, &ptr, sizeof(ptr), i * sizeof(u32))) {
      break;
    }
    if (0 == ptr) {
      continue;
    }
    if (levels > 1) {
      free_indirect_tree(ptr, levels - 1, inode);
    } else {
      free_inode_block(ptr, inode);
    }
  }
  free_inode_block(indirect_block, inode);
}

// Frees the data blocks at index `first` and after within the tree under
// *indirect_block, which goes too, and becomes 0, when `first` is 0.
static void free_indirect_from(u32 *indirect_block, int levels, u64 first,
                               inode_t *inode) {
  if (0 == *indirect_block) {
    return;
  }
  if (0 == first) {
    free_indirect_tree(*indirect_block, levels, inode);
    *indirect_block = 0;
    return;
  }
  u64 per_block = block_byte_size / sizeof(u32);
  u64 span = levels > 1 ? per_block : 1;
  for (u64 i = first / span; i < per_block; i++) {
    u32 ptr = 0;
    if (!read_block(*indirect_block, &ptr, sizeof(ptr), i * sizeof(u32))) {
      return;
    }
    if (0 == ptr) {
      continue;
    }
    u32 kept = ptr;
    if (levels > 1) {
      free_indirect_from(&kept, levels - 1, i == first / span ? first % span : 0,
                         inode);
    } else {
      free_inode_block(ptr, inode);
      kept = 0;
    }
    if (kept != ptr) {
      (void)write_block(*indirect_block, &kept, sizeof(kept), i * sizeof(u32),
                        CACHE_KIND_DATA);
    }
  }
}

// Zeroes the rest of the last block, so growing again reads zeroes. The
// caller writes the inode back.
static void inode_truncate_to(inode_t *inode, u64 length) {
  u64 per_block = block_byte_size / sizeof(u32);
  u64 keep = (length + block_byte_size - 1) / block_byte_size;
  for (u64 i = keep; i < 12; i++) {
    if (0 != inode->block_pointers[i]) {
      free_inode_block(inode->block_pointers[i], inode);
      inode->block_pointers[i] = 0;
    }
  }
  u32 single = inode->single_indirect_block_pointer;
  free_indirect_from(&single, 1, keep > 12 ? keep - 12 : 0, inode);
  inode->single_indirect_block_pointer = single;
  u32 dbl = inode->double_indirect_block_pointer;
  free_indirect_from(&dbl, 2, keep > 12 + per_block ? keep - 12 - per_block : 0,
                     inode);
  inode->double_indirect_block_pointer = dbl;

  u32 tail = (u32)(length % block_byte_size);
  u32 last = 0 == tail ? 0 : get_block(inode, (u32)(keep - 1));
  if (0 != last) {
    static const u8 zeros[BLOCK_CACHE_BLOCK_MAX];
    (void)write_block(last, zeros, block_byte_size - tail, tail,
                      CACHE_KIND_DATA);
  }
  inode->low_32size = (u32)length;
  inode->_upper_32size = (u32)(length >> 32);
  if (0 == length) {
    inode->num_disk_sectors = 0;
  }
}

#define EXT2_INODE_MODE_REG 0x8000
#define EXT2_INODE_FLAG_INDEX 0x1000
#define TYPE_INDICATOR_REGULAR 1

static u32 direntry_space_needed(size_t name_length) {
  return (u32)((sizeof(direntry_header_t) + name_length + 3) & ~3u);
}

// Links `name` to `inode_num` in the directory `dir_inode_num`, either
// by splitting an existing entry's slack or by appending a fresh block.
static bool direntry_insert(u32 dir_inode_num, struct sv name, u32 inode_num,
                            u8 type_indicator) {
  static u8 block[BLOCK_CACHE_BLOCK_MAX];
  inode_t dir;
  get_inode_header(dir_inode_num, &dir);

  if (dir.flags & EXT2_INODE_FLAG_INDEX) {
    // A hashed directory: appending a linear entry would leave the
    // htree describing something that is no longer there.
    LOG("refusing to add to a hash-indexed directory (inode %u)\n",
        dir_inode_num);
    return false;
  }

  u32 needed = direntry_space_needed(sv_length(name));
  if (needed > block_byte_size) {
    return false;
  }
  u64 dir_size = ((u64)dir._upper_32size << 32) | (u64)dir.low_32size;
  u32 blocks = (u32)(dir_size / block_byte_size);

  for (u32 bi = 0; bi < blocks; bi++) {
    bool err = false;
    u32 blk = get_block(&dir, bi);
    if (0 == blk) {
      continue;
    }
    if (!read_block(blk, block, block_byte_size, 0)) {
      return false;
    }

    u32 off = 0;
    while (off + sizeof(direntry_header_t) <= block_byte_size) {
      direntry_header_t *e = (direntry_header_t *)(block + off);
      if (0 == e->size) {
        break;
      }
      u32 actual =
          (0 == e->inode) ? 0 : direntry_space_needed(e->name_length);
      if (e->size >= actual + needed) {
        u32 new_off;
        if (0 == actual) {
          // Unused entry with room: take it whole.
          new_off = off;
          needed = e->size;
        } else {
          new_off = off + actual;
          u16 tail = (u16)(e->size - actual);
          e->size = (u16)actual;
          direntry_header_t *n = (direntry_header_t *)(block + new_off);
          n->size = tail;
        }
        direntry_header_t *n = (direntry_header_t *)(block + new_off);
        n->inode = inode_num;
        n->name_length = (u8)sv_length(name);
        n->type_indicator = type_indicator;
        memcpy(block + new_off + sizeof(direntry_header_t), sv_buffer(name),
               sv_length(name));
        (void)err;
        return write_block(blk, block, block_byte_size, 0, CACHE_KIND_DATA);
      }
      off += e->size;
    }
  }

  // No slack anywhere: give the directory one more block, holding a
  // single entry that spans it.
  bool err = false;
  u32 blk = get_or_alloc_block(&dir, blocks, &err);
  if (err || 0 == blk) {
    return false;
  }
  memset(block, 0, block_byte_size);
  direntry_header_t *e = (direntry_header_t *)block;
  e->inode = inode_num;
  e->size = (u16)block_byte_size;
  e->name_length = (u8)sv_length(name);
  e->type_indicator = type_indicator;
  memcpy(block + sizeof(direntry_header_t), sv_buffer(name), sv_length(name));
  if (!write_block(blk, block, block_byte_size, 0, CACHE_KIND_DATA)) {
    return false;
  }

  // A directory's length is always a whole number of blocks.
  dir_size += block_byte_size;
  dir.low_32size = (u32)dir_size;
  dir._upper_32size = (u32)(dir_size >> 32);
  return write_inode_header(dir_inode_num, &dir);
}

// A connection can still name a directory that has been removed.
static err_t directory_accepts_entries(u32 dir_inode_num) {
  inode_t dir;
  get_inode_header(dir_inode_num, &dir);
  if (EXT2_S_IFDIR != (dir.types_permissions & EXT2_TYPE_MASK)) {
    return ERROR_NOT_A_DIRECTORY;
  }
  return 0 == dir.num_hard_links ? ERROR_NO_FILE : ERROR_SUCCESS;
}

// Splits "a/b/c" into the directory to operate in and the final name.
static bool resolve_parent(u32 start, const char *path, u32 *out_dir,
                           struct sv *out_name) {
  struct sv full = sv_init(path, strlen(path));
  // Trailing slashes are not part of the name ("foo/" names foo).
  while (sv_length(full) > 0 && '/' == sv_buffer(full)[sv_length(full) - 1]) {
    full = sv_init(sv_buffer(full), sv_length(full) - 1);
  }
  if (0 == sv_length(full)) {
    return false;
  }

  size_t cut = (size_t)-1;
  for (size_t i = sv_length(full); i > 0; i--) {
    if ('/' == sv_buffer(full)[i - 1]) {
      cut = i - 1;
      break;
    }
  }

  if ((size_t)-1 == cut) {
    *out_dir = start;
    *out_name = full;
    return true;
  }
  *out_name = sv_init(sv_buffer(full) + cut + 1, sv_length(full) - cut - 1);
  if (0 == sv_length(*out_name)) {
    return false;
  }
  struct sv parent = sv_init(sv_buffer(full), cut);
  if (0 == sv_length(parent)) {
    *out_dir = start;
    return true;
  }
  return find_inode_from(start, parent, out_dir);
}

static err_t ext2_create_file(u32 dir_inode_num, struct sv name,
                              u32 *out_inode) {
  if (0 == sv_length(name) || sv_length(name) > 255) {
    return ERROR_INVALID_ARGUMENT;
  }
  TRY(directory_accepts_entries(dir_inode_num));

  u32 inode_num;
  if (!alloc_inode(&inode_num, false)) {
    LOG("create '%.*s': no free inode\n", (int)sv_length(name),
        sv_buffer(name));
    return ERROR_EXHAUSTED;
  }

  inode_t inode;
  memset(&inode, 0, sizeof(inode));
  inode.types_permissions = EXT2_INODE_MODE_REG | 0644;
  inode.num_hard_links = 1;
  u32 now = (u32)(uptime_ms() / 1000);
  inode.creation_time = now;
  inode.last_access_time = now;
  inode.last_modification_time = now;
  if (!write_inode_header(inode_num, &inode)) {
    return ERROR_GENERIC_TODO;
  }

  if (!direntry_insert(dir_inode_num, name, inode_num,
                       TYPE_INDICATOR_REGULAR)) {
    inode.num_hard_links = 0;
    (void)write_inode_header(inode_num, &inode);
    LOG("create '%.*s': could not link into directory\n",
        (int)sv_length(name), sv_buffer(name));
    return ERROR_GENERIC_TODO;
  }

  *out_inode = inode_num;
  return ERROR_SUCCESS;
}

#define EXT2_INODE_MODE_DIR 0x4000

// The parent gains a link for "..", which e2fsck's pass 4 checks.
static err_t ext2_create_directory(u32 dir_inode_num, struct sv name,
                                   u32 *out_inode) {
  if (0 == sv_length(name) || sv_length(name) > 255) {
    return ERROR_INVALID_ARGUMENT;
  }
  TRY(directory_accepts_entries(dir_inode_num));
  if (block_byte_size > BLOCK_CACHE_BLOCK_MAX) {
    return ERROR_GENERIC_TODO;
  }

  u32 inode_num;
  if (!alloc_inode(&inode_num, true)) {
    return ERROR_EXHAUSTED;
  }

  inode_t inode;
  memset(&inode, 0, sizeof(inode));
  inode.types_permissions = EXT2_INODE_MODE_DIR | 0755;
  // Two: its own "." plus the entry the parent is about to gain.
  inode.num_hard_links = 2;
  u32 now = (u32)(uptime_ms() / 1000);
  inode.creation_time = now;
  inode.last_access_time = now;
  inode.last_modification_time = now;

  bool err = false;
  u32 block = get_or_alloc_block(&inode, 0, &err);
  if (err || 0 == block) {
    return ERROR_EXHAUSTED;
  }
  // A directory's length is always a whole number of blocks.
  inode.low_32size = block_byte_size;

  static u8 buf[BLOCK_CACHE_BLOCK_MAX];
  memset(buf, 0, block_byte_size);
  direntry_header_t *dot = (direntry_header_t *)buf;
  dot->inode = inode_num;
  dot->size = (u16)direntry_space_needed(1);
  dot->name_length = 1;
  dot->type_indicator = TYPE_INDICATOR_DIRECTORY;
  buf[sizeof(direntry_header_t)] = '.';

  direntry_header_t *dotdot = (direntry_header_t *)(buf + dot->size);
  dotdot->inode = dir_inode_num;
  // The last entry in a directory block spans the rest of it.
  dotdot->size = (u16)(block_byte_size - dot->size);
  dotdot->name_length = 2;
  dotdot->type_indicator = TYPE_INDICATOR_DIRECTORY;
  buf[dot->size + sizeof(direntry_header_t)] = '.';
  buf[dot->size + sizeof(direntry_header_t) + 1] = '.';

  if (!write_block(block, buf, block_byte_size, 0, CACHE_KIND_DATA)) {
    return ERROR_GENERIC_TODO;
  }
  if (!write_inode_header(inode_num, &inode)) {
    return ERROR_GENERIC_TODO;
  }

  if (!direntry_insert(dir_inode_num, name, inode_num,
                       TYPE_INDICATOR_DIRECTORY)) {
    inode.num_hard_links = 0;
    (void)write_inode_header(inode_num, &inode);
    return ERROR_GENERIC_TODO;
  }

  inode_t parent;
  get_inode_header(dir_inode_num, &parent);
  parent.num_hard_links++;
  if (!write_inode_header(dir_inode_num, &parent)) {
    return ERROR_GENERIC_TODO;
  }

  ASSIGN_PTR(out_inode, inode_num);
  return ERROR_SUCCESS;
}

// Unlinks `name` from a directory by folding its slot into the
// preceding entry's rec_len, which is how ext2 marks an entry gone.
// *out_inode is what it pointed at.
static bool direntry_remove(u32 dir_inode_num, struct sv name,
                            u32 *out_inode, u8 *out_type) {
  static u8 block[BLOCK_CACHE_BLOCK_MAX];
  inode_t dir;
  get_inode_header(dir_inode_num, &dir);
  if (dir.flags & EXT2_INODE_FLAG_INDEX) {
    return false;
  }
  u64 dir_size = ((u64)dir._upper_32size << 32) | (u64)dir.low_32size;
  u32 blocks = (u32)(dir_size / block_byte_size);

  for (u32 bi = 0; bi < blocks; bi++) {
    u32 blk = get_block(&dir, bi);
    if (0 == blk || !read_block(blk, block, block_byte_size, 0)) {
      continue;
    }
    u32 off = 0;
    u32 prev = (u32)-1;
    while (off + sizeof(direntry_header_t) <= block_byte_size) {
      direntry_header_t *e = (direntry_header_t *)(block + off);
      if (0 == e->size) {
        break;
      }
      if (0 != e->inode && sv_length(name) == e->name_length &&
          0 == memcmp(block + off + sizeof(direntry_header_t),
                      sv_buffer(name), e->name_length)) {
        ASSIGN_PTR(out_inode, e->inode);
        ASSIGN_PTR(out_type, e->type_indicator);
        if ((u32)-1 == prev) {
          // First in the block: nothing to merge into, so blank it and
          // leave it as a hole direntry_insert() can reuse.
          e->inode = 0;
          e->name_length = 0;
        } else {
          direntry_header_t *p = (direntry_header_t *)(block + prev);
          p->size = (u16)(p->size + e->size);
        }
        return write_block(blk, block, block_byte_size, 0, CACHE_KIND_DATA);
      }
      prev = off;
      off += e->size;
    }
  }
  return false;
}

// True if a directory holds nothing but "." and "..".
static bool directory_is_empty(u32 inode_num) {
  static u8 block[BLOCK_CACHE_BLOCK_MAX];
  inode_t dir;
  get_inode_header(inode_num, &dir);
  u64 dir_size = ((u64)dir._upper_32size << 32) | (u64)dir.low_32size;
  u32 blocks = (u32)(dir_size / block_byte_size);

  for (u32 bi = 0; bi < blocks; bi++) {
    u32 blk = get_block(&dir, bi);
    if (0 == blk || !read_block(blk, block, block_byte_size, 0)) {
      continue;
    }
    u32 off = 0;
    while (off + sizeof(direntry_header_t) <= block_byte_size) {
      direntry_header_t *e = (direntry_header_t *)(block + off);
      if (0 == e->size) {
        break;
      }
      if (0 != e->inode && 0 != e->name_length) {
        const char *n = (const char *)(block + off + sizeof(direntry_header_t));
        bool dot = (1 == e->name_length && '.' == n[0]);
        bool dotdot = (2 == e->name_length && '.' == n[0] && '.' == n[1]);
        if (!dot && !dotdot) {
          return false;
        }
      }
      off += e->size;
    }
  }
  return true;
}

static bool free_inode_number(u32 inode_num, bool is_directory) {
  u32 ipg = superblock.num_inodes_group;
  u32 g = (inode_num - 1) / ipg;
  u32 bit = (inode_num - 1) % ipg;

  bgdt_t bg;
  get_group_descriptor(g, &bg);
  u8 *bitmap = get_cached_block(bg.inode_usage_bitmap);
  if (!bitmap) {
    return false;
  }
  if (!(bitmap[bit / 8] & (1 << (bit % 8)))) {
    return true;
  }
  bitmap[bit / 8] &= (u8)~(1 << (bit % 8));
  cache_mark_dirty(bg.inode_usage_bitmap, CACHE_KIND_ALLOC);
  bg.num_unallocated_inodes_in_group++;
  if (is_directory && bg.num_directories_group > 0) {
    bg.num_directories_group--;
  }
  if (!write_group_descriptor(g, &bg)) {
    return false;
  }
  superblock.num_inodes_unallocated++;
  return flush_superblock();
}

// --- fs_server_ops: every open gets a channel bound to its inode. ---

#define OPEN_CONNS_INITIAL_CAP 32
struct open_conn {
  int od;
  u32 inode_num;
};
static struct open_conn *open_conns;
static size_t num_open_conns;
static size_t open_conns_cap;

static bool remember_open_conn(int od, u32 inode_num) {
  if (num_open_conns == open_conns_cap) {
    size_t new_cap =
        open_conns_cap ? open_conns_cap * 2 : OPEN_CONNS_INITIAL_CAP;
    struct open_conn *grown =
        realloc(open_conns, new_cap * sizeof(*grown));
    if (!grown) {
      return false;
    }
    open_conns = grown;
    open_conns_cap = new_cap;
  }
  open_conns[num_open_conns].od = od;
  open_conns[num_open_conns].inode_num = inode_num;
  num_open_conns++;
  return true;
}

static bool find_open_conn(int od, u32 *inode_num) {
  for (size_t i = 0; i < num_open_conns; i++) {
    if (open_conns[i].od == od) {
      *inode_num = open_conns[i].inode_num;
      return true;
    }
  }
  return false;
}

static void forget_open_conn(int od) {
  for (size_t i = 0; i < num_open_conns; i++) {
    if (open_conns[i].od != od) {
      continue;
    }
    // Nothing indexes open_conns by position.
    open_conns[i] = open_conns[num_open_conns - 1];
    num_open_conns--;
    return;
  }
}

static bool inode_is_open(u32 inode_num) {
  for (size_t i = 0; i < num_open_conns; i++) {
    if (open_conns[i].inode_num == inode_num) {
      return true;
    }
  }
  return false;
}

// An inode with no links lives until its last connection closes.
static err_t inode_release_if_unused(u32 inode_num) {
  inode_t inode;
  get_inode_header(inode_num, &inode);
  if (0 != inode.num_hard_links || 0 == inode.types_permissions ||
      inode_is_open(inode_num)) {
    return ERROR_SUCCESS;
  }
  bool is_directory =
      EXT2_S_IFDIR == (inode.types_permissions & EXT2_TYPE_MASK);
  pass_invalidate(inode_num);
  inode_truncate_to(&inode, 0);
  // No dtime: e2fsck reads one below s_inodes_count as an orphan-list
  // link, and our clock is seconds since boot.
  memset(&inode, 0, sizeof(inode));
  if (!write_inode_header(inode_num, &inode) ||
      !free_inode_number(inode_num, is_directory)) {
    return ERROR_GENERIC_TODO;
  }
  return ERROR_SUCCESS;
}

static err_t inode_drop_link(u32 inode_num) {
  inode_t inode;
  get_inode_header(inode_num, &inode);
  if (inode.num_hard_links > 0) {
    inode.num_hard_links--;
  }
  if (!write_inode_header(inode_num, &inode)) {
    return ERROR_GENERIC_TODO;
  }
  return inode_release_if_unused(inode_num);
}

static bool inode_add_links(u32 inode_num, int delta) {
  inode_t inode;
  get_inode_header(inode_num, &inode);
  int links = (int)inode.num_hard_links + delta;
  inode.num_hard_links = (u16)(links > 0 ? links : 0);
  return write_inode_header(inode_num, &inode);
}

static void ext2fsd_on_conn_closed(int od) {
  u32 inode_num;
  bool had = find_open_conn(od, &inode_num);
  forget_open_conn(od);
  close(od);
  err_t e;
  if (had && ERROR_SUCCESS != (e = inode_release_if_unused(inode_num))) {
    LOG("releasing unlinked inode %u failed: %s (%d)\n", inode_num,
        error_name(e), e);
  }
}

// --- Async open: resolved one path component at a time through the
// same cache and fetches as the read path. ---
#define PENDING_OPEN_MAX 64
struct pending_open {
  bool in_use;
  char path[FS_PATH_MAX];
  size_t path_len;
  // An inode, not a path: a renamed directory keeps serving the same
  // files, and one deleted and recreated at the same name is gone.
  u32 start_inode;

  bool started;
  u32 cur_inode;

  // Both point into path[] above, never into the static request buffer.
  bool have_component;
  struct sv remaining;
  struct sv component;
  bool final_component;

  // Resumption state for searching cur_inode, reset per directory.
  bool have_dir_inode;
  inode_t dir_inode;
  u64 dir_file_size;
  u64 search_ptr;

  int flags;

  u64 client_request_id;
  int client_reply;
  // The connection the client offered, served from here on if the open
  // succeeds.
  int connection;
};
static struct pending_open pending_opens[PENDING_OPEN_MAX];

static void ext2fsd_resolve_open(struct pending_open *p);

static void ext2fsd_retry_pending_opens(void) {
  for (int i = 0; i < PENDING_OPEN_MAX; i++) {
    if (pending_opens[i].in_use) {
      ext2fsd_resolve_open(&pending_opens[i]);
    }
  }
}

// Searches p->cur_inode's directory data for p->component, resuming
// from p->search_ptr on retry. Check *out_parked first: when set, a
// disk round trip is needed and nothing else is valid.
static void ext2fsd_find_in_directory_async(struct pending_open *p,
                                            bool *out_found, u32 *out_inode,
                                            u8 *out_type, bool *out_parked) {
  *out_parked = false;

  if (sv_isempty(p->component)) {
    // A doubled '/': stay in this directory.
    *out_found = true;
    *out_inode = p->cur_inode;
    *out_type = TYPE_INDICATOR_DIRECTORY;
    return;
  }

  if (!p->have_dir_inode) {
    bool parked = false;
    get_inode_header_async(p->cur_inode, &p->dir_inode, &parked);
    if (parked) {
      *out_parked = true;
      return;
    }
    if (EXT2_S_IFDIR != (p->dir_inode.types_permissions & EXT2_TYPE_MASK)) {
      *out_found = false;
      return;
    }
    p->dir_file_size = (u64)(((u64)p->dir_inode._upper_32size << 32) |
                             (u64)p->dir_inode.low_32size);
    p->have_dir_inode = true;
    p->search_ptr = 0;
  }

  while (p->search_ptr + sizeof(direntry_header_t) <= p->dir_file_size) {
    u32 block_index = (u32)(p->search_ptr / block_byte_size);
    u32 block_offset = (u32)(p->search_ptr % block_byte_size);

    bool parked = false;
    u32 block_num = get_block_async(&p->dir_inode, block_index, &parked);
    if (parked) {
      *out_parked = true;
      return;
    }
    if (0 == block_num) {
      break;
    }
    u8 *data = get_cached_block_async(block_num, &parked);
    if (parked) {
      *out_parked = true;
      return;
    }
    if (!data) {
      break;
    }

    direntry_header_t *dir = (direntry_header_t *)(data + block_offset);
    if (0 == dir->size) {
      break;
    }
    if (0 != dir->inode && 0 != dir->name_length &&
        sv_length(p->component) == dir->name_length &&
        0 == memcmp(data + block_offset + sizeof(direntry_header_t),
                    sv_buffer(p->component), dir->name_length)) {
      *out_found = true;
      *out_inode = dir->inode;
      *out_type = dir->type_indicator;
      return;
    }
    p->search_ptr += dir->size;
  }

  *out_found = false;
}

static void ext2fsd_open_finish(struct pending_open *p, err_t status,
                                u32 inode_num) {
  // O_TRUNC is the server's to honour: it releases blocks.
  if (ERROR_SUCCESS == status && (p->flags & O_TRUNC)) {
    inode_t inode;
    get_inode_header(inode_num, &inode);
    if (0 != (inode.types_permissions & EXT2_INODE_MODE_REG)) {
      pass_invalidate(inode_num);
      inode_truncate_to(&inode, 0);
      if (!write_inode_header(inode_num, &inode)) {
        status = ERROR_GENERIC_TODO;
      }
    }
  }
  #if EXT2FSD_DIAG_LOGGING
  LOG("DIAG client open complete request_id=%lu status=%d inode=%u\n",
      (unsigned long)p->client_request_id, status, inode_num);
  #endif
  if (ERROR_SUCCESS == status) {
    if (!remember_open_conn(p->connection, inode_num)) {
      LOG("open refused: out of memory growing open_conns\n");
      status = ERROR_NO_MEMORY;
    } else {
      // NULL scope: the inode just recorded is this connection's
      // identity, so libfsserver must not also track a path for it.
      fs_server_add_client_under(p->connection, NULL, p->flags);
    }
  }
  if (ERROR_SUCCESS != status) {
    close(p->connection);
  }

  fs_server_reply(p->client_request_id, p->client_reply, status, NULL, 0, -1);
  p->in_use = false;
}

// Resumable find_inode(), entered once per retry.
static void ext2fsd_resolve_open(struct pending_open *p) {
  for (;;) {
    if (!p->started) {
      p->started = true;
      p->cur_inode = p->start_inode;
      struct sv file = sv_init(p->path, p->path_len);
      if (sv_eq(file, C_TO_SV("/")) || sv_isempty(file)) {
        ext2fsd_open_finish(p, (p->flags & O_TRUNC) ? ERROR_IS_A_DIRECTORY
                                                    : ERROR_SUCCESS,
                            p->cur_inode);
        return;
      }
      sv_try_eat(file, &file, C_TO_SV("/"));
      p->remaining = file;
      p->have_component = false;
    }

    if (!p->have_component) {
      struct sv file = p->remaining;
      struct sv start = sv_split_delim(file, &file, '/');
      p->component = start;
      p->remaining = file;
      p->final_component = sv_isempty(file);
      p->have_component = true;
      p->have_dir_inode = false;
    }

    bool found = false;
    bool parked = false;
    u32 new_inode = 0;
    u8 type = 0;
    ext2fsd_find_in_directory_async(p, &found, &new_inode, &type, &parked);
    if (parked) {
      return;
    }
    if (!found) {
      if (p->final_component && (p->flags & O_CREAT) &&
          '/' == p->path[p->path_len - 1]) {
        ext2fsd_open_finish(p, ERROR_IS_A_DIRECTORY, 0);
        return;
      }
      if (p->final_component && (p->flags & O_CREAT)) {
        u32 created = 0;
        err_t rc = ext2_create_file(p->cur_inode, p->component, &created);
        ext2fsd_open_finish(p, rc, created);
        return;
      }
      ext2fsd_open_finish(p, ERROR_NO_FILE, 0);
      return;
    }

    p->cur_inode = new_inode;

    if (p->final_component) {
      bool wants_dir = '/' == p->path[p->path_len - 1] ||
                       0 != (p->flags & O_DIRECTORY);
      if (wants_dir && TYPE_INDICATOR_DIRECTORY != type) {
        ext2fsd_open_finish(p, ERROR_NOT_A_DIRECTORY, 0);
        return;
      }
      if ((p->flags & O_CREAT) && (p->flags & O_EXCL)) {
        ext2fsd_open_finish(p, ERROR_FILE_ALREADY_EXISTS, 0);
        return;
      }
      // O_WRITE alone stays legal: a writable directory connection is the
      // write capability for the subtree beneath it.
      if (TYPE_INDICATOR_DIRECTORY == type && (p->flags & O_TRUNC)) {
        ext2fsd_open_finish(p, ERROR_IS_A_DIRECTORY, 0);
        return;
      }
      ext2fsd_open_finish(p, ERROR_SUCCESS, p->cur_inode);
      return;
    }
    if (TYPE_INDICATOR_DIRECTORY != type) {
      ext2fsd_open_finish(p, ERROR_NOT_A_DIRECTORY, 0);
      return;
    }
    p->have_component = false;
  }
}

// Always ERROR_OPEN_WOULD_BLOCK: ext2fsd_open_finish() sends every reply.
static err_t ext2fsd_open(int connection, const char *path, int flags,
                          int *out_client, int *out_server, u64 request_id,
                          int reply) {
  (void)out_client;
  (void)out_server;

  // find_open_conn() misses only on the root attach connection.
  u32 start_inode;
  if (!find_open_conn(connection, &start_inode)) {
    start_inode = EXT2_ROOT_INODE;
  }

  int offered = fs_server_take_offered();
  if (-1 == offered) {
    return ERROR_INVALID_ARGUMENT;
  }

  #if EXT2FSD_DIAG_LOGGING
  LOG("DIAG client open create request_id=%lu path=%s\n",
      (unsigned long)request_id, path);
  #endif

  int slot = -1;
  for (int i = 0; i < PENDING_OPEN_MAX; i++) {
    if (!pending_opens[i].in_use) {
      slot = i;
      break;
    }
  }
  if (-1 == slot) {
    close(offered);
    return ERROR_EXHAUSTED;
  }

  struct pending_open *p = &pending_opens[slot];
  memset(p, 0, sizeof(*p));
  p->in_use = true;
  size_t len = strlen(path);
  if (len >= sizeof(p->path)) {
    len = sizeof(p->path) - 1;
  }
  memcpy(p->path, path, len);
  p->path[len] = '\0';
  p->path_len = len;
  p->start_inode = start_inode;
  p->flags = flags;
  p->client_request_id = request_id;
  p->client_reply = reply;
  p->connection = offered;

  ext2fsd_resolve_open(p);
  return ERROR_OPEN_WOULD_BLOCK;
}

// Always ERROR_READ_WOULD_BLOCK: ext2fsd_finish() sends every reply.
static err_t ext2fsd_read(int connection, void *buf, size_t count,
                          size_t offset, size_t *out_len, u64 request_id,
                          int reply) {
  (void)buf;
  (void)out_len;

  u32 inode_num;
  if (!find_open_conn(connection, &inode_num)) {
    return ERROR_INVALID_ARGUMENT;
  }

  if (count > PENDING_STAGED_MAX) {
    count = PENDING_STAGED_MAX;
  }

  #if EXT2FSD_DIAG_LOGGING
  LOG("DIAG client read create request_id=%lu inode=%u offset=%lu "
      "count=%lu\n",
      (unsigned long)request_id, inode_num, (unsigned long)offset,
      (unsigned long)count);
  #endif

  struct pending_request *p = pending_find_free_slot();
  if (p) {
    pending_dispatch(p, false, false, -1, inode_num, count, offset, request_id,
                     reply);
    return ERROR_READ_WOULD_BLOCK;
  }

  struct queued_read q = {
      .into_shm = false,
      .whole_file = false,
      .shm = -1,
      .inode_num = inode_num,
      .total_count = count,
      .start_offset = offset,
      .client_request_id = request_id,
      .client_reply = reply,
  };
  if (!queued_read_push(q)) {
    return ERROR_NO_MEMORY;
  }
  return ERROR_READ_WOULD_BLOCK;
}

// The mapping waits for ext2fsd_resolve(): with count == 0 the size is
// unknown until the inode resolves.
static err_t ext2fsd_read_into(int connection, int shm, size_t count,
                               size_t offset, u64 request_id, int reply) {
  u32 inode_num;
  if (!find_open_conn(connection, &inode_num)) {
    close(shm);
    return ERROR_INVALID_ARGUMENT;
  }

  bool whole_file = (0 == count);

  #if EXT2FSD_DIAG_LOGGING
  LOG("DIAG client read_into create request_id=%lu inode=%u offset=%lu "
      "count=%lu whole_file=%d\n",
      (unsigned long)request_id, inode_num, (unsigned long)offset,
      (unsigned long)count, whole_file);
  #endif

  struct pending_request *p = pending_find_free_slot();
  if (p) {
    pending_dispatch(p, true, whole_file, shm, inode_num, count, offset,
                     request_id, reply);
    return ERROR_READ_WOULD_BLOCK;
  }

  struct queued_read q = {
      .into_shm = true,
      .whole_file = whole_file,
      .shm = shm,
      .inode_num = inode_num,
      .total_count = count, // finalized in ext2fsd_resolve() if whole_file
      .start_offset = offset,
      .client_request_id = request_id,
      .client_reply = reply,
  };
  if (!queued_read_push(q)) {
    close(shm);
    return ERROR_NO_MEMORY;
  }
  return ERROR_READ_WOULD_BLOCK;
}

static err_t ext2fsd_write(int connection, const void *buf, size_t count,
                           size_t offset, size_t *out_len, u64 request_id,
                           int reply) {
  (void)request_id;
  (void)reply;

  u32 inode_num;
  if (!find_open_conn(connection, &inode_num)) {
    return ERROR_INVALID_ARGUMENT;
  }

  inode_t inode;
  get_inode_header(inode_num, &inode);
  if (EXT2_S_IFDIR == (inode.types_permissions & EXT2_TYPE_MASK)) {
    return ERROR_IS_A_DIRECTORY;
  }
  u64 size = ((u64)inode._upper_32size << 32) | (u64)inode.low_32size;

  u64 per_block = block_byte_size / sizeof(u32);
  u64 max_size = (12 + per_block + per_block * per_block) * block_byte_size;
  if (count > 0 && offset >= max_size) {
    return ERROR_WRITE_EXCEEDS_BOUNDS;
  }
  if (count > max_size - offset) {
    count = (size_t)(max_size - offset);
  }

  const u8 *src = buf;
  size_t written = 0;
  while (written < count) {
    u32 logical = (u32)((offset + written) / block_byte_size);
    size_t block_offset = (offset + written) % block_byte_size;
    size_t chunk = block_byte_size - block_offset;
    if (chunk > count - written) {
      chunk = count - written;
    }

    bool err = false;
    u32 block = get_or_alloc_block(&inode, logical, &err);
    if (err || 0 == block) {
      break;
    }
    if (!write_block(block, src + written, chunk, block_offset,
                     CACHE_KIND_DATA)) {
      break;
    }
    written += chunk;
  }

  if (written > 0 && offset + written > size) {
    size = offset + written;
    inode.low_32size = (u32)size;
    inode._upper_32size = (u32)(size >> 32);
  }
  if (written > 0) {
    inode.last_modification_time = (u32)(uptime_ms() / 1000);
  }
  if (!write_inode_header(inode_num, &inode)) {
    return ERROR_GENERIC_TODO;
  }

  *out_len = written;
  if (0 == written && count > 0) {
    return ERROR_EXHAUSTED;
  }
  return ERROR_SUCCESS;
}

static err_t ext2fsd_sync(int connection) {
  (void)connection;
  ext2fsd_flush_all();
  if (0 != writeback_failures) {
    return ERROR_GENERIC_TODO;
  }
  return ERROR_SUCCESS;
}

static err_t ext2fsd_mkdir(int connection, const char *path, int mode) {
  u32 start;
  if (!find_open_conn(connection, &start)) {
    start = EXT2_ROOT_INODE;
  }
  (void)mode; // open()/mkdir() mode never reaches a server
  u32 dir;
  struct sv name;
  if (!resolve_parent(start, path, &dir, &name)) {
    return ERROR_NO_FILE;
  }
  u32 existing;
  if (find_inode_in_directory(dir, name, &existing, NULL)) {
    return ERROR_FILE_ALREADY_EXISTS;
  }
  return ext2_create_directory(dir, name, NULL);
}

static err_t ext2fsd_unlink(int connection, const char *path) {
  u32 start;
  if (!find_open_conn(connection, &start)) {
    start = EXT2_ROOT_INODE;
  }
  u32 dir;
  struct sv name;
  if (!resolve_parent(start, path, &dir, &name)) {
    return ERROR_NO_FILE;
  }

  u32 target = 0;
  u8 type = 0;
  direntry_header_t entry;
  if (!find_inode_in_directory(dir, name, &target, &entry)) {
    return ERROR_NO_FILE;
  }
  if (TYPE_INDICATOR_DIRECTORY == entry.type_indicator) {
    return ERROR_PERMISSION_DENIED; // rmdir's job
  }
  if (!direntry_remove(dir, name, &target, &type)) {
    return ERROR_GENERIC_TODO;
  }
  return inode_drop_link(target);
}

static err_t ext2fsd_rmdir(int connection, const char *path) {
  u32 start;
  if (!find_open_conn(connection, &start)) {
    start = EXT2_ROOT_INODE;
  }
  u32 dir;
  struct sv name;
  if (!resolve_parent(start, path, &dir, &name)) {
    return ERROR_NO_FILE;
  }

  u32 target = 0;
  direntry_header_t entry;
  if (!find_inode_in_directory(dir, name, &target, &entry)) {
    return ERROR_NO_FILE;
  }
  if (TYPE_INDICATOR_DIRECTORY != entry.type_indicator) {
    return ERROR_NOT_A_DIRECTORY;
  }
  if (EXT2_ROOT_INODE == target) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (!directory_is_empty(target)) {
    return ERROR_FILE_ALREADY_EXISTS;
  }

  u8 type = 0;
  if (!direntry_remove(dir, name, &target, &type)) {
    return ERROR_GENERIC_TODO;
  }
  // "." and the parent's entry; the parent loses the removed "..".
  if (!inode_add_links(target, -2) || !inode_add_links(dir, -1)) {
    return ERROR_GENERIC_TODO;
  }
  return inode_release_if_unused(target);
}

// A cookie is a record's offset, stable because records never move; one can
// be folded into its predecessor, so a block is always walked from its start.
static err_t ext2fsd_getdent(int connection, u64 cookie,
                             struct fs_dirents *out) {
  u32 inode_num;
  if (!find_open_conn(connection, &inode_num)) {
    return ERROR_INVALID_OD;
  }

  inode_t dir_inode;
  get_inode_header(inode_num, &dir_inode);
  if (EXT2_S_IFDIR != (dir_inode.types_permissions & EXT2_TYPE_MASK)) {
    return ERROR_NOT_A_DIRECTORY;
  }
  u64 dir_size =
      (u64)(((u64)dir_inode._upper_32size << 32) | (u64)dir_inode.low_32size);

  static u8 block[BLOCK_CACHE_BLOCK_MAX];
  for (u64 bi = cookie / block_byte_size; bi * block_byte_size < dir_size;
       bi++) {
    u32 blk = get_block(&dir_inode, (u32)bi);
    if (0 == blk || !read_block(blk, block, block_byte_size, 0)) {
      continue;
    }
    u64 base = bi * block_byte_size;
    u32 off = 0;
    while (off + sizeof(direntry_header_t) <= block_byte_size) {
      direntry_header_t *e = (direntry_header_t *)(block + off);
      if (e->size < sizeof(direntry_header_t) ||
          off + e->size > block_byte_size) {
        break;
      }
      if (base + off >= cookie && 0 != e->inode && 0 != e->name_length &&
          !fs_dirents_put(out, base + off + e->size, e->inode,
                          (const char *)block + off + sizeof(direntry_header_t),
                          e->name_length)) {
        return ERROR_SUCCESS;
      }
      off += e->size;
    }
  }
  return 0 == out->used ? ERROR_END_OF_DIRECTORY : ERROR_SUCCESS;
}

static bool direntry_set_inode(u32 dir_inode_num, struct sv name, u32 inode_num,
                               u8 type_indicator) {
  static u8 block[BLOCK_CACHE_BLOCK_MAX];
  inode_t dir;
  get_inode_header(dir_inode_num, &dir);
  u64 dir_size = ((u64)dir._upper_32size << 32) | (u64)dir.low_32size;
  u32 blocks = (u32)(dir_size / block_byte_size);

  for (u32 bi = 0; bi < blocks; bi++) {
    u32 blk = get_block(&dir, bi);
    if (0 == blk || !read_block(blk, block, block_byte_size, 0)) {
      continue;
    }
    u32 off = 0;
    while (off + sizeof(direntry_header_t) <= block_byte_size) {
      direntry_header_t *e = (direntry_header_t *)(block + off);
      if (e->size < sizeof(direntry_header_t) ||
          off + e->size > block_byte_size) {
        break;
      }
      if (0 != e->inode && sv_length(name) == e->name_length &&
          0 == memcmp(block + off + sizeof(direntry_header_t),
                      sv_buffer(name), e->name_length)) {
        e->inode = inode_num;
        e->type_indicator = type_indicator;
        return write_block(blk, e, sizeof(*e), off, CACHE_KIND_DATA);
      }
      off += e->size;
    }
  }
  return false;
}

static bool inode_is_directory(u32 inode_num) {
  inode_t inode;
  get_inode_header(inode_num, &inode);
  return EXT2_S_IFDIR == (inode.types_permissions & EXT2_TYPE_MASK);
}

// True if `inode_num` is `ancestor` or somewhere beneath it.
static bool directory_is_within(u32 inode_num, u32 ancestor) {
  for (int depth = 0; depth < 4096; depth++) {
    if (inode_num == ancestor) {
      return true;
    }
    if (EXT2_ROOT_INODE == inode_num) {
      return false;
    }
    u32 parent;
    if (!find_inode_in_directory(inode_num, C_TO_SV(".."), &parent, NULL)) {
      return false;
    }
    inode_num = parent;
  }
  return true;
}

static bool ends_in_slash(const char *path) {
  size_t n = strlen(path);
  return n > 0 && '/' == path[n - 1];
}

static err_t ext2fsd_rename(int connection, const char *from, const char *to) {
  u32 start;
  if (!find_open_conn(connection, &start)) {
    start = EXT2_ROOT_INODE;
  }
  u32 from_dir, to_dir;
  struct sv from_name, to_name;
  if (!resolve_parent(start, from, &from_dir, &from_name) ||
      !resolve_parent(start, to, &to_dir, &to_name)) {
    return ERROR_NO_FILE;
  }
  if (!inode_is_directory(from_dir)) {
    return ERROR_NOT_A_DIRECTORY;
  }
  TRY(directory_accepts_entries(to_dir));

  u32 source;
  direntry_header_t source_entry;
  if (!find_inode_in_directory(from_dir, from_name, &source, &source_entry)) {
    return ERROR_NO_FILE;
  }
  u8 type = source_entry.type_indicator;
  bool moving_directory = TYPE_INDICATOR_DIRECTORY == type;
  if (!moving_directory && (ends_in_slash(from) || ends_in_slash(to))) {
    return ERROR_NOT_A_DIRECTORY;
  }

  u32 target = 0;
  direntry_header_t target_entry;
  bool replacing =
      find_inode_in_directory(to_dir, to_name, &target, &target_entry);
  if (replacing) {
    if (target == source) {
      return ERROR_SUCCESS;
    }
    bool target_is_directory =
        TYPE_INDICATOR_DIRECTORY == target_entry.type_indicator;
    if (moving_directory && !target_is_directory) {
      return ERROR_NOT_A_DIRECTORY;
    }
    if (!moving_directory && target_is_directory) {
      return ERROR_IS_A_DIRECTORY;
    }
    if (target_is_directory && !directory_is_empty(target)) {
      return ERROR_FILE_ALREADY_EXISTS;
    }
  } else if (sv_length(to_name) > 255) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (moving_directory && directory_is_within(to_dir, source)) {
    return ERROR_INVALID_ARGUMENT;
  }

  // The new name first: a crash in between leaves two links, not none.
  if (replacing ? !direntry_set_inode(to_dir, to_name, source, type)
                : !direntry_insert(to_dir, to_name, source, type)) {
    return ERROR_GENERIC_TODO;
  }
  u32 removed;
  u8 removed_type;
  if (!direntry_remove(from_dir, from_name, &removed, &removed_type)) {
    return ERROR_GENERIC_TODO;
  }

  if (moving_directory && from_dir != to_dir) {
    if (!direntry_set_inode(source, C_TO_SV(".."), to_dir,
                            TYPE_INDICATOR_DIRECTORY) ||
        !inode_add_links(from_dir, -1) || !inode_add_links(to_dir, 1)) {
      return ERROR_GENERIC_TODO;
    }
  }
  if (!replacing) {
    return ERROR_SUCCESS;
  }
  if (TYPE_INDICATOR_DIRECTORY == target_entry.type_indicator) {
    if (!inode_add_links(target, -2) || !inode_add_links(to_dir, -1)) {
      return ERROR_GENERIC_TODO;
    }
    return inode_release_if_unused(target);
  }
  return inode_drop_link(target);
}

static err_t ext2fsd_truncate(int connection, u64 length) {
  u32 inode_num;
  if (!find_open_conn(connection, &inode_num)) {
    return ERROR_INVALID_OD;
  }
  inode_t inode;
  get_inode_header(inode_num, &inode);
  if (EXT2_S_IFDIR == (inode.types_permissions & EXT2_TYPE_MASK)) {
    return ERROR_INVALID_ARGUMENT;
  }
  u64 per_block = block_byte_size / sizeof(u32);
  u64 max_size = (12 + per_block + per_block * per_block) * block_byte_size;
  if (length > max_size) {
    return ERROR_WRITE_EXCEEDS_BOUNDS;
  }
  u64 size = ((u64)inode._upper_32size << 32) | (u64)inode.low_32size;
  if (length < size) {
    pass_invalidate(inode_num);
    inode_truncate_to(&inode, length);
  } else {
    inode.low_32size = (u32)length;
    inode._upper_32size = (u32)(length >> 32);
  }
  inode.last_modification_time = (u32)(uptime_ms() / 1000);
  return write_inode_header(inode_num, &inode) ? ERROR_SUCCESS
                                               : ERROR_GENERIC_TODO;
}

// i_mode and st_mode share one encoding.
static err_t ext2fsd_stat(int connection, struct stat *out) {
  u32 inode_num;
  if (!find_open_conn(connection, &inode_num)) {
    return ERROR_INVALID_OD;
  }

  inode_t inode;
  get_inode_header(inode_num, &inode);

  memset(out, 0, sizeof(*out));
  out->st_ino = inode_num;
  out->st_mode = inode.types_permissions;
  out->st_nlink = inode.num_hard_links;
  out->st_size =
      (off_t)(((u64)inode._upper_32size << 32) | (u64)inode.low_32size);
  return ERROR_SUCCESS;
}

static const struct fs_server_ops ext2fsd_ops = {
  .open = ext2fsd_open,
  .read = ext2fsd_read,
  .read_into = ext2fsd_read_into,
  .write = ext2fsd_write,
  .close = ext2fsd_on_conn_closed,
  .getdent = ext2fsd_getdent,
  .stat = ext2fsd_stat,
  .sync = ext2fsd_sync,
  .mkdir = ext2fsd_mkdir,
  .unlink = ext2fsd_unlink,
  .rmdir = ext2fsd_rmdir,
  .rename = ext2fsd_rename,
  .truncate = ext2fsd_truncate,
};

// Short: anything still dirty in the cache is lost on a reset.
#define EXT2FSD_FLUSH_INTERVAL_MS 500

// Passed as fs_server_run()'s poll so the wait is bounded and the flush
// fires on an idle filesystem too.
static void ext2fsd_poll(void) {
  static u64 last_flush_ms = 0;
  u64 now = uptime_ms();
  if (now - last_flush_ms < EXT2FSD_FLUSH_INTERVAL_MS) {
    return;
  }
  last_flush_ms = now;
  ext2fsd_flush_dirty();
}

// Needs block_byte_size, so it follows parse_superblock().
static bool fetch_init(void) {
  size_t bytes = (size_t)FETCH_MAX * FETCH_SLOT_BYTES;
  int shm;
  void *mapped;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_shm_create(bytes, &shm)) ||
      ERROR_SUCCESS != (e = sa_mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, shm, 0, &mapped)) ||
      ERROR_SUCCESS != (e = fs_attach_once(sda_fd, shm, bytes, &sda_buffer))) {
    LOG("fetch buffer setup failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  fetch_slots = mapped;
  fetch_run_max = FETCH_SLOT_BYTES / block_byte_size;
  return true;
}

static bool connect_to_sda(const char *path) {
  int fd;
  if (-1 == mount_table_resolve(path, &fd, NULL)) {
    LOG("'%s' not in our mount table\n", path);
    return false;
  }
  sda_fd = fd;
  LOG("connected to '%s', fd=%d\n", path, fd);
  return true;
}


int main(int argc, char **argv) {
  if (argc < 3) {
    printf("usage: %s <block-device-path> <serve-path>\n",
           argc > 0 ? argv[0] : "ext2fsd");
    return 1;
  }

  if (!connect_to_sda(argv[1])) {
    return 1;
  }
  err_t e;
  if (ERROR_SUCCESS != (e = parse_superblock())) {
    LOG("parse_superblock failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  LOG("superblock parsed: block_size=%ld inode_size=%ld\n",
         (long)block_byte_size, (long)inode_size);
  if (!fetch_init()) {
    return 1;
  }

  int serve_reader;
  if (-1 == mount_table_resolve(argv[2], &serve_reader, NULL)) {
    LOG("'%s' not in our mount table\n", argv[2]);
    return 1;
  }
  LOG("serving '%s'\n", argv[2]);

  int server_channels[] = {serve_reader};
  fs_server_set_default_ready(FS_POLL_IN | FS_POLL_OUT);
  fs_server_set_offsets(FS_SERVER_OFFSETS_SEEKABLE);
  fs_server_run(server_channels, 1, &ext2fsd_ops, ext2fsd_poll);

}
