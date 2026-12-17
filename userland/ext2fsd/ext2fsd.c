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
#include "block.h"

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
  for (; length > 0;) {
    size_t chunk = length > FS_DATA_MAX ? FS_DATA_MAX : length;
    int reply_od;
    if (-1 == pread_async(sda_fd, chunk, offset, &reply_od)) {
      LOG("read at %lu failed: %s (errno %d)\n", (unsigned long)offset,
          strerror(errno), errno);
      return false;
    }
    ssize_t n = pread_result(reply_od, p, chunk);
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

// Request-lifecycle tracing (creation/completion keyed by reply od).
#define EXT2FSD_DIAG_LOGGING 0

// One pool per kind of block, so reading a large file evicts only other
// file contents. Flush order: alloc_pool, then data_pool, then inode_pool;
// the superblock goes last, separately.
#define ALLOC_POOL_BYTES (1u << 20)
#define INODE_POOL_BYTES (4u << 20)
#define DATA_POOL_BYTES (4u << 20)
static struct block_pool alloc_pool; // bitmaps, group descriptors
static struct block_pool inode_pool; // inode table
static struct block_pool data_pool;  // file, directory and indirect blocks
#define POOL_COUNT 3
static struct block_pool *const pools_in_flush_order[POOL_COUNT] = {
    &alloc_pool, &data_pool, &inode_pool};
static bool superblock_dirty = false;

// For a change phase's reads, which its step fetched before changing
// anything.
static void resident(err_t e) {
  if (ERROR_SUCCESS != e) {
    LOG("a change phase reached a block its step did not fetch: %s (%d)\n",
        error_name(e), e);
    abort();
  }
}

// A block a change phase reads or changes: its step fetched it first.
static u8 *held(struct block_pool *p, u32 block_num) {
  u8 *data;
  resident(block_fetch(p, block_num, &data));
  return data;
}

static u32 per_block(void) {
  return block_byte_size / sizeof(u32);
}

static u32 ptr_get(u32 indirect, u32 index) {
  u32 value;
  memcpy(&value, held(&data_pool, indirect) + index * sizeof(u32),
         sizeof(value));
  return value;
}

static void ptr_put(u32 indirect, u32 index, u32 value) {
  memcpy(held(&data_pool, indirect) + index * sizeof(u32), &value,
         sizeof(value));
  block_dirty(&data_pool, indirect);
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
  return ERROR_SUCCESS;
}

static bool sda_write(const void *buf, size_t length, size_t offset) {
  const u8 *p = buf;
  for (; length > 0;) {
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

// Submission order is device order: everything travels the one sda_fd
// channel, which ahcid takes in ring order. marks[i] is what
// block_flush_wait() of pools_in_flush_order[i] waits for.
static void ext2fsd_flush_dirty(u64 marks[POOL_COUNT]) {
  for (int i = 0; i < POOL_COUNT; i++) {
    marks[i] = block_flush(pools_in_flush_order[i]);
  }

  if (superblock_dirty) {
    memcpy(superblock_raw, &superblock, sizeof(superblock));
    if (sda_write(superblock_raw, sizeof(superblock_raw),
                  EXT2_SUPERBLOCK_SECTOR * SECTOR_SIZE)) {
      superblock_dirty = false;
    }
  }
}

// --- Group descriptors, inodes and the block map. ---

// The type nibble of i_mode.
#define EXT2_TYPE_MASK 0xF000
#define EXT2_S_IFDIR 0x4000
#define EXT2_INODE_MODE_REG 0x8000
#define EXT2_INODE_MODE_DIR 0x4000
#define EXT2_INODE_MODE_LNK 0xA000
#define EXT2_INODE_FLAG_INDEX 0x1000
#define TYPE_INDICATOR_REGULAR 1

static u32 num_block_groups(void) {
  u32 usable = superblock.num_blocks - superblock.superblock_block_num;
  return (usable + superblock.num_blocks_group - 1) /
         superblock.num_blocks_group;
}

// i_blocks counts 512-byte sectors, indirect blocks included; e2fsck
// checks it.
static u32 sectors_per_block(void) {
  return block_byte_size / SECTOR_SIZE;
}

static u64 inode_file_size(const inode_t *inode) {
  return ((u64)inode->_upper_32size << 32) | (u64)inode->low_32size;
}

static void inode_set_size(inode_t *inode, u64 size) {
  inode->low_32size = (u32)size;
  inode->_upper_32size = (u32)(size >> 32);
}

static bool inode_is_dir(const inode_t *inode) {
  return EXT2_S_IFDIR == (inode->types_permissions & EXT2_TYPE_MASK);
}

static void inode_sectors_drop(inode_t *inode) {
  u32 sectors = sectors_per_block();
  if (inode->num_disk_sectors > sectors) {
    inode->num_disk_sectors -= sectors;
    return;
  }
  inode->num_disk_sectors = 0;
}

// The largest file the direct, single and double indirect blocks map.
static u64 file_size_max(void) {
  u64 per = per_block();
  return (12 + per + per * per) * block_byte_size;
}

static u32 gd_block(u32 group, u32 *out_offset) {
  u32 first = (1024 == block_byte_size) ? 2 : 1;
  u32 at = group * (u32)sizeof(bgdt_t);
  *out_offset = at % block_byte_size;
  return first + at / block_byte_size;
}

static err_t gd_try(u32 group, bgdt_t *out) {
  u32 offset;
  u32 block = gd_block(group, &offset);
  u8 *data;
  TRY(block_fetch(&alloc_pool, block, &data));
  memcpy(out, data + offset, sizeof(*out));
  return ERROR_SUCCESS;
}

static void gd_put(u32 group, const bgdt_t *in) {
  u32 offset;
  u32 block = gd_block(group, &offset);
  memcpy(held(&alloc_pool, block) + offset, in, sizeof(*in));
  block_dirty(&alloc_pool, block);
}

// The inode table block holding `inode_num`, and where in it. An inode
// never straddles two blocks: ext2 inode sizes divide the block size.
static err_t inode_where_try(u32 inode_num, u32 *out_block, u32 *out_offset) {
  bgdt_t bg;
  TRY(gd_try((inode_num - 1) / superblock.num_inodes_group, &bg));
  u64 at = (u64)((inode_num - 1) % superblock.num_inodes_group) * inode_size;
  *out_block = bg.starting_inode_table + (u32)(at / block_byte_size);
  *out_offset = (u32)(at % block_byte_size);
  return ERROR_SUCCESS;
}

static err_t inode_try(u32 inode_num, inode_t *out) {
  u32 block;
  u32 offset;
  u8 *data;
  TRY(inode_where_try(inode_num, &block, &offset));
  TRY(block_fetch(&inode_pool, block, &data));
  memcpy(out, data + offset, sizeof(*out));
  return ERROR_SUCCESS;
}

static void inode_get(u32 inode_num, inode_t *out) {
  resident(inode_try(inode_num, out));
}

static void inode_put(u32 inode_num, const inode_t *in) {
  u32 block;
  u32 offset;
  resident(inode_where_try(inode_num, &block, &offset));
  memcpy(held(&inode_pool, block) + offset, in, sizeof(*in));
  block_dirty(&inode_pool, block);
}

static void inode_add_links(u32 inode_num, int delta) {
  inode_t inode;
  inode_get(inode_num, &inode);
  int links = (int)inode.num_hard_links + delta;
  inode.num_hard_links = (u16)(links > 0 ? links : 0);
  inode_put(inode_num, &inode);
}

static u32 indirect_hint[2] = {BLOCK_NONE, BLOCK_NONE};

// The absolute disk block holding block `logical` of `inode`, 0 for a hole,
// fetching every indirect block on the way.
static err_t inode_block_to_absolute_try(const inode_t *inode, u32 logical,
                                         u32 *out) {
  u8 *data;
  u32 per = per_block();
  *out = 0;
  if (logical < 12) {
    *out = inode->block_pointers[logical];
    return ERROR_SUCCESS;
  }
  logical -= 12;
  if (logical < per) {
    u32 single = inode->single_indirect_block_pointer;
    if (0 == single) {
      return ERROR_SUCCESS;
    }
    TRY(block_fetch_hint(&data_pool, single, &indirect_hint[0], &data));
    memcpy(out, data + logical * sizeof(u32), sizeof(*out));
    return ERROR_SUCCESS;
  }
  logical -= per;
  if (logical >= per * per) {
    return ERROR_SUCCESS; // no triple indirect
  }
  u32 dbl = inode->double_indirect_block_pointer;
  if (0 == dbl) {
    return ERROR_SUCCESS;
  }
  TRY(block_fetch_hint(&data_pool, dbl, &indirect_hint[1], &data));
  u32 mid;
  memcpy(&mid, data + (logical / per) * sizeof(u32), sizeof(mid));
  if (0 == mid) {
    return ERROR_SUCCESS;
  }
  TRY(block_fetch_hint(&data_pool, mid, &indirect_hint[0], &data));
  memcpy(out, data + (logical % per) * sizeof(u32), sizeof(*out));
  return ERROR_SUCCESS;
}

// The blocks mapping `logical` would allocate: the data block and the
// indirect blocks missing on the way. After inode_block_to_absolute_try()
// of it.
static u32 inode_block_missing(const inode_t *inode, u32 logical) {
  u32 per = per_block();
  if (logical < 12) {
    return 0 == inode->block_pointers[logical] ? 1 : 0;
  }
  logical -= 12;
  if (logical < per) {
    u32 single = inode->single_indirect_block_pointer;
    if (0 == single) {
      return 2;
    }
    return 0 == ptr_get(single, logical) ? 1 : 0;
  }
  logical -= per;
  u32 dbl = inode->double_indirect_block_pointer;
  if (0 == dbl) {
    return 3;
  }
  u32 mid = ptr_get(dbl, logical / per);
  if (0 == mid) {
    return 2;
  }
  return 0 == ptr_get(mid, logical % per) ? 1 : 0;
}

// --- Allocation. The *_try() half finds what the change half will take,
// walking the same groups in the same order. ---

// Blocks in group `g`: a short final group has fewer.
static u32 group_blocks(u32 g) {
  u32 bpg = superblock.num_blocks_group;
  u32 first = superblock.superblock_block_num + g * bpg;
  if (first + bpg > superblock.num_blocks) {
    return superblock.num_blocks - first;
  }
  return bpg;
}

static bool bit_is_set(const u8 *bitmap, u32 bit) {
  return 0 != (bitmap[bit / 8] & (1 << (bit % 8)));
}

static u32 block_group_of(u32 block) {
  return (block - superblock.superblock_block_num) /
         superblock.num_blocks_group;
}

// At least `count` free blocks, with every descriptor and bitmap
// alloc_block() reads to find them cached. ERROR_EXHAUSTED when the disk
// has fewer.
static err_t alloc_blocks_try(u32 count) {
  u32 found = 0;
  if (0 == count) {
    return ERROR_SUCCESS;
  }
  for (u32 g = 0; g < num_block_groups(); g++) {
    bgdt_t bg;
    TRY(gd_try(g, &bg));
    if (0 == bg.num_unallocated_blocks_in_group) {
      continue;
    }
    u8 *bitmap;
    TRY(block_fetch(&alloc_pool, bg.block_usage_bitmap, &bitmap));
    for (u32 bit = 0; bit < group_blocks(g); bit++) {
      if (bit_is_set(bitmap, bit)) {
        continue;
      }
      found++;
      if (found == count) {
        return ERROR_SUCCESS;
      }
    }
  }
  return ERROR_EXHAUSTED;
}

// The first free block, marked used and zeroed: an indirect block is read
// as pointers the moment it is linked in. alloc_blocks_try() found it.
static u32 alloc_block(void) {
  for (u32 g = 0; g < num_block_groups(); g++) {
    bgdt_t bg;
    resident(gd_try(g, &bg));
    if (0 == bg.num_unallocated_blocks_in_group) {
      continue;
    }
    u8 *bitmap = held(&alloc_pool, bg.block_usage_bitmap);
    for (u32 bit = 0; bit < group_blocks(g); bit++) {
      if (bit_is_set(bitmap, bit)) {
        continue;
      }
      bitmap[bit / 8] |= (u8)(1 << (bit % 8));
      block_dirty(&alloc_pool, bg.block_usage_bitmap);
      bg.num_unallocated_blocks_in_group--;
      gd_put(g, &bg);
      superblock.num_blocks_unallocated--;
      superblock_dirty = true;
      u32 block = superblock.superblock_block_num +
                  g * superblock.num_blocks_group + bit;
      memset(block_replace(&data_pool, block), 0, block_byte_size);
      return block;
    }
  }
  LOG("alloc_block() found fewer blocks than alloc_blocks_try()\n");
  abort();
}

static err_t free_block_try(u32 block) {
  bgdt_t bg;
  u8 *unused;
  TRY(gd_try(block_group_of(block), &bg));
  return block_fetch(&alloc_pool, bg.block_usage_bitmap, &unused);
}

static void free_block(u32 block) {
  u32 g = block_group_of(block);
  u32 bit =
      (block - superblock.superblock_block_num) % superblock.num_blocks_group;
  bgdt_t bg;
  resident(gd_try(g, &bg));
  u8 *bitmap = held(&alloc_pool, bg.block_usage_bitmap);
  if (!bit_is_set(bitmap, bit)) {
    return; // already free
  }
  bitmap[bit / 8] &= (u8) ~(1 << (bit % 8));
  block_dirty(&alloc_pool, bg.block_usage_bitmap);
  bg.num_unallocated_blocks_in_group++;
  gd_put(g, &bg);
  superblock.num_blocks_unallocated++;
  superblock_dirty = true;
}

// Never the reserved low inodes.
static bool inode_number_usable(u32 inode_num) {
  if (inode_num >= EXT2_ROOT_INODE) {
    return true;
  }
  return inode_num > superblock.num_inodes - superblock.num_inodes_unallocated;
}

// The inode alloc_inode() hands out next, with its group's descriptor,
// bitmap and inode table block cached.
static err_t alloc_inode_try(void) {
  u32 ipg = superblock.num_inodes_group;
  for (u32 g = 0; g < num_block_groups(); g++) {
    bgdt_t bg;
    TRY(gd_try(g, &bg));
    if (0 == bg.num_unallocated_inodes_in_group) {
      continue;
    }
    u8 *bitmap;
    TRY(block_fetch(&alloc_pool, bg.inode_usage_bitmap, &bitmap));
    for (u32 bit = 0; bit < ipg; bit++) {
      if (bit_is_set(bitmap, bit)) {
        continue;
      }
      u32 inode_num = g * ipg + bit + 1; // inode numbers are 1-based
      if (!inode_number_usable(inode_num)) {
        continue;
      }
      u32 block;
      u32 offset;
      u8 *unused;
      TRY(inode_where_try(inode_num, &block, &offset));
      return block_fetch(&inode_pool, block, &unused);
    }
  }
  return ERROR_EXHAUSTED;
}

static u32 alloc_inode(bool is_directory) {
  u32 ipg = superblock.num_inodes_group;
  for (u32 g = 0; g < num_block_groups(); g++) {
    bgdt_t bg;
    resident(gd_try(g, &bg));
    if (0 == bg.num_unallocated_inodes_in_group) {
      continue;
    }
    u8 *bitmap = held(&alloc_pool, bg.inode_usage_bitmap);
    for (u32 bit = 0; bit < ipg; bit++) {
      if (bit_is_set(bitmap, bit)) {
        continue;
      }
      u32 inode_num = g * ipg + bit + 1;
      if (!inode_number_usable(inode_num)) {
        continue;
      }
      bitmap[bit / 8] |= (u8)(1 << (bit % 8));
      block_dirty(&alloc_pool, bg.inode_usage_bitmap);
      bg.num_unallocated_inodes_in_group--;
      if (is_directory) {
        bg.num_directories_group++;
      }
      gd_put(g, &bg);
      superblock.num_inodes_unallocated--;
      superblock_dirty = true;
      // All of inode_size, which exceeds inode_t, or the tail keeps the
      // last user's bytes.
      u32 block;
      u32 offset;
      resident(inode_where_try(inode_num, &block, &offset));
      memset(held(&inode_pool, block) + offset, 0, inode_size);
      block_dirty(&inode_pool, block);
      return inode_num;
    }
  }
  LOG("alloc_inode() found no inode where alloc_inode_try() did\n");
  abort();
}

static err_t free_inode_try(u32 inode_num) {
  bgdt_t bg;
  u8 *unused;
  TRY(gd_try((inode_num - 1) / superblock.num_inodes_group, &bg));
  return block_fetch(&alloc_pool, bg.inode_usage_bitmap, &unused);
}

static void free_inode(u32 inode_num, bool is_directory) {
  u32 ipg = superblock.num_inodes_group;
  u32 g = (inode_num - 1) / ipg;
  u32 bit = (inode_num - 1) % ipg;
  bgdt_t bg;
  resident(gd_try(g, &bg));
  u8 *bitmap = held(&alloc_pool, bg.inode_usage_bitmap);
  if (!bit_is_set(bitmap, bit)) {
    return;
  }
  bitmap[bit / 8] &= (u8) ~(1 << (bit % 8));
  block_dirty(&alloc_pool, bg.inode_usage_bitmap);
  bg.num_unallocated_inodes_in_group++;
  if (is_directory && bg.num_directories_group > 0) {
    bg.num_directories_group--;
  }
  gd_put(g, &bg);
  superblock.num_inodes_unallocated++;
  superblock_dirty = true;
}

// Entry `index` of indirect block `indirect`, allocated when empty.
static u32 slot_alloc(inode_t *inode, u32 indirect, u32 index) {
  u32 block = ptr_get(indirect, index);
  if (0 != block) {
    return block;
  }
  block = alloc_block();
  ptr_put(indirect, index, block);
  inode->num_disk_sectors += sectors_per_block();
  return block;
}

// inode_block_to_absolute_try()'s block, allocating what is missing on the
// way. After alloc_blocks_try(inode_block_missing()) in the step. The caller
// writes `inode` back.
static u32 inode_block_alloc(inode_t *inode, u32 logical) {
  u32 per = per_block();
  if (logical < 12) {
    if (0 == inode->block_pointers[logical]) {
      inode->block_pointers[logical] = alloc_block();
      inode->num_disk_sectors += sectors_per_block();
    }
    return inode->block_pointers[logical];
  }
  logical -= 12;
  if (logical < per) {
    if (0 == inode->single_indirect_block_pointer) {
      inode->single_indirect_block_pointer = alloc_block();
      inode->num_disk_sectors += sectors_per_block();
    }
    return slot_alloc(inode, inode->single_indirect_block_pointer, logical);
  }
  logical -= per;
  if (0 == inode->double_indirect_block_pointer) {
    inode->double_indirect_block_pointer = alloc_block();
    inode->num_disk_sectors += sectors_per_block();
  }
  u32 mid =
      slot_alloc(inode, inode->double_indirect_block_pointer, logical / per);
  return slot_alloc(inode, mid, logical % per);
}

// --- Directories. A search walks a directory one block per step, going on
// from there in the request's next step; see struct lookup. Only the block
// holding what it found is held for the change phase, so no directory has
// to fit in the cache. ---

static u32 dir_blocks(const inode_t *dir) {
  return (u32)(inode_file_size(dir) / block_byte_size);
}

static u32 entry_space(size_t name_length) {
  return (u32)((sizeof(direntry_header_t) + name_length + 3) & ~3u);
}

// A record that lies wholly inside its block.
static bool entry_fits(const u8 *data, u32 offset) {
  if (offset + sizeof(direntry_header_t) > block_byte_size) {
    return false;
  }
  const direntry_header_t *e = (const direntry_header_t *)(data + offset);
  if (e->size < sizeof(direntry_header_t)) {
    return false;
  }
  return offset + e->size <= block_byte_size;
}

static bool entry_is(const direntry_header_t *e, struct sv name) {
  if (0 == e->inode) {
    return false;
  }
  if (sv_length(name) != e->name_length) {
    return false;
  }
  return 0 ==
         memcmp((const u8 *)e + sizeof(*e), sv_buffer(name), e->name_length);
}

// A name other than "." and "..".
static bool entry_is_child(const direntry_header_t *e) {
  if (0 == e->inode || 0 == e->name_length) {
    return false;
  }
  const char *n = (const char *)e + sizeof(*e);
  if (1 == e->name_length && '.' == n[0]) {
    return false;
  }
  if (2 == e->name_length && '.' == n[0] && '.' == n[1]) {
    return false;
  }
  return true;
}

static void entry_fill(direntry_header_t *e, struct sv name, u32 inode_num,
                       u8 type) {
  e->inode = inode_num;
  e->name_length = (u8)sv_length(name);
  e->type_indicator = type;
  memcpy((u8 *)e + sizeof(*e), sv_buffer(name), sv_length(name));
}

enum lookup_kind {
  LOOKUP_NAME,  // the entry for `name`
  LOOKUP_ROOM,  // an entry whose slack holds a `length`-byte name
  LOOKUP_CHILD, // any name but "." and "..": a directory with one is not empty
};

// One search of one directory, kept with the request that made it. It goes
// on from block `bi`, the directory's block it searches next, in the
// request's next step, and once done its answer
// holds for the rest of the request: directories change only under
// namespace ops, which run alone among the requests that search.
struct lookup {
  struct lookup *next;
  u32 dir;
  int kind;
  struct sv name; // LOOKUP_NAME
  size_t length;  // LOOKUP_ROOM
  u32 bi;
  bool done;
  bool found;
  // Where it was found, and that entry's inode and type.
  u32 block;
  u32 offset;
  u32 inode;
  u8 type;
};

static bool lookup_matches(const struct lookup *l, const direntry_header_t *e) {
  switch (l->kind) {
  case LOOKUP_NAME:
    return entry_is(e, l->name);
  case LOOKUP_ROOM: {
    u32 actual = (0 == e->inode) ? 0 : entry_space(e->name_length);
    return e->size >= actual + entry_space(l->length);
  }
  case LOOKUP_CHILD:
    return entry_is_child(e);
  }
  LOG("lookup of unknown kind %d\n", l->kind);
  abort();
}

// Whether what `l` looks for is in the block at `data`, noting where. A
// record that does not fit ends the block.
static bool lookup_in_block(struct lookup *l, const u8 *data) {
  u32 offset = 0;
  for (; entry_fits(data, offset);) {
    const direntry_header_t *e = (const direntry_header_t *)(data + offset);
    if (lookup_matches(l, e)) {
      l->offset = offset;
      l->inode = e->inode;
      l->type = e->type_indicator;
      return true;
    }
    offset += e->size;
  }
  return false;
}

static void fetch_ahead(const inode_t *inode, u32 i, u32 end);

// Goes on with `l` from where it stopped, one directory block per step.
// ERROR_RESTART once it has searched a block without finding: the step runs
// again at once, as a new one, so the blocks it fetched may be evicted. What
// it found is held for the step's change phase.
static err_t lookup_run(struct lookup *l) {
  u8 *data;
  if (l->done) {
    if (l->found) {
      return block_fetch(&data_pool, l->block, &data);
    }
    return ERROR_SUCCESS;
  }
  inode_t dir;
  TRY(inode_try(l->dir, &dir));
  if (!inode_is_dir(&dir)) {
    return ERROR_NOT_A_DIRECTORY;
  }
  for (; l->bi < dir_blocks(&dir);) {
    u32 block;
    TRY(inode_block_to_absolute_try(&dir, l->bi, &block));
    if (0 == block) {
      l->bi++;
      continue;
    }
    err_t e = block_fetch(&data_pool, block, &data);
    if (ERROR_COMPLETES_LATER == e) {
      fetch_ahead(&dir, l->bi, dir_blocks(&dir));
      return e;
    }
    TRY(e);
    if (lookup_in_block(l, data)) {
      l->done = true;
      l->found = true;
      l->block = block;
      return ERROR_SUCCESS;
    }
    l->bi++;
    return ERROR_RESTART;
  }
  l->done = true;
  return ERROR_SUCCESS;
}

// A hashed directory: adding or removing a linear entry would leave the
// htree describing something that is no longer there.
static err_t dir_check_linear(const inode_t *dir) {
  if (dir->flags & EXT2_INODE_FLAG_INDEX) {
    LOG("refusing to change a hash-indexed directory\n");
    return ERROR_GENERIC_TODO;
  }
  return ERROR_SUCCESS;
}

// Links `name` to `inode_num` in directory `dir_num`: in the slack `room`
// found, or in a new block when it found none. After dir_insert_try() and
// alloc_blocks_try().
static void dir_insert(u32 dir_num, const struct lookup *room, struct sv name,
                       u32 inode_num, u8 type) {
  if (room->found) {
    u8 *data = held(&data_pool, room->block);
    direntry_header_t *e = (direntry_header_t *)(data + room->offset);
    u32 actual = (0 == e->inode) ? 0 : entry_space(e->name_length);
    direntry_header_t *n = e;
    // An unused entry is taken whole; a used one gives up its slack.
    if (0 != actual) {
      n = (direntry_header_t *)(data + room->offset + actual);
      n->size = (u16)(e->size - actual);
      e->size = (u16)actual;
    }
    entry_fill(n, name, inode_num, type);
    block_dirty(&data_pool, room->block);
    return;
  }
  inode_t dir;
  inode_get(dir_num, &dir);
  u32 blocks = dir_blocks(&dir);
  // Defined whole here, so a block already mapped past the directory's size
  // is overwritten, never read.
  u32 block = inode_block_alloc(&dir, blocks);
  u8 *data = block_replace(&data_pool, block);
  memset(data, 0, block_byte_size);
  direntry_header_t *e = (direntry_header_t *)data;
  e->size = (u16)block_byte_size;
  entry_fill(e, name, inode_num, type);
  // A directory's length is always a whole number of blocks.
  inode_set_size(&dir, (u64)(blocks + 1) * block_byte_size);
  inode_put(dir_num, &dir);
}

// Unlinks the entry at `offset` of `block` by folding it into the one
// before it, which is how ext2 marks an entry gone; a block's first is
// blanked instead, a hole dir_insert() can reuse. The one before it is
// found here, since an insert into the block can have split it.
static void dir_remove(u32 block, u32 offset) {
  u8 *data = held(&data_pool, block);
  u32 prev = UINT32_MAX;
  u32 at = 0;
  for (; at != offset;) {
    if (!entry_fits(data, at)) {
      LOG("entry %u of block %u is not on the block's chain\n", offset, block);
      abort();
    }
    prev = at;
    at += ((direntry_header_t *)(data + at))->size;
  }
  direntry_header_t *e = (direntry_header_t *)(data + offset);
  if (UINT32_MAX == prev) {
    e->inode = 0;
    e->name_length = 0;
  } else {
    direntry_header_t *p = (direntry_header_t *)(data + prev);
    p->size = (u16)(p->size + e->size);
  }
  block_dirty(&data_pool, block);
}

static void dir_set_inode(u32 block, u32 offset, u32 inode_num, u8 type) {
  direntry_header_t *e =
      (direntry_header_t *)(held(&data_pool, block) + offset);
  e->inode = inode_num;
  e->type_indicator = type;
  block_dirty(&data_pool, block);
}

// A connection can still name a directory that has been removed.
static err_t dir_accepts_entries(const inode_t *dir) {
  if (!inode_is_dir(dir)) {
    return ERROR_NOT_A_DIRECTORY;
  }
  if (0 == dir->num_hard_links) {
    return ERROR_NO_FILE;
  }
  return ERROR_SUCCESS;
}

static err_t name_check(struct sv name) {
  if (0 == sv_length(name)) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (sv_length(name) > 255) {
    return ERROR_INVALID_ARGUMENT;
  }
  return ERROR_SUCCESS;
}

static bool ends_in_slash(const char *path) {
  size_t n = strlen(path);
  return n > 0 && '/' == path[n - 1];
}

// --- Freeing a file's blocks, one indirect block's worth per part, from
// the end: the double-indirect tree a middle block at a time, then the
// single-indirect tree, then the direct blocks. Each part tries, then
// changes, so nothing sees a part half done; the inode is held as a writer
// meanwhile. ---

// Frees the entries of indirect block `holder` from `first` on, and
// `holder` itself when `first` is 0; the caller clears what pointed at it
// and writes `inode` back. *out_freed is false when there was nothing to
// free.
static err_t free_entries(inode_t *inode, u32 holder, u32 first,
                          bool *out_freed) {
  u32 per = per_block();
  bool holder_goes = 0 == first;
  bool any = holder_goes;
  u8 *unused;
  *out_freed = false;
  TRY(block_fetch(&data_pool, holder, &unused));
  for (u32 j = first; j < per; j++) {
    u32 block = ptr_get(holder, j);
    if (0 == block) {
      continue;
    }
    any = true;
    TRY(free_block_try(block));
  }
  if (!any) {
    return ERROR_SUCCESS;
  }
  if (holder_goes) {
    TRY(free_block_try(holder));
  }

  for (u32 j = first; j < per; j++) {
    u32 block = ptr_get(holder, j);
    if (0 == block) {
      continue;
    }
    free_block(block);
    inode_sectors_drop(inode);
    if (!holder_goes) {
      ptr_put(holder, j, 0);
    }
  }
  if (holder_goes) {
    free_block(holder);
    inode_sectors_drop(inode);
  }
  *out_freed = true;
  return ERROR_SUCCESS;
}

// Frees one part of what lies at or past block `keep`. *out_done once
// nothing is left there.
static err_t free_part(u32 inode_num, inode_t *inode, u64 keep,
                       bool *out_done) {
  u64 per = per_block();
  u64 base_double = 12 + per;
  bool freed;
  *out_done = false;

  u32 dbl = inode->double_indirect_block_pointer;
  if (0 != dbl) {
    u8 *unused;
    TRY(block_fetch(&data_pool, dbl, &unused));
    for (u32 m = (u32)per; m-- > 0;) {
      u32 mid = ptr_get(dbl, m);
      if (0 == mid) {
        continue;
      }
      u64 start = base_double + (u64)m * per;
      if (start + per <= keep) {
        break; // this one and those before it are kept whole
      }
      u32 first = keep > start ? (u32)(keep - start) : 0;
      TRY(free_entries(inode, mid, first, &freed));
      if (!freed) {
        break;
      }
      if (0 == first) {
        ptr_put(dbl, m, 0);
      }
      inode_put(inode_num, inode);
      return ERROR_SUCCESS;
    }
    if (keep <= base_double) {
      TRY(free_entries(inode, dbl, 0, &freed));
      inode->double_indirect_block_pointer = 0;
      inode_put(inode_num, inode);
      return ERROR_SUCCESS;
    }
  }

  u32 single = inode->single_indirect_block_pointer;
  if (0 != single && 12 + per > keep) {
    u32 first = keep > 12 ? (u32)(keep - 12) : 0;
    TRY(free_entries(inode, single, first, &freed));
    if (freed) {
      if (0 == first) {
        inode->single_indirect_block_pointer = 0;
      }
      inode_put(inode_num, inode);
      return ERROR_SUCCESS;
    }
  }

  bool any = false;
  for (u64 i = keep; i < 12; i++) {
    if (0 == inode->block_pointers[i]) {
      continue;
    }
    any = true;
    TRY(free_block_try(inode->block_pointers[i]));
  }
  if (!any) {
    *out_done = true;
    return ERROR_SUCCESS;
  }
  for (u64 i = keep; i < 12; i++) {
    if (0 == inode->block_pointers[i]) {
      continue;
    }
    free_block(inode->block_pointers[i]);
    inode_sectors_drop(inode);
    inode->block_pointers[i] = 0;
  }
  inode_put(inode_num, inode);
  return ERROR_SUCCESS;
}

// Frees everything of `inode_num` at or past byte `length`, zeroes the rest
// of the last block so growing again reads zeroes, and sets the size.
// Resumable: what an earlier step freed is simply gone.
static err_t truncate_to(u32 inode_num, u64 length) {
  u64 keep = (length + block_byte_size - 1) / block_byte_size;
  inode_t inode;
  for (;;) {
    bool done;
    block_step();
    TRY(inode_try(inode_num, &inode));
    TRY(free_part(inode_num, &inode, keep, &done));
    if (done) {
      break;
    }
  }

  block_step();
  TRY(inode_try(inode_num, &inode));
  u32 tail = (u32)(length % block_byte_size);
  u32 last = 0;
  u8 *data;
  if (0 != tail) {
    TRY(inode_block_to_absolute_try(&inode, (u32)(keep - 1), &last));
  }
  if (0 != last) {
    TRY(block_fetch(&data_pool, last, &data));
  }

  if (0 != last) {
    memset(data + tail, 0, block_byte_size - tail);
    block_dirty(&data_pool, last);
  }
  inode_set_size(&inode, length);
  if (0 == length) {
    inode.num_disk_sectors = 0;
  }
  inode_put(inode_num, &inode);
  return ERROR_SUCCESS;
}

// --- Open connections: every open gets a channel bound to its inode. ---

#define OPEN_CONNS_INITIAL_CAP 32
struct open_conn {
  int od;
  u32 inode_num;
  u64 id; // never reused, unlike od
  // Written or truncated through; watches hear of it at the close.
  bool modified;
};
static struct open_conn *open_conns;
static size_t num_open_conns;
static size_t open_conns_cap;
static u64 next_open_conn_id = 1;

static bool remember_open_conn(int od, u32 inode_num, bool modified) {
  if (num_open_conns == open_conns_cap) {
    size_t new_cap =
        open_conns_cap ? open_conns_cap * 2 : OPEN_CONNS_INITIAL_CAP;
    struct open_conn *grown = realloc(open_conns, new_cap * sizeof(*grown));
    if (!grown) {
      return false;
    }
    open_conns = grown;
    open_conns_cap = new_cap;
  }
  open_conns[num_open_conns].od = od;
  open_conns[num_open_conns].inode_num = inode_num;
  open_conns[num_open_conns].id = next_open_conn_id++;
  open_conns[num_open_conns].modified = modified;
  num_open_conns++;
  return true;
}

static struct open_conn *open_conn_find(int od) {
  for (size_t i = 0; i < num_open_conns; i++) {
    if (open_conns[i].od == od) {
      return &open_conns[i];
    }
  }
  return NULL;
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

static bool take_open_conn(int od, struct open_conn *out) {
  for (size_t i = 0; i < num_open_conns; i++) {
    if (open_conns[i].od != od) {
      continue;
    }
    *out = open_conns[i];
    // Nothing indexes open_conns by position.
    open_conns[i] = open_conns[num_open_conns - 1];
    num_open_conns--;
    return true;
  }
  return false;
}

static bool inode_is_open(u32 inode_num) {
  for (size_t i = 0; i < num_open_conns; i++) {
    if (open_conns[i].inode_num == inode_num) {
      return true;
    }
  }
  return false;
}

// --- Watches, from FS_OP_WATCH. ---

struct watch {
  int od;
  u32 dir;
  char name[FS_PATH_MAX];
  size_t name_length;
  u32 inode_num; // 0 while the name links to nothing
};
#define WATCHES_INITIAL_CAP 8
static struct watch *watches;
static size_t num_watches;
static size_t watches_cap;

static bool watch_add(int od, u32 dir, struct sv name, u32 inode_num) {
  if (num_watches == watches_cap) {
    size_t new_cap = watches_cap ? watches_cap * 2 : WATCHES_INITIAL_CAP;
    struct watch *grown = realloc(watches, new_cap * sizeof(*grown));
    if (!grown) {
      return false;
    }
    watches = grown;
    watches_cap = new_cap;
  }
  if (sv_length(name) >= FS_PATH_MAX) {
    LOG("watch name of %lu bytes\n", (unsigned long)sv_length(name));
    abort();
  }
  struct watch *w = &watches[num_watches];
  w->od = od;
  w->dir = dir;
  memcpy(w->name, sv_buffer(name), sv_length(name));
  w->name_length = sv_length(name);
  w->inode_num = inode_num;
  num_watches++;
  return true;
}

static void watch_forget(int od) {
  for (size_t i = 0; i < num_watches; i++) {
    if (watches[i].od != od) {
      continue;
    }
    // Nothing indexes watches by position.
    watches[i] = watches[num_watches - 1];
    num_watches--;
    return;
  }
}

static void watch_end(int od) {
  fs_server_unwatch_od(od);
  watch_forget(od);
  sa_close(od);
}

// fs_server_watch_od() reports a channel whose reader closed as readable.
static void watch_closed(int od) {
  watch_forget(od);
  sa_close(od);
}

// False: the watch must end, or its client misses this change.
static bool watch_fire(const struct watch *w) {
  static const u8 empty;
  err_t e;
  // Timeout 0: a client that does not read must not stall the filesystem.
  if (ERROR_SUCCESS == (e = sa_ipc_send(w->od, &empty, 0, NULL, 0, NULL, 0))) {
    return true;
  }
  // A full queue already holds messages the client has not read.
  if (ERROR_WRITE_WOULD_BLOCK == e) {
    return true;
  }
  // watch_closed() forgets it.
  if (ERROR_IPC_CHANNEL_CLOSED == e) {
    return true;
  }
  return false;
}

// A file created empty: watches follow it at once, and hear of it when its
// creator closes.
static void watch_name_created(u32 dir, struct sv name, u32 inode_num) {
  for (size_t i = 0; i < num_watches; i++) {
    if (watches[i].dir != dir) {
      continue;
    }
    if (!sv_eq(sv_init(watches[i].name, watches[i].name_length), name)) {
      continue;
    }
    watches[i].inode_num = inode_num;
  }
}

// Entry `name` in directory `dir` now links to `inode_num`, 0 for nothing.
static void watch_name_changed(u32 dir, struct sv name, u32 inode_num) {
  for (size_t i = 0; i < num_watches;) {
    struct watch *w = &watches[i];
    if (w->dir != dir) {
      i++;
      continue;
    }
    if (!sv_eq(sv_init(w->name, w->name_length), name)) {
      i++;
      continue;
    }
    w->inode_num = inode_num;
    if (!watch_fire(w)) {
      // The last watch moved into slot i.
      watch_end(w->od);
      continue;
    }
    i++;
  }
}

// Only once the connection that changed the bytes is gone.
static void watch_inode_changed(u32 inode_num) {
  for (size_t i = 0; i < num_watches;) {
    struct watch *w = &watches[i];
    if (w->inode_num != inode_num) {
      i++;
      continue;
    }
    if (!watch_fire(w)) {
      // The last watch moved into slot i.
      watch_end(w->od);
      continue;
    }
    i++;
  }
}

// `dir` lost its last name and its inode may be reused.
static void watch_dir_removed(u32 dir) {
  for (size_t i = 0; i < num_watches;) {
    if (watches[i].dir != dir) {
      i++;
      continue;
    }
    // The last watch moved into slot i.
    watch_end(watches[i].od);
  }
}

// Watches wait for the connection's close, so none reads a file half-written.
static void inode_modified_by(u64 conn_id, u32 inode_num) {
  for (size_t i = 0; i < num_open_conns; i++) {
    if (open_conns[i].id != conn_id) {
      continue;
    }
    open_conns[i].modified = true;
    return;
  }
  watch_inode_changed(inode_num);
}

struct pending;
static bool inode_in_flight(u32 inode_num, const struct pending *self);

// Only these own blocks: a fast symlink keeps its target, and a device
// inode its number, where the block pointers would be.
static bool inode_has_blocks(const inode_t *inode) {
  u16 type = inode->types_permissions & EXT2_TYPE_MASK;
  if (EXT2_INODE_MODE_REG == type) {
    return true;
  }
  if (EXT2_INODE_MODE_DIR == type) {
    return true;
  }
  if (EXT2_INODE_MODE_LNK == type) {
    return 0 != inode->num_disk_sectors;
  }
  return false;
}

// Frees `inode_num` and its blocks once nothing names it, nothing holds it
// open, and no request on it is still queued or started: one sent before
// its connection closed still uses it. The release queued at that close
// runs after those, and frees it then.
static err_t release_try(u32 inode_num, const struct pending *self) {
  inode_t inode;
  TRY(inode_try(inode_num, &inode));
  if (0 != inode.num_hard_links) {
    return ERROR_SUCCESS;
  }
  if (0 == inode.types_permissions) {
    return ERROR_SUCCESS; // already free
  }
  if (inode_is_open(inode_num)) {
    return ERROR_SUCCESS;
  }
  if (inode_in_flight(inode_num, self)) {
    return ERROR_SUCCESS;
  }
  if (inode_has_blocks(&inode)) {
    TRY(truncate_to(inode_num, 0));
  }

  block_step();
  TRY(inode_try(inode_num, &inode));
  TRY(free_inode_try(inode_num));
  bool is_directory = inode_is_dir(&inode);
  // No dtime: e2fsck reads one below s_inodes_count as an orphan-list
  // link, and our clock is seconds since boot.
  memset(&inode, 0, sizeof(inode));
  inode_put(inode_num, &inode);
  free_inode(inode_num, is_directory);
  return ERROR_SUCCESS;
}

// --- Requests. Each waits in `queued` until nothing started conflicts
// with it, then sits in `started`, stepped again by ext2fsd_pump() whenever
// something it may wait for happens, until its step answers it. ---

enum pending_kind {
  PENDING_READ,
  PENDING_WRITE,
  PENDING_OPEN,
  PENDING_GETDENT,
  PENDING_STAT,
  PENDING_SYNC,
  PENDING_MKDIR,
  PENDING_UNLINK,
  PENDING_RMDIR,
  PENDING_RENAME,
  PENDING_TRUNCATE,
  PENDING_WATCH,
  PENDING_CHMOD,
  // Freeing an inode after its last connection closed. No client waits.
  PENDING_RELEASE,
};

// Past it a request stays queued even when nothing conflicts: it bounds
// the bytes staged for plain READs.
#define STARTED_MAX 256

struct pending {
  struct pending *next;
  int kind;
  // NULL for PENDING_RELEASE.
  struct fs_server_request *request;
  // The inode held while started, 0 for none. A writer holds it alone;
  // readers share it.
  u32 inode_num;
  bool writer;
  // Changes names or frees blocks: starts only when nothing but reads and
  // writes has, and nothing but reads and writes starts beside it.
  bool names;
  // The directory a path resolves from.
  u32 start;
  u64 conn_id; // PENDING_WRITE, PENDING_TRUNCATE

  // PENDING_READ, PENDING_WRITE: the bytes moved so far. PENDING_GETDENT:
  // the bytes of records put so far.
  u64 done;
  // PENDING_WRITE: the bytes to write, once a first step has checked them.
  u64 count;
  // PENDING_GETDENT: the directory block it goes on from.
  u32 bi;
  bool prepared;
  // A plain READ's or GETDENT's bytes, ours until the request is answered.
  u8 *staged;

  // Every directory search it has made; see struct lookup.
  struct lookup *lookups;

  // After a namespace op's names change: an inode being freed (releasing)
  // or truncated (truncating).
  bool releasing;
  bool truncating;
  u32 target;

  // PENDING_SYNC: the write-backs it waits for are those before
  // sync_marks[i] in pools_in_flush_order[i].
  bool flushed;
  u64 sync_marks[POOL_COUNT];
};

static struct pending *queued;
static struct pending *started;
static u32 started_count;

// --- Searches kept with a request. ---

// The request's search of `dir` for `kind`, made on first use.
static struct lookup *lookup_get(struct pending *p, u32 dir, int kind,
                                 struct sv name, size_t length) {
  for (struct lookup *l = p->lookups; l; l = l->next) {
    if (l->dir != dir || l->kind != kind) {
      continue;
    }
    if (LOOKUP_NAME == kind) {
      if (!sv_eq(l->name, name)) {
        continue;
      }
    }
    if (LOOKUP_ROOM == kind && l->length != length) {
      continue;
    }
    return l;
  }
  struct lookup *l = calloc(1, sizeof(*l));
  if (!l) {
    return NULL;
  }
  l->dir = dir;
  l->kind = kind;
  l->name = name;
  l->length = length;
  l->next = p->lookups;
  p->lookups = l;
  return l;
}

static err_t lookup_try(struct pending *p, u32 dir, int kind, struct sv name,
                        size_t length, const struct lookup **out) {
  struct lookup *l = lookup_get(p, dir, kind, name, length);
  if (!l) {
    return ERROR_NO_MEMORY;
  }
  TRY(lookup_run(l));
  *out = l;
  return ERROR_SUCCESS;
}

static err_t lookup_name_try(struct pending *p, u32 dir, struct sv name,
                             const struct lookup **out) {
  return lookup_try(p, dir, LOOKUP_NAME, name, 0, out);
}

// Whether `dir` holds anything but "." and "..": out->found.
static err_t lookup_child_try(struct pending *p, u32 dir,
                              const struct lookup **out) {
  return lookup_try(p, dir, LOOKUP_CHILD, C_TO_SV(""), 0, out);
}

// The inode `path` names from directory `start`, and the type the last entry
// gave it: a directory for an empty path. A doubled '/' stays put.
static err_t walk_try(struct pending *p, u32 start, struct sv path,
                      u32 *out_inode, u8 *out_type) {
  u32 cur = start;
  u8 type = TYPE_INDICATOR_DIRECTORY;
  struct sv rest = path;
  for (; !sv_isempty(rest);) {
    struct sv name = sv_split_delim(rest, &rest, '/');
    const struct lookup *entry;
    if (sv_isempty(name)) {
      continue;
    }
    if (TYPE_INDICATOR_DIRECTORY != type) {
      return ERROR_NOT_A_DIRECTORY;
    }
    TRY(lookup_name_try(p, cur, name, &entry));
    if (!entry->found) {
      return ERROR_NO_FILE;
    }
    cur = entry->inode;
    type = entry->type;
  }
  *out_inode = cur;
  *out_type = type;
  return ERROR_SUCCESS;
}

// The inode `path`'s last name is in and that name; trailing '/' are not
// part of the name ("foo/" names foo).
static err_t parent_try(struct pending *p, u32 start, const char *path,
                        u32 *out_dir, struct sv *out_name) {
  struct sv full = sv_init(path, strlen(path));
  for (; sv_length(full) > 0;) {
    if ('/' != sv_buffer(full)[sv_length(full) - 1]) {
      break;
    }
    full = sv_init(sv_buffer(full), sv_length(full) - 1);
  }
  if (0 == sv_length(full)) {
    return ERROR_NO_FILE;
  }
  size_t cut = SIZE_MAX;
  for (size_t i = sv_length(full); i > 0; i--) {
    if ('/' == sv_buffer(full)[i - 1]) {
      cut = i - 1;
      break;
    }
  }
  if (SIZE_MAX == cut) {
    *out_dir = start;
    *out_name = full;
    return ERROR_SUCCESS;
  }
  *out_name = sv_init(sv_buffer(full) + cut + 1, sv_length(full) - cut - 1);
  // What the parent is, each op checks: they answer differently.
  u8 type;
  return walk_try(p, start, sv_init(sv_buffer(full), cut), out_dir, &type);
}

// What a namespace op answers when its parent does not resolve. A name on
// the way that is a file is ENOTDIR, not a missing name.
static err_t path_error(err_t e) {
  if (ERROR_COMPLETES_LATER == e) {
    return e;
  }
  if (ERROR_RESTART == e) {
    return e;
  }
  if (ERROR_NOT_A_DIRECTORY == e) {
    return e;
  }
  return ERROR_NO_FILE;
}

// True if `inode_num` is `ancestor` or somewhere beneath it, following "..".
static err_t dir_within_try(struct pending *p, u32 inode_num, u32 ancestor,
                            bool *out) {
  *out = true;
  for (int depth = 0; depth < 4096; depth++) {
    const struct lookup *dotdot;
    if (inode_num == ancestor) {
      return ERROR_SUCCESS;
    }
    if (EXT2_ROOT_INODE == inode_num) {
      *out = false;
      return ERROR_SUCCESS;
    }
    TRY(lookup_name_try(p, inode_num, C_TO_SV(".."), &dotdot));
    if (!dotdot->found) {
      *out = false;
      return ERROR_SUCCESS;
    }
    inode_num = dotdot->inode;
  }
  return ERROR_SUCCESS;
}

// Room for a `name_length` entry in directory `dir_num` (inode `dir`): the
// slack *out_room found, or else a block to grow by, for which *out_blocks
// counts the blocks to allocate.
static err_t dir_insert_try(struct pending *p, u32 dir_num, const inode_t *dir,
                            size_t name_length, u32 *out_blocks,
                            const struct lookup **out_room) {
  u32 block;
  *out_blocks = 0;
  TRY(dir_check_linear(dir));
  if (entry_space(name_length) > block_byte_size) {
    return ERROR_INVALID_ARGUMENT;
  }
  TRY(lookup_try(p, dir_num, LOOKUP_ROOM, C_TO_SV(""), name_length, out_room));
  if ((*out_room)->found) {
    return ERROR_SUCCESS;
  }
  TRY(inode_block_to_absolute_try(dir, dir_blocks(dir), &block));
  *out_blocks = inode_block_missing(dir, dir_blocks(dir));
  return ERROR_SUCCESS;
}

static bool pending_is_io(const struct pending *p) {
  return PENDING_READ == p->kind || PENDING_WRITE == p->kind;
}

// Whether `a` and `b` may not run at the same time.
static bool pending_conflict(const struct pending *a, const struct pending *b) {
  if (0 != a->inode_num && a->inode_num == b->inode_num) {
    if (a->writer || b->writer) {
      return true;
    }
  }
  if (a->names) {
    if (!pending_is_io(b)) {
      return true;
    }
  }
  if (b->names) {
    if (!pending_is_io(a)) {
      return true;
    }
  }
  return false;
}

// Nothing started conflicts with `q`, and nothing queued before it does
// either: a request never overtakes one it conflicts with, so a write is
// not kept waiting by a stream of reads after it.
static bool pending_can_start(const struct pending *q) {
  if (started_count >= STARTED_MAX) {
    return false;
  }
  for (const struct pending *e = queued; e != q; e = e->next) {
    if (pending_conflict(q, e)) {
      return false;
    }
  }
  for (const struct pending *s = started; s; s = s->next) {
    if (pending_conflict(q, s)) {
      return false;
    }
  }
  return true;
}

static bool inode_in_flight(u32 inode_num, const struct pending *self) {
  for (const struct pending *q = queued; q; q = q->next) {
    if (q != self && q->inode_num == inode_num) {
      return true;
    }
  }
  for (const struct pending *s = started; s; s = s->next) {
    if (s != self && s->inode_num == inode_num) {
      return true;
    }
  }
  return false;
}

// For an op that learns its inode only once started (O_TRUNC): whether
// another started request holds it.
static bool inode_busy(const struct pending *p) {
  for (const struct pending *s = started; s; s = s->next) {
    if (s == p) {
      continue;
    }
    if (s->inode_num == p->inode_num) {
      return true;
    }
  }
  return false;
}

// What a request needs once it starts: room for a plain READ's or
// GETDENT's bytes. False when there is no memory for them.
static bool pending_prepare(struct pending *p) {
  struct fs_server_request *r = p->request;
  if (PENDING_READ != p->kind && PENDING_GETDENT != p->kind) {
    return true;
  }
  // A READ_BUF's buffer is the client's.
  if (r->buf) {
    return true;
  }
  if (0 == r->count) {
    return true;
  }
  p->staged = malloc(r->count);
  if (!p->staged) {
    return false;
  }
  r->buf = p->staged;
  return true;
}

static void pending_free(struct pending *p) {
  struct lookup *l = p->lookups;
  for (; l;) {
    struct lookup *next = l->next;
    free(l);
    l = next;
  }
  free(p->staged);
  free(p);
}

static void pending_finish(struct pending *p, err_t status) {
  struct fs_server_request *r = p->request;
  if (!r) {
    if (ERROR_SUCCESS != status) {
      LOG("releasing inode %u failed: %s (%d)\n", p->inode_num,
          error_name(status), status);
    }
    pending_free(p);
    return;
  }
#if EXT2FSD_DIAG_LOGGING
  LOG("DIAG client request complete kind=%d reply_od=%d status=%d\n", p->kind,
      r->reply_od, status);
#endif
  if (pending_is_io(p)) {
    r->length = p->done;
  }
  if (PENDING_WATCH != p->kind) {
    fs_server_complete(r, status);
    pending_free(p);
    return;
  }
  // r is freed by the answer.
  int od = r->listener;
  if (fs_server_complete(r, status)) {
    pending_free(p);
    return;
  }
  // The client never got the reply, so it does not know the watch exists.
  if (ERROR_SUCCESS == status) {
    watch_end(od);
  }
  pending_free(p);
}

static void pending_append(struct pending **list, struct pending *p) {
  p->next = NULL;
  for (; *list;) {
    list = &(*list)->next;
  }
  *list = p;
}

// Starts every queued request that may start, in arrival order. True if
// any did.
static bool start_queued(void) {
  bool any = false;
  struct pending **link = &queued;
  for (; *link;) {
    struct pending *q = *link;
    if (!pending_can_start(q)) {
      link = &q->next;
      continue;
    }
    *link = q->next;
    any = true;
    if (!pending_prepare(q)) {
      pending_finish(q, ERROR_NO_MEMORY);
      continue;
    }
    pending_append(&started, q);
    started_count++;
  }
  return any;
}

static err_t pending_step(struct pending *p);

void ext2fsd_pump(void) {
  bool changed = true;
  for (; changed;) {
    changed = false;
    struct pending **link = &started;
    for (; *link;) {
      struct pending *p = *link;
      block_step();
      err_t status = pending_step(p);
      // Never answered to a client: the same request, as a new step.
      if (ERROR_RESTART == status) {
        continue;
      }
      if (ERROR_COMPLETES_LATER == status) {
        link = &p->next;
        continue;
      }
      *link = p->next;
      started_count--;
      pending_finish(p, status);
      changed = true;
    }
    if (start_queued()) {
      changed = true;
    }
  }
}

// --- Steps: each fetches what it needs and changes nothing until all of
// it is cached. ERROR_COMPLETES_LATER means it waits, to be stepped again.
// ---

// How far past a missing block a read or a directory search reads ahead.
#define FETCH_AHEAD_BYTES (1u << 20)

// Reads ahead blocks [i, end) of `inode`, up to FETCH_AHEAD_BYTES of them.
// Stops early at an indirect block that is not cached yet.
static void fetch_ahead(const inode_t *inode, u32 i, u32 end) {
  if (!block_prefetch_has_room(&data_pool)) {
    return;
  }
  // The smallest ext2 block is 1024 bytes.
  static u32 blocks[FETCH_AHEAD_BYTES / 1024];
  u32 limit = i + FETCH_AHEAD_BYTES / block_byte_size;
  u32 n = 0;
  if (end > limit) {
    end = limit;
  }
  for (; i < end; i++) {
    if (ERROR_SUCCESS != inode_block_to_absolute_try(inode, i, &blocks[n])) {
      break;
    }
    n++;
  }
  block_prefetch(&data_pool, blocks, n);
}

// Into r->buf: the client's buffer, or what pending_prepare() staged.
static err_t read_step(struct pending *p) {
  struct fs_server_request *r = p->request;
  inode_t inode;
  block_step();
  TRY(inode_try(p->inode_num, &inode));
  if (inode_is_dir(&inode)) {
    return ERROR_IS_A_DIRECTORY;
  }
  u64 size = inode_file_size(&inode);
  u32 total_blocks = (u32)((size + block_byte_size - 1) / block_byte_size);
  for (;;) {
    u32 block;
    u8 *data;
    block_step();
    u64 at = r->offset + p->done;
    if (p->done == r->count) {
      if (r->count >= 32768 && at < size) {
        u32 next_logical = (u32)(at / block_byte_size);
        fetch_ahead(&inode, next_logical, total_blocks);
      }
      return ERROR_SUCCESS;
    }
    if (at >= size) {
      return ERROR_SUCCESS;
    }
    u32 logical = (u32)(at / block_byte_size);
    u32 within = (u32)(at % block_byte_size);
    u64 len = block_byte_size - within;
    if (len > r->count - p->done) {
      len = r->count - p->done;
    }
    if (len > size - at) {
      len = size - at;
    }
    u8 *to = (u8 *)r->buf + p->done;
    TRY(inode_block_to_absolute_try(&inode, logical, &block));
    if (0 == block) {
      memset(to, 0, len); // a hole
      p->done += len;
      continue;
    }
    err_t e = block_fetch(&data_pool, block, &data);
    if (ERROR_COMPLETES_LATER == e) {
      fetch_ahead(&inode, logical, total_blocks);
      return e;
    }
    TRY(e);
    memcpy(to, data + within, len);
    p->done += len;
  }
}

// One block's worth of a write: all of it, or nothing and a wait.
static err_t write_chunk(struct pending *p) {
  struct fs_server_request *r = p->request;
  inode_t inode;
  u32 block;
  TRY(inode_try(p->inode_num, &inode));
  u64 at = r->offset + p->done;
  u32 logical = (u32)(at / block_byte_size);
  u32 within = (u32)(at % block_byte_size);
  u64 len = block_byte_size - within;
  if (len > p->count - p->done) {
    len = p->count - p->done;
  }
  TRY(inode_block_to_absolute_try(&inode, logical, &block));
  TRY(alloc_blocks_try(inode_block_missing(&inode, logical)));
  // A partial write keeps the rest of a block that is already there.
  if (0 != block && len < block_byte_size) {
    u8 *unused;
    TRY(block_fetch(&data_pool, block, &unused));
  }

  const u8 *from = (const u8 *)r->buf + p->done;
  block = inode_block_alloc(&inode, logical);
  if (len == block_byte_size) {
    memcpy(block_replace(&data_pool, block), from, len);
  } else {
    memcpy(held(&data_pool, block) + within, from, len);
    block_dirty(&data_pool, block);
  }
  p->done += len;
  if (at + len > inode_file_size(&inode)) {
    inode_set_size(&inode, at + len);
  }
  inode.last_modification_time = (u32)(uptime_ms() / 1000);
  inode_put(p->inode_num, &inode);
  return ERROR_SUCCESS;
}

static err_t write_step(struct pending *p) {
  struct fs_server_request *r = p->request;
  if (!p->prepared) {
    inode_t inode;
    TRY(inode_try(p->inode_num, &inode));
    if (inode_is_dir(&inode)) {
      return ERROR_IS_A_DIRECTORY;
    }
    // Held alone from here on, so nothing grows the file between reading
    // its size and writing at it.
    if (r->flags & O_APPEND) {
      r->offset = inode_file_size(&inode);
    }
    u64 max = file_size_max();
    p->count = r->count;
    if (p->count > 0 && r->offset >= max) {
      return ERROR_WRITE_EXCEEDS_BOUNDS;
    }
    if (p->count > max - r->offset) {
      p->count = max - r->offset;
    }
    p->prepared = true;
  }
  for (; p->done < p->count;) {
    block_step();
    err_t e = write_chunk(p);
    if (ERROR_COMPLETES_LATER == e) {
      return e;
    }
    // A failure ends a write short, and fails one that wrote nothing.
    if (ERROR_SUCCESS != e && p->done > 0) {
      inode_modified_by(p->conn_id, p->inode_num);
      return ERROR_SUCCESS;
    }
    TRY(e);
  }
  if (p->done > 0) {
    inode_modified_by(p->conn_id, p->inode_num);
  }
  return ERROR_SUCCESS;
}

static err_t open_done(struct pending *p, u32 inode_num, bool modified) {
  struct fs_server_request *r = p->request;
  inode_t inode;
  TRY(inode_try(inode_num, &inode));
  if (!remember_open_conn(r->offered, inode_num, modified)) {
    LOG("open refused: out of memory growing open_conns\n");
    return ERROR_NO_MEMORY;
  }
  // NULL scope: the inode just recorded is this connection's identity, so
  // libfsserver must not also track a path for it.
  fs_server_add_client_under(r->offered, NULL, r->flags);
  if (0 != r->handle) {
    if (!fs_server_inherit_buffer(r->connection, r->offered, r->handle)) {
      struct open_conn unused;
      take_open_conn(r->offered, &unused);
      fs_server_remove_client(r->offered);
      return ERROR_INVALID_ARGUMENT;
    }
  }
  memset(&r->stat, 0, sizeof(r->stat));
  r->stat.st_ino = inode_num;
  r->stat.st_mode = inode.types_permissions;
  r->stat.st_nlink = inode.num_hard_links;
  r->stat.st_size = (off_t)inode_file_size(&inode);
  r->offered = -1;
  return ERROR_SUCCESS;
}

// O_TRUNC of an existing file: held as a writer once known, after what
// started on it first.
static err_t open_truncate(struct pending *p) {
  inode_t inode;
  p->inode_num = p->target;
  p->writer = true;
  if (inode_busy(p)) {
    return ERROR_COMPLETES_LATER;
  }
  TRY(inode_try(p->target, &inode));
  // O_TRUNC is the server's to honour: it releases blocks.
  if (EXT2_INODE_MODE_REG != (inode.types_permissions & EXT2_TYPE_MASK)) {
    return open_done(p, p->target, false);
  }
  TRY(truncate_to(p->target, 0));
  err_t e;
  if (ERROR_SUCCESS != (e = open_done(p, p->target, true))) {
    // Truncated, with no connection to report it at close.
    watch_inode_changed(p->target);
  }
  return e;
}

static err_t open_create(struct pending *p, u32 dir_num, struct sv name) {
  struct fs_server_request *r = p->request;
  inode_t dir;
  const struct lookup *room;
  u32 grow;
  if (!(r->flags & O_CREAT)) {
    return ERROR_NO_FILE;
  }
  if (ends_in_slash(r->path)) {
    return ERROR_IS_A_DIRECTORY;
  }
  TRY(name_check(name));
  TRY(inode_try(dir_num, &dir));
  TRY(dir_accepts_entries(&dir));
  TRY(dir_insert_try(p, dir_num, &dir, sv_length(name), &grow, &room));
  TRY(alloc_inode_try());
  TRY(alloc_blocks_try(grow));

  u32 inode_num = alloc_inode(false);
  inode_t inode;
  memset(&inode, 0, sizeof(inode));
  inode.types_permissions = EXT2_INODE_MODE_REG | 0644;
  inode.num_hard_links = 1;
  u32 now = (u32)(uptime_ms() / 1000);
  inode.creation_time = now;
  inode.last_access_time = now;
  inode.last_modification_time = now;
  inode_put(inode_num, &inode);
  dir_insert(dir_num, room, name, inode_num, TYPE_INDICATOR_REGULAR);
  watch_name_created(dir_num, name, inode_num);
  err_t e;
  if (ERROR_SUCCESS != (e = open_done(p, inode_num, true))) {
    // Created, with no connection to report it at close.
    watch_inode_changed(inode_num);
  }
  return e;
}

// A path whose last name would be in a file: through a file named on the
// way, or a name relative to a file's own connection.
static err_t open_not_in_directory(struct pending *p, u32 dir_num) {
  if (dir_num != p->start) {
    return ERROR_NOT_A_DIRECTORY;
  }
  if (p->request->flags & O_CREAT) {
    return ERROR_NOT_A_DIRECTORY;
  }
  return ERROR_NO_FILE;
}

// A path naming the directory it resolves from: "" or "/".
static bool path_is_start(struct sv path) {
  if (sv_isempty(path)) {
    return true;
  }
  return sv_eq(path, C_TO_SV("/"));
}

static err_t open_step(struct pending *p) {
  struct fs_server_request *r = p->request;
  u32 dir_num;
  struct sv name;
  const struct lookup *entry;
  if (p->truncating) {
    return open_truncate(p);
  }
  struct sv full = sv_init(r->path, strlen(r->path));
  if (path_is_start(full)) {
    if (r->flags & O_TRUNC) {
      return ERROR_IS_A_DIRECTORY;
    }
    return open_done(p, p->start, false);
  }
  TRY(parent_try(p, p->start, r->path, &dir_num, &name));
  err_t e = lookup_name_try(p, dir_num, name, &entry);
  if (ERROR_NOT_A_DIRECTORY == e) {
    return open_not_in_directory(p, dir_num);
  }
  TRY(e);
  if (!entry->found) {
    return open_create(p, dir_num, name);
  }
  u32 found = entry->inode;
  bool is_dir = TYPE_INDICATOR_DIRECTORY == entry->type;
  bool wants_dir = 0 != (r->flags & O_DIRECTORY);
  if (ends_in_slash(r->path)) {
    wants_dir = true;
  }
  if (wants_dir && !is_dir) {
    return ERROR_NOT_A_DIRECTORY;
  }
  if ((r->flags & O_CREAT) && (r->flags & O_EXCL)) {
    return ERROR_FILE_ALREADY_EXISTS;
  }
  // O_WRITE alone stays legal: a writable directory connection is the
  // write capability for the subtree beneath it.
  if (is_dir && (r->flags & O_TRUNC)) {
    return ERROR_IS_A_DIRECTORY;
  }
  if (r->flags & O_TRUNC) {
    p->target = found;
    p->truncating = true;
    return open_truncate(p);
  }
  return open_done(p, found, false);
}

// A cookie is a record's offset, stable because records never move; one can
// be folded into its predecessor, so a block is always walked from its
// start. Goes on from block p->bi with p->done bytes of records already
// put, a whole block per step.
static err_t getdent_step(struct pending *p) {
  struct fs_server_request *r = p->request;
  if (!p->prepared) {
    p->bi = (u32)(r->offset / block_byte_size);
    p->prepared = true;
  }
  struct fs_dirents out = {r->buf, r->count, p->done};
  for (;; p->bi++) {
    inode_t dir;
    u32 block;
    u8 *data;
    block_step();
    TRY(inode_try(p->inode_num, &dir));
    if (!inode_is_dir(&dir)) {
      return ERROR_NOT_A_DIRECTORY;
    }
    if (p->bi >= dir_blocks(&dir)) {
      break;
    }
    TRY(inode_block_to_absolute_try(&dir, p->bi, &block));
    if (0 == block) {
      continue;
    }
    err_t status = block_fetch(&data_pool, block, &data);
    if (ERROR_COMPLETES_LATER == status) {
      fetch_ahead(&dir, p->bi, dir_blocks(&dir));
      return status;
    }
    TRY(status);
    u64 base = (u64)p->bi * block_byte_size;
    u32 offset = 0;
    for (; entry_fits(data, offset);) {
      const direntry_header_t *e = (const direntry_header_t *)(data + offset);
      u64 cookie = base + offset;
      offset += e->size;
      if (cookie < r->offset) {
        continue;
      }
      if (0 == e->inode || 0 == e->name_length) {
        continue;
      }
      if (!fs_dirents_put(&out, cookie + e->size, e->inode,
                          (const char *)e + sizeof(*e), e->name_length)) {
        goto full;
      }
    }
    p->done = out.used;
  }
full:
  r->length = out.used;
  if (0 == out.used) {
    return ERROR_END_OF_DIRECTORY;
  }
  return ERROR_SUCCESS;
}

// i_mode and st_mode share one encoding.
static err_t stat_step(struct pending *p) {
  struct fs_server_request *r = p->request;
  inode_t inode;
  TRY(inode_try(p->inode_num, &inode));
  memset(&r->stat, 0, sizeof(r->stat));
  r->stat.st_ino = p->inode_num;
  r->stat.st_mode = inode.types_permissions;
  r->stat.st_nlink = inode.num_hard_links;
  r->stat.st_size = (off_t)inode_file_size(&inode);
  return ERROR_SUCCESS;
}

// Answered once everything dirty when it arrived is on the device.
static err_t sync_step(struct pending *p) {
  if (!p->flushed) {
    ext2fsd_flush_dirty(p->sync_marks);
    p->flushed = true;
  }
  for (int i = 0; i < POOL_COUNT; i++) {
    TRY(block_flush_wait(pools_in_flush_order[i], p->sync_marks[i]));
  }
  return ERROR_SUCCESS;
}

// open()/mkdir() mode never reaches a server.
static err_t mkdir_step(struct pending *p) {
  struct fs_server_request *r = p->request;
  u32 dir_num;
  struct sv name;
  inode_t dir;
  const struct lookup *existing;
  const struct lookup *room;
  u32 grow;
  err_t e = parent_try(p, p->start, r->path, &dir_num, &name);
  if (ERROR_SUCCESS != e) {
    return path_error(e);
  }
  TRY(lookup_name_try(p, dir_num, name, &existing));
  if (existing->found) {
    return ERROR_FILE_ALREADY_EXISTS;
  }
  TRY(name_check(name));
  TRY(inode_try(dir_num, &dir));
  TRY(dir_accepts_entries(&dir));
  TRY(dir_insert_try(p, dir_num, &dir, sv_length(name), &grow, &room));
  TRY(alloc_inode_try());
  TRY(alloc_blocks_try(grow + 1));

  u32 inode_num = alloc_inode(true);
  inode_t inode;
  memset(&inode, 0, sizeof(inode));
  inode.types_permissions = EXT2_INODE_MODE_DIR | 0755;
  // Two: its own "." plus the entry the parent is about to gain.
  inode.num_hard_links = 2;
  u32 now = (u32)(uptime_ms() / 1000);
  inode.creation_time = now;
  inode.last_access_time = now;
  inode.last_modification_time = now;
  u32 block = inode_block_alloc(&inode, 0);
  // A directory's length is always a whole number of blocks.
  inode_set_size(&inode, block_byte_size);
  u8 *data = held(&data_pool, block);
  direntry_header_t *dot = (direntry_header_t *)data;
  dot->size = (u16)entry_space(1);
  entry_fill(dot, C_TO_SV("."), inode_num, TYPE_INDICATOR_DIRECTORY);
  direntry_header_t *dotdot = (direntry_header_t *)(data + dot->size);
  // The last entry in a directory block spans the rest of it.
  dotdot->size = (u16)(block_byte_size - dot->size);
  entry_fill(dotdot, C_TO_SV(".."), dir_num, TYPE_INDICATOR_DIRECTORY);
  block_dirty(&data_pool, block);
  inode_put(inode_num, &inode);
  dir_insert(dir_num, room, name, inode_num, TYPE_INDICATOR_DIRECTORY);
  watch_name_changed(dir_num, name, inode_num);
  // The parent gains a link for "..", which e2fsck's pass 4 checks.
  inode_add_links(dir_num, 1);
  return ERROR_SUCCESS;
}

// Goes on to free what lost its last name, once the names changed.
static err_t release_after(struct pending *p, u32 inode_num) {
  p->target = inode_num;
  p->releasing = true;
  block_step();
  return release_try(inode_num, p);
}

static err_t unlink_step(struct pending *p) {
  struct fs_server_request *r = p->request;
  u32 dir_num;
  struct sv name;
  inode_t dir;
  inode_t inode;
  const struct lookup *entry;
  if (p->releasing) {
    return release_try(p->target, p);
  }
  err_t e = parent_try(p, p->start, r->path, &dir_num, &name);
  if (ERROR_SUCCESS != e) {
    return path_error(e);
  }
  e = lookup_name_try(p, dir_num, name, &entry);
  if (ERROR_SUCCESS != e) {
    return path_error(e);
  }
  if (!entry->found) {
    return ERROR_NO_FILE;
  }
  if (TYPE_INDICATOR_DIRECTORY == entry->type) {
    return ERROR_PERMISSION_DENIED; // rmdir's job
  }
  // "f/" names a directory, and f is not one.
  if (ends_in_slash(r->path)) {
    return ERROR_NOT_A_DIRECTORY;
  }
  u32 target = entry->inode;
  TRY(inode_try(dir_num, &dir));
  TRY(dir_check_linear(&dir));
  TRY(inode_try(target, &inode));

  dir_remove(entry->block, entry->offset);
  watch_name_changed(dir_num, name, 0);
  if (inode.num_hard_links > 0) {
    inode.num_hard_links--;
  }
  inode_put(target, &inode);
  return release_after(p, target);
}

static err_t rmdir_step(struct pending *p) {
  struct fs_server_request *r = p->request;
  u32 dir_num;
  struct sv name;
  inode_t dir;
  inode_t target_inode;
  const struct lookup *entry;
  const struct lookup *child;
  if (p->releasing) {
    return release_try(p->target, p);
  }
  err_t e = parent_try(p, p->start, r->path, &dir_num, &name);
  if (ERROR_SUCCESS != e) {
    return path_error(e);
  }
  e = lookup_name_try(p, dir_num, name, &entry);
  if (ERROR_SUCCESS != e) {
    return path_error(e);
  }
  if (!entry->found) {
    return ERROR_NO_FILE;
  }
  if (TYPE_INDICATOR_DIRECTORY != entry->type) {
    return ERROR_NOT_A_DIRECTORY;
  }
  u32 target = entry->inode;
  if (EXT2_ROOT_INODE == target) {
    return ERROR_INVALID_ARGUMENT;
  }
  TRY(lookup_child_try(p, target, &child));
  if (child->found) {
    return ERROR_FILE_ALREADY_EXISTS;
  }
  TRY(inode_try(dir_num, &dir));
  TRY(dir_check_linear(&dir));
  TRY(inode_try(target, &target_inode));

  dir_remove(entry->block, entry->offset);
  watch_name_changed(dir_num, name, 0);
  watch_dir_removed(target);
  // "." and the parent's entry; the parent loses the removed "..".
  inode_add_links(target, -2);
  inode_add_links(dir_num, -1);
  return release_after(p, target);
}

static err_t rename_step(struct pending *p) {
  struct fs_server_request *r = p->request;
  const char *from = r->path;
  const char *to = r->to;
  u32 from_dir;
  u32 to_dir;
  struct sv from_name;
  struct sv to_name;
  inode_t from_inode;
  inode_t to_inode;
  inode_t target_inode;
  const struct lookup *source_entry;
  const struct lookup *target_entry;
  const struct lookup *room = NULL;
  const struct lookup *dotdot = NULL;
  u32 grow = 0;
  if (p->releasing) {
    return release_try(p->target, p);
  }
  err_t e = parent_try(p, p->start, from, &from_dir, &from_name);
  if (ERROR_SUCCESS != e) {
    return path_error(e);
  }
  e = parent_try(p, p->start, to, &to_dir, &to_name);
  if (ERROR_SUCCESS != e) {
    return path_error(e);
  }
  TRY(inode_try(from_dir, &from_inode));
  if (!inode_is_dir(&from_inode)) {
    return ERROR_NOT_A_DIRECTORY;
  }
  TRY(inode_try(to_dir, &to_inode));
  TRY(dir_accepts_entries(&to_inode));
  TRY(lookup_name_try(p, from_dir, from_name, &source_entry));
  if (!source_entry->found) {
    return ERROR_NO_FILE;
  }
  u32 source = source_entry->inode;
  u8 type = source_entry->type;
  bool moving_directory = TYPE_INDICATOR_DIRECTORY == type;
  if (!moving_directory) {
    if (ends_in_slash(from)) {
      return ERROR_NOT_A_DIRECTORY;
    }
    if (ends_in_slash(to)) {
      return ERROR_NOT_A_DIRECTORY;
    }
  }

  TRY(lookup_name_try(p, to_dir, to_name, &target_entry));
  bool replacing = target_entry->found;
  u32 target = 0;
  bool target_is_directory = false;
  if (replacing) {
    target = target_entry->inode;
    target_is_directory = TYPE_INDICATOR_DIRECTORY == target_entry->type;
    if (target == source) {
      return ERROR_SUCCESS;
    }
    if (moving_directory && !target_is_directory) {
      return ERROR_NOT_A_DIRECTORY;
    }
    if (!moving_directory && target_is_directory) {
      return ERROR_IS_A_DIRECTORY;
    }
    if (target_is_directory) {
      const struct lookup *child;
      TRY(lookup_child_try(p, target, &child));
      if (child->found) {
        return ERROR_FILE_ALREADY_EXISTS;
      }
    }
    TRY(inode_try(target, &target_inode));
  } else {
    TRY(name_check(to_name));
    TRY(dir_insert_try(p, to_dir, &to_inode, sv_length(to_name), &grow, &room));
  }
  bool moving_across = moving_directory && from_dir != to_dir;
  if (moving_directory) {
    bool within;
    TRY(dir_within_try(p, to_dir, source, &within));
    if (within) {
      return ERROR_INVALID_ARGUMENT;
    }
  }
  if (moving_across) {
    TRY(lookup_name_try(p, source, C_TO_SV(".."), &dotdot));
    if (!dotdot->found) {
      LOG("directory %u has no \"..\"\n", source);
      return ERROR_GENERIC_TODO;
    }
  }
  TRY(dir_check_linear(&from_inode));
  TRY(alloc_blocks_try(grow));

  // The new name first: a crash in between leaves two links, not none.
  if (replacing) {
    dir_set_inode(target_entry->block, target_entry->offset, source, type);
  } else {
    dir_insert(to_dir, room, to_name, source, type);
  }
  dir_remove(source_entry->block, source_entry->offset);
  watch_name_changed(to_dir, to_name, source);
  watch_name_changed(from_dir, from_name, 0);
  if (moving_across) {
    dir_set_inode(dotdot->block, dotdot->offset, to_dir,
                  TYPE_INDICATOR_DIRECTORY);
    inode_add_links(from_dir, -1);
    inode_add_links(to_dir, 1);
  }
  if (!replacing) {
    return ERROR_SUCCESS;
  }
  if (target_is_directory) {
    inode_add_links(target, -2);
    inode_add_links(to_dir, -1);
    watch_dir_removed(target);
  } else {
    inode_add_links(target, -1);
  }
  return release_after(p, target);
}

static err_t truncate_step(struct pending *p) {
  u64 length = p->request->offset;
  inode_t inode;
  TRY(inode_try(p->inode_num, &inode));
  if (EXT2_INODE_MODE_REG != (inode.types_permissions & EXT2_TYPE_MASK)) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (length > file_size_max()) {
    return ERROR_WRITE_EXCEEDS_BOUNDS;
  }
  if (length < inode_file_size(&inode)) {
    TRY(truncate_to(p->inode_num, length));
    block_step();
    TRY(inode_try(p->inode_num, &inode));
  } else {
    inode_set_size(&inode, length);
  }
  inode.last_modification_time = (u32)(uptime_ms() / 1000);
  inode_put(p->inode_num, &inode);
  inode_modified_by(p->conn_id, p->inode_num);
  return ERROR_SUCCESS;
}

static err_t watch_step(struct pending *p) {
  struct fs_server_request *r = p->request;
  u32 dir_num;
  struct sv name;
  inode_t dir;
  const struct lookup *entry;
  TRY(parent_try(p, p->start, r->path, &dir_num, &name));
  TRY(inode_try(dir_num, &dir));
  // A removed directory still open on a connection: its inode is reused later.
  TRY(dir_accepts_entries(&dir));
  TRY(lookup_name_try(p, dir_num, name, &entry));
  u32 inode_num = 0;
  if (entry->found) {
    inode_num = entry->inode;
    // "f/" names a directory, and f is not one.
    if (TYPE_INDICATOR_DIRECTORY != entry->type) {
      if (ends_in_slash(r->path)) {
        return ERROR_NOT_A_DIRECTORY;
      }
    }
  }
  if (!watch_add(r->listener, dir_num, name, inode_num)) {
    LOG("watch refused: out of memory growing watches\n");
    return ERROR_NO_MEMORY;
  }
  if (!fs_server_watch_od(r->listener, watch_closed)) {
    watch_forget(r->listener);
    return ERROR_NO_MEMORY;
  }
  return ERROR_SUCCESS;
}

// Keeps the type nibble; only the permission bits change.
static err_t chmod_step(struct pending *p) {
  inode_t inode;
  TRY(inode_try(p->inode_num, &inode));
  inode.types_permissions = (u16)((inode.types_permissions & EXT2_TYPE_MASK) |
                                  ((u32)p->request->flags & 07777));
  inode_put(p->inode_num, &inode);
  return ERROR_SUCCESS;
}

static err_t pending_step(struct pending *p) {
  switch (p->kind) {
  case PENDING_READ:
    return read_step(p);
  case PENDING_WRITE:
    return write_step(p);
  case PENDING_OPEN:
    return open_step(p);
  case PENDING_GETDENT:
    return getdent_step(p);
  case PENDING_STAT:
    return stat_step(p);
  case PENDING_SYNC:
    return sync_step(p);
  case PENDING_MKDIR:
    return mkdir_step(p);
  case PENDING_UNLINK:
    return unlink_step(p);
  case PENDING_RMDIR:
    return rmdir_step(p);
  case PENDING_RENAME:
    return rename_step(p);
  case PENDING_TRUNCATE:
    return truncate_step(p);
  case PENDING_WATCH:
    return watch_step(p);
  case PENDING_CHMOD:
    return chmod_step(p);
  case PENDING_RELEASE:
    return release_try(p->inode_num, p);
  }
  LOG("pending request of unknown kind %d\n", p->kind);
  abort();
}

// --- fs_server_ops: each queues its request and answers it from a step. ---

static struct pending *pending_new(int kind, struct fs_server_request *r,
                                   u32 inode_num, bool writer, bool names,
                                   u32 start) {
  struct pending *p = calloc(1, sizeof(*p));
  if (!p) {
    return NULL;
  }
  p->kind = kind;
  p->request = r;
  p->inode_num = inode_num;
  p->writer = writer;
  p->names = names;
  p->start = start;
#if EXT2FSD_DIAG_LOGGING
  if (r) {
    LOG("DIAG client request create kind=%d reply_od=%d\n", kind, r->reply_od);
  }
#endif
  return p;
}

static err_t pending_submit(struct pending *p) {
  pending_append(&queued, p);
  ext2fsd_pump();
  return ERROR_COMPLETES_LATER;
}

static err_t pending_queue(int kind, struct fs_server_request *r, u32 inode_num,
                           bool writer, bool names, u32 start) {
  struct pending *p = pending_new(kind, r, inode_num, writer, names, start);
  if (!p) {
    return ERROR_NO_MEMORY;
  }
  return pending_submit(p);
}

// The directory a path resolves from: the connection's inode, or the root
// for the attach connection.
static u32 path_start(int connection) {
  u32 inode_num;
  if (find_open_conn(connection, &inode_num)) {
    return inode_num;
  }
  return EXT2_ROOT_INODE;
}

static err_t ext2fsd_open(struct fs_server_request *r) {
  if (-1 == r->offered) {
    return ERROR_INVALID_ARGUMENT;
  }
  bool names = 0 != (r->flags & (O_CREAT | O_TRUNC));
  return pending_queue(PENDING_OPEN, r, 0, false, names,
                       path_start(r->connection));
}

static err_t ext2fsd_read(struct fs_server_request *r) {
  u32 inode_num;
  if (!find_open_conn(r->connection, &inode_num)) {
    return ERROR_INVALID_ARGUMENT;
  }
  return pending_queue(PENDING_READ, r, inode_num, false, false, 0);
}

static err_t ext2fsd_write(struct fs_server_request *r) {
  struct open_conn *c = open_conn_find(r->connection);
  if (!c) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct pending *p =
      pending_new(PENDING_WRITE, r, c->inode_num, true, false, 0);
  if (!p) {
    return ERROR_NO_MEMORY;
  }
  p->conn_id = c->id;
  return pending_submit(p);
}

static err_t ext2fsd_getdent(struct fs_server_request *r) {
  u32 inode_num;
  if (!find_open_conn(r->connection, &inode_num)) {
    return ERROR_INVALID_OD;
  }
  return pending_queue(PENDING_GETDENT, r, inode_num, false, false, 0);
}

static err_t ext2fsd_stat(struct fs_server_request *r) {
  u32 inode_num;
  if (!find_open_conn(r->connection, &inode_num)) {
    return ERROR_INVALID_OD;
  }
  return pending_queue(PENDING_STAT, r, inode_num, false, false, 0);
}

static err_t ext2fsd_sync(struct fs_server_request *r) {
  return pending_queue(PENDING_SYNC, r, 0, false, false, 0);
}

static err_t ext2fsd_mkdir(struct fs_server_request *r) {
  return pending_queue(PENDING_MKDIR, r, 0, false, true,
                       path_start(r->connection));
}

static err_t ext2fsd_unlink(struct fs_server_request *r) {
  return pending_queue(PENDING_UNLINK, r, 0, false, true,
                       path_start(r->connection));
}

static err_t ext2fsd_rmdir(struct fs_server_request *r) {
  return pending_queue(PENDING_RMDIR, r, 0, false, true,
                       path_start(r->connection));
}

static err_t ext2fsd_rename(struct fs_server_request *r) {
  return pending_queue(PENDING_RENAME, r, 0, false, true,
                       path_start(r->connection));
}

static err_t ext2fsd_truncate(struct fs_server_request *r) {
  struct open_conn *c = open_conn_find(r->connection);
  if (!c) {
    return ERROR_INVALID_OD;
  }
  struct pending *p =
      pending_new(PENDING_TRUNCATE, r, c->inode_num, true, true, 0);
  if (!p) {
    return ERROR_NO_MEMORY;
  }
  p->conn_id = c->id;
  return pending_submit(p);
}

static err_t ext2fsd_watch(struct fs_server_request *r) {
  return pending_queue(PENDING_WATCH, r, 0, false, false,
                       path_start(r->connection));
}

static err_t ext2fsd_chmod(struct fs_server_request *r) {
  u32 inode_num;
  if (!find_open_conn(r->connection, &inode_num)) {
    return ERROR_INVALID_OD;
  }
  return pending_queue(PENDING_CHMOD, r, inode_num, true, false, 0);
}

// An inode with no links lives until its last connection closes. Nothing
// can name it, so freeing it holds only the inode.
static void ext2fsd_on_conn_closed(int od) {
  struct open_conn c;
  bool had = take_open_conn(od, &c);
  sa_close(od);
  if (!had) {
    return;
  }
  if (c.modified) {
    watch_inode_changed(c.inode_num);
  }
  inode_t inode;
  block_step();
  if (ERROR_SUCCESS == inode_try(c.inode_num, &inode)) {
    if (0 != inode.num_hard_links) {
      return;
    }
  }
  if (ERROR_NO_MEMORY ==
      pending_queue(PENDING_RELEASE, NULL, c.inode_num, true, false, 0)) {
    LOG("no memory to release inode %u\n", c.inode_num);
  }
}

static const struct fs_server_ops ext2fsd_ops = {
    .open = ext2fsd_open,
    .read = ext2fsd_read,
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
    .chmod = ext2fsd_chmod,
    .watch = ext2fsd_watch,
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
  u64 unused[POOL_COUNT];
  ext2fsd_flush_dirty(unused);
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
  err_t e = parse_superblock();
  if (ERROR_SUCCESS != e) {
    LOG("parse_superblock failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  LOG("superblock parsed: block_size=%ld inode_size=%ld\n",
      (long)block_byte_size, (long)inode_size);
  if (!block_pool_init(&alloc_pool, sda_fd, block_byte_size,
                       ALLOC_POOL_BYTES)) {
    return 1;
  }
  if (!block_pool_init(&inode_pool, sda_fd, block_byte_size,
                       INODE_POOL_BYTES)) {
    return 1;
  }
  if (!block_pool_init(&data_pool, sda_fd, block_byte_size, DATA_POOL_BYTES)) {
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
  fs_server_set_own_output(FS_OP_READ);
  fs_server_set_own_output(FS_OP_GETDENT);
  // Nothing is staged for a buffer transfer, so none needs a cap.
  fs_server_set_transfer_max(SIZE_MAX);
  fs_server_run(server_channels, 1, &ext2fsd_ops, ext2fsd_poll);
}
