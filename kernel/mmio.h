// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef MMIO_H
#define MMIO_H
#include <object.h>
#include <typedefs.h>

#define MMIO_CACHE_UNCACHED 0

// A physical range of device memory as an mmap-able object. Never usable
// RAM: the frame allocator owns that, and a second mapping would outlive
// the owner's free. Owns nothing, so closing it releases nothing.
WARN_UNUSED err_t mmio_object_create(paddr_t physical, u64 size, u32 cache,
                                     struct object *alloc, struct object **out);
// Called from object_mmap().
WARN_UNUSED err_t mmio_mmap(struct object *obj, void *addr, size_t length,
                            int prot, int flags, size_t offset,
                            size_t *out_mapped, void **out,
                            struct object *payer);

#endif // MMIO_H
