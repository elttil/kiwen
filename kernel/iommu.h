// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef IOMMU_H
#define IOMMU_H
#include <error.h>
#include <stdbool.h>
#include <typedefs.h>

struct iommu_domain;
struct multiboot_tag;
struct object;

// After pci_scan(), before anything opens a function. Every requester on a
// translating unit is blocked from here on, except for its RMRR ranges.
void iommu_init(struct multiboot_tag *tags);
bool iommu_translates(u8 bus, u8 devfn);
// A domain holding only the requester's RMRR ranges, which its context
// entry now points at. NULL in *out when its unit does not translate.
WARN_UNUSED err_t iommu_attach(u8 bus, u8 devfn, struct object *alloc,
                               struct iommu_domain **out);
// Puts the requester back to what iommu_init() left it as. Nothing may be
// mapped in the domain but its RMRR ranges.
void iommu_detach(struct iommu_domain *domain);
// `size` is page-aligned. Page tables are charged to `alloc`.
WARN_UNUSED err_t iommu_map(struct iommu_domain *domain, paddr_t physical,
                            u64 size, u64 limit, struct object *alloc,
                            u64 *out_address);
// Returns once the IOTLB invalidation has completed.
void iommu_unmap(struct iommu_domain *domain, u64 address, u64 size);
void iommu_poll_faults(void);

#endif // IOMMU_H
