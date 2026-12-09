// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <mmu.h>
#include <string.h>
#include <ubuf.h>

WARN_UNUSED err_t ubuf_user(u64 addr, u64 length, struct ubuf *out) {
  if (length > 0 && (0 == addr || !mmu_is_user_range((void *)addr, length))) {
    return ERROR_INVALID_USER_MEMORY;
  }
  *out = (struct ubuf){.addr = addr, .length = length, .kernel = false};
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t ubuf_user_array(u64 addr, u64 count, u64 size,
                                  struct ubuf *out) {
  u64 length;
  if (__builtin_mul_overflow(count, size, &length)) {
    return ERROR_INVALID_USER_MEMORY;
  }
  return ubuf_user(addr, length, out);
}

WARN_UNUSED err_t ubuf_user_optional(u64 addr, u64 length,
                                     struct ubuf_optional *out) {
  if (0 == addr) {
    *out = (struct ubuf_optional){.present = false};
    return ERROR_SUCCESS;
  }
  out->present = true;
  return ubuf_user(addr, length, &out->buf);
}

struct ubuf ubuf_kernel(void *p, u64 length) {
  // A user address wrapped as kernel memory would skip every check.
  sa_assert_check(0 == length || !mmu_is_user_range(p, 1));
  return (struct ubuf){.addr = (vaddr_t)p, .length = length, .kernel = true};
}

struct ubuf_optional ubuf_kernel_optional(void *p, u64 length) {
  if (!p) {
    return (struct ubuf_optional){.present = false};
  }
  return (struct ubuf_optional){.buf = ubuf_kernel(p, length), .present = true};
}

WARN_UNUSED err_t ubuf_slice(struct ubuf b, u64 offset, u64 length,
                             struct ubuf *out) {
  u64 end;
  if (__builtin_add_overflow(offset, length, &end) || end > b.length) {
    return ERROR_INVALID_ARGUMENT;
  }
  *out = b;
  out->addr = b.addr + offset;
  out->length = length;
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t ubuf_element(struct ubuf b, u64 index, u64 size,
                               struct ubuf *out) {
  u64 offset;
  if (__builtin_mul_overflow(index, size, &offset)) {
    return ERROR_INVALID_ARGUMENT;
  }
  return ubuf_slice(b, offset, size, out);
}

bool ubuf_optional_present(struct ubuf_optional o, struct ubuf *out) {
  if (o.present) {
    *out = o.buf;
  }
  return o.present;
}

WARN_UNUSED err_t ubuf_check_writable(struct ubuf b) {
  if (b.kernel || 0 == b.length) {
    return ERROR_SUCCESS;
  }
  return mmu_commit_user_range((const void *)b.addr, b.length);
}

static u64 page_chunk(vaddr_t user, u64 length) {
  u64 chunk = PAGE_SIZE - user % PAGE_SIZE;
  return chunk < length ? chunk : length;
}

static bool range_usable(const struct mmu_user_held *held, vaddr_t user,
                         u64 length, bool write) {
  vaddr_t end = user + length;
  for (vaddr_t page = user & ~((vaddr_t)PAGE_SIZE - 1); page < end;
       page += PAGE_SIZE) {
    if (!mmu_user_page_usable(held, (const void *)page, write)) {
      return false;
    }
  }
  return true;
}

// Never fills: an unbacked page is mapped, and reads as zeros.
WARN_UNUSED err_t copyin(void *dst, struct ubuf from, u64 length) {
  if (length > from.length) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (from.kernel) {
    memcpy(dst, (const void *)from.addr, length);
    return ERROR_SUCCESS;
  }
  if (0 == length) {
    return ERROR_SUCCESS;
  }
  struct mmu_directory *dir = mmu_get_active_directory();
  struct mmu_user_held held = mmu_user_read_lock(dir);
  bool usable = range_usable(&held, from.addr, length, false);
  if (usable) {
    memcpy(dst, (const void *)from.addr, length);
  }
  mmu_user_read_unlock(&held);
  return usable ? ERROR_SUCCESS : ERROR_INVALID_USER_MEMORY;
}

WARN_UNUSED err_t copyout(struct ubuf to, const void *src, u64 length) {
  if (length > to.length) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (to.kernel) {
    memcpy((void *)to.addr, src, length);
    return ERROR_SUCCESS;
  }
  if (0 == length) {
    return ERROR_SUCCESS;
  }
  vaddr_t user = to.addr;
  const u8 *kernel = src;
  struct mmu_directory *dir = mmu_get_active_directory();
  struct mmu_user_held held = mmu_user_read_lock(dir);
  if (range_usable(&held, user, length, true)) {
    memcpy((void *)user, kernel, length);
    mmu_user_read_unlock(&held);
    return ERROR_SUCCESS;
  }
  mmu_user_read_unlock(&held);
  // Backed unlocked: a fill takes mappings_lock, which a remover holds while
  // it waits for user_lock.
  TRY(mmu_commit_user_range((const void *)user, length));
  while (length > 0) {
    u64 chunk = page_chunk(user, length);
    held = mmu_user_read_lock(dir);
    bool usable = mmu_user_page_usable(&held, (const void *)user, true);
    if (usable) {
      memcpy((void *)user, kernel, chunk);
    }
    mmu_user_read_unlock(&held);
    if (!usable) {
      return ERROR_INVALID_USER_MEMORY;
    }
    user += chunk;
    kernel += chunk;
    length -= chunk;
  }
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t copyin_atomic_u32(struct ubuf from, u32 *out) {
  sa_assert_check(sizeof(u32) == from.length && 0 == from.addr % sizeof(u32));
  const u32 *word = (const u32 *)from.addr;
  if (from.kernel) {
    *out = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    return ERROR_SUCCESS;
  }
  struct mmu_directory *dir = mmu_get_active_directory();
  struct mmu_user_held held = mmu_user_read_lock(dir);
  bool usable = mmu_user_page_usable(&held, word, false);
  if (usable) {
    *out = __atomic_load_n(word, __ATOMIC_SEQ_CST);
  }
  mmu_user_read_unlock(&held);
  return usable ? ERROR_SUCCESS : ERROR_INVALID_USER_MEMORY;
}

WARN_UNUSED err_t copyin_optional(void *dst, struct ubuf_optional from,
                                  u64 length, bool *present) {
  *present = from.present;
  if (!from.present) {
    return ERROR_SUCCESS;
  }
  return copyin(dst, from.buf, length);
}

WARN_UNUSED err_t copyout_optional(struct ubuf_optional to, const void *src,
                                   u64 length) {
  if (!to.present) {
    return ERROR_SUCCESS;
  }
  return copyout(to.buf, src, length);
}

WARN_UNUSED err_t copyin_exact(void *dst, struct ubuf from, u64 length) {
  sa_assert_check(from.length == length);
  return copyin(dst, from, length);
}

WARN_UNUSED err_t copyout_exact(struct ubuf to, const void *src, u64 length) {
  sa_assert_check(to.length == length);
  return copyout(to, src, length);
}

WARN_UNUSED err_t copyout_optional_exact(struct ubuf_optional to,
                                         const void *src, u64 length) {
  sa_assert_check(!to.present || to.buf.length == length);
  return copyout_optional(to, src, length);
}
