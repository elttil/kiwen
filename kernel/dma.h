// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef DMA_H
#define DMA_H
#include <object.h>
#include <typedefs.h>

// `from_reserve` lets the frames come out of a reserved allocator's
// promise rather than respecting the floor it holds up - which is what
// makes a driver's reserve cover its DMA ring, the thing reserves mostly
// exist for.
WARN_UNUSED struct object *dma_alloc(size_t size, struct object *alloc);

// Called from object.c's type-based dispatchers (object_mmap/
// object_release) - not meant to be called directly otherwise.
WARN_UNUSED err_t dma_mmap(struct object *obj, void *addr, size_t length,
                           int prot, int flags, size_t offset,
                           size_t *out_mapped, void **out);
void dma_close(struct object *obj);

#endif // DMA_H
