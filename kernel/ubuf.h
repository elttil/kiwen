// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef UBUF_H
#define UBUF_H
#include <error.h>
#include <stdbool.h>
#include <typedefs.h>

// Memory that belongs to whoever made the call: user memory of the calling
// process, or a kernel buffer when the kernel makes the same call itself.
// Only the copy routines read `kernel` or dereference `addr`.
struct ubuf {
  vaddr_t addr;
  u64 length;
  bool kernel;
};

// A buffer the caller is allowed to leave out.
struct ubuf_optional {
  struct ubuf buf;
  bool present;
};

// Refuses a range that wraps or leaves the user half, and NULL unless
// `length` is 0.
WARN_UNUSED err_t ubuf_user(u64 addr, u64 length, struct ubuf *out);
WARN_UNUSED err_t ubuf_user_array(u64 addr, u64 count, u64 size,
                                  struct ubuf *out);
// NULL is absent; anything else is checked as by ubuf_user().
WARN_UNUSED err_t ubuf_user_optional(u64 addr, u64 length,
                                     struct ubuf_optional *out);
struct ubuf ubuf_kernel(void *p, u64 length);
// NULL is absent.
struct ubuf_optional ubuf_kernel_optional(void *p, u64 length);

WARN_UNUSED err_t ubuf_slice(struct ubuf b, u64 offset, u64 length,
                             struct ubuf *out);
// The element `index` of an array of `size`-byte elements.
WARN_UNUSED err_t ubuf_element(struct ubuf b, u64 index, u64 size,
                               struct ubuf *out);
bool ubuf_optional_present(struct ubuf_optional o, struct ubuf *out);

// Backs every page for writing now, so a call that writes `b` only after it
// has side effects can refuse bad memory before them.
WARN_UNUSED err_t ubuf_check_writable(struct ubuf b);

// The first `length` bytes. ERROR_INVALID_USER_MEMORY if user memory is not
// mapped, or stops being mapped part way.
WARN_UNUSED err_t copyin(void *dst, struct ubuf from, u64 length);
WARN_UNUSED err_t copyout(struct ubuf to, const void *src, u64 length);
// An absent buffer is skipped: copyin_optional() reports it in *present.
WARN_UNUSED err_t copyin_optional(void *dst, struct ubuf_optional from,
                                  u64 length, bool *present);
WARN_UNUSED err_t copyout_optional(struct ubuf_optional to, const void *src,
                                   u64 length);

// One aligned u32, read with a single load: a word another thread may be
// storing to concurrently is never seen torn.
WARN_UNUSED err_t copyin_atomic_u32(struct ubuf from, u32 *out);

// The buffer is exactly one `value`; anything else is a kernel bug.
WARN_UNUSED err_t copyin_exact(void *dst, struct ubuf from, u64 length);
WARN_UNUSED err_t copyout_exact(struct ubuf to, const void *src, u64 length);
WARN_UNUSED err_t copyout_optional_exact(struct ubuf_optional to,
                                         const void *src, u64 length);

#define UBUF_GET(from, var) copyin_exact(&(var), (from), sizeof(var))
#define UBUF_PUT(to, value) copyout_exact((to), &(value), sizeof(value))
#define UBUF_PUT_OPTIONAL(to, value)                                           \
  copyout_optional_exact((to), &(value), sizeof(value))
#endif // UBUF_H
