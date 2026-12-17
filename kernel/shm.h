// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SHM_H
#define SHM_H
#include <object.h>
#include <typedefs.h>

WARN_UNUSED err_t shm_object_create(u64 length, struct object *alloc,
                                    struct object **out);
// Backs every page of the range before mapping it, so a refusal is this
// call's error and never a fault in whoever touches the mapping.
WARN_UNUSED err_t shm_mmap(struct object *obj, void *addr, size_t length,
                           int prot, int flags, size_t offset,
                           size_t *out_mapped, void **out,
                           struct object *payer);
// Backs pages [first, first + count) and copies their frames to `out`.
WARN_UNUSED err_t shm_frames(struct object *obj, u64 first, u64 count,
                             paddr_t *out);
void shm_close(struct object *obj);

#endif // SHM_H
