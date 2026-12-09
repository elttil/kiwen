// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#ifndef SYS_SHM_H
#define SYS_SHM_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <typedefs.h>

// Memory shared by mapping it. Creating one backs nothing; mapping a range
// backs every page of it, charged to the allocator named here, or fails.
// Memory a device reaches comes from sa_pci_dma_alloc() in sys/pci.h.
err_t sa_shm_create(u64 length, int *out_od);
err_t sa_shm_create_from(int allocator, u64 length, int *out_od);

#ifdef __cplusplus
}
#endif
#endif // SYS_SHM_H
