// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef DMA_H
#define DMA_H
#include <object.h>
#include <typedefs.h>

WARN_UNUSED struct object *dma_alloc(size_t size, struct object *alloc);

WARN_UNUSED err_t dma_mmap(struct object *obj, void *addr, size_t length,
                           int prot, int flags, size_t offset,
                           size_t *out_mapped, void **out,
                           struct object *payer);
void dma_close(struct object *obj);
void dma_map_close(struct object *obj);

#endif // DMA_H
