// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/acpi.h>
#include <iommu.h>
#include <kmalloc.h>
#include <lock.h>
#include <log.h>
#include <mmu.h>
#include <multiboot2.h>
#include <object.h>
#include <panic.h>
#include <pci.h>
#include <sv.h>

#define REG_CAP 0x08
#define REG_ECAP 0x10
#define REG_GCMD 0x18
#define REG_GSTS 0x1C
#define REG_RTADDR 0x20
#define REG_CCMD 0x28
#define REG_FSTS 0x34
#define REG_FECTL 0x38
#define REG_PMEN 0x64

#define GCMD_TE (1u << 31)
#define GCMD_SRTP (1u << 30)
#define GCMD_WBF (1u << 27)
#define GCMD_QIE (1u << 26)
#define GCMD_IRE (1u << 25)
// GSTS bits a GCMD write has to repeat; SRTP, SFL, WBF and SIRTP are
// one-shot and must be written as 0 unless meant.
#define GCMD_PERSISTENT 0x96FFFFFFu

#define CCMD_ICC (1ull << 63)
#define CCMD_GLOBAL (1ull << 61)
#define IOTLB_IVT (1ull << 63)
#define IOTLB_GLOBAL (1ull << 60)
#define IOTLB_DOMAIN (2ull << 60)
#define IOTLB_DRAIN_READS (1ull << 49)
#define IOTLB_DRAIN_WRITES (1ull << 48)
#define IOTLB_GRANTED (3ull << 57)

#define FSTS_PFO (1u << 0)
#define FSTS_PPF (1u << 1)
#define FSTS_CLEAR 0x7Du
#define FECTL_IM (1u << 31)
#define PMEN_EPM (1u << 31)
#define PMEN_PRS (1u << 0)
#define FAULT_F (1u << 31)

#define CAP_ND(c) ((c) & 7)
#define CAP_RWBF(c) (((c) >> 4) & 1)
#define CAP_PLMR_PHMR(c) (((c) >> 5) & 3)
#define CAP_CM(c) (((c) >> 7) & 1)
#define CAP_SAGAW(c) (((c) >> 8) & 0x1F)
#define CAP_MGAW(c) ((((c) >> 16) & 0x3F) + 1)
#define CAP_FRO(c) ((u32)(((c) >> 24) & 0x3FF) * 16)
#define CAP_NFR(c) ((u32)(((c) >> 40) & 0xFF) + 1)
#define CAP_DWD(c) (((c) >> 54) & 1)
#define CAP_DRD(c) (((c) >> 55) & 1)
#define ECAP_C(e) ((e) & 1)
#define ECAP_IRO(e) ((u32)(((e) >> 8) & 0x3FF) * 16)

#define SAGAW_39 (1u << 1)
#define SAGAW_48 (1u << 2)

#define SL_READ (1ull << 0)
#define SL_WRITE (1ull << 1)
#define SL_ADDRESS 0x000FFFFFFFFFF000ull
// Translation type 00: untranslated requests only, so a device cannot
// bypass the tables with ATS.
#define CONTEXT_PRESENT 1ull

#define DMAR_DRHD 0
#define DMAR_RMRR 1
#define DRHD_INCLUDE_ALL 1
#define SCOPE_ENDPOINT 1
#define SCOPE_BRIDGE 2

#define CONFIG_CLASS_CODE 0x0B
#define CONFIG_SECONDARY_BUS 0x19
#define CONFIG_SUBORDINATE_BUS 0x1A
#define CLASS_DISPLAY 0x03

#define MAX_UNITS 4
#define MAX_SCOPES 16
#define MAX_RMRRS 8
#define MAX_RMRR_DEVICES 8
#define MAX_BOOT_DOMAINS 16
#define DOMAIN_IDS 256
#define SPIN_LIMIT 100000000ull

#define IOVA_BASE 0x100000ull
#define INTERRUPT_WINDOW 0xFEE00000ull
#define INTERRUPT_WINDOW_END 0xFEEFFFFFull

struct dmar {
  struct ACPISDTHeader h;
  u8 host_address_width;
  u8 flags;
  u8 reserved[10];
} __attribute__((packed));
_Static_assert(sizeof(struct dmar) == 48, "DMAR header");

struct dmar_entry {
  u16 type;
  u16 length;
} __attribute__((packed));
_Static_assert(sizeof(struct dmar_entry) == 4, "DMAR remapping structure");

struct dmar_drhd {
  struct dmar_entry e;
  u8 flags;
  u8 size;
  u16 segment;
  u64 base;
} __attribute__((packed));
_Static_assert(sizeof(struct dmar_drhd) == 16, "DMAR DRHD");

struct dmar_rmrr {
  struct dmar_entry e;
  u16 reserved;
  u16 segment;
  u64 base;
  u64 limit;
} __attribute__((packed));
_Static_assert(sizeof(struct dmar_rmrr) == 24, "DMAR RMRR");

struct dmar_scope {
  u8 type;
  u8 length;
  u16 reserved;
  u8 enumeration_id;
  u8 start_bus;
  u8 path[];
} __attribute__((packed));
_Static_assert(sizeof(struct dmar_scope) == 6, "DMAR device scope");

struct requester {
  u8 bus, devfn;
};

struct scope {
  u8 type;
  struct requester at;
  u8 secondary, subordinate;
};

struct table {
  u64 *entries;
  paddr_t physical;
  struct table **children; // NULL at the last level
};

struct unit {
  paddr_t base;
  u32 register_pages;
  volatile u8 *regs;
  u64 cap, ecap;
  bool include_all;
  bool ready;
  bool translating;
  u8 levels;
  u8 address_width; // the context entry's AW encoding
  u64 address_limit;
  u32 num_domain_ids;
  u64 domain_ids[DOMAIN_IDS / 64];
  struct table root;
  u64 *context[256];
  struct scope scopes[MAX_SCOPES];
  u8 num_scopes;
};

struct rmrr {
  u64 base, end; // end is exclusive
  struct requester devices[MAX_RMRR_DEVICES];
  u8 num_devices;
};

struct iommu_domain {
  struct unit *unit;
  u16 id;
  struct requester at;
  struct table top;
  u64 next_address;
};

struct boot_domain {
  struct requester at;
  struct iommu_domain *domain;
};

static struct unit units[MAX_UNITS];
static u8 num_units;
static struct rmrr rmrrs[MAX_RMRRS];
static u8 num_rmrrs;
static struct boot_domain boot_domains[MAX_BOOT_DOMAINS];
static u8 num_boot_domains;
// Every unit's registers and tables, and every domain's.
static lock_t iommu_lock;

static u32 read32(const struct unit *u, u32 offset) {
  return *(volatile u32 *)(u->regs + offset);
}

static u64 read64(const struct unit *u, u32 offset) {
  return *(volatile u64 *)(u->regs + offset);
}

static void write32(const struct unit *u, u32 offset, u32 value) {
  *(volatile u32 *)(u->regs + offset) = value;
}

static void write64(const struct unit *u, u32 offset, u64 value) {
  *(volatile u64 *)(u->regs + offset) = value;
}

static bool same(struct requester a, struct requester b) {
  return a.bus == b.bus && a.devfn == b.devfn;
}

// A unit that does not snoop its page walks reads the tables from memory.
static void publish(const struct unit *u, const void *p, size_t length) {
  if (!ECAP_C(u->ecap)) {
    for (vaddr_t a = (vaddr_t)p & ~(vaddr_t)63; a < (vaddr_t)p + length;
         a += 64) {
      __asm__ volatile("clflush (%0)" ::"r"(a) : "memory");
    }
  }
  __asm__ volatile("mfence" ::: "memory");
}

static bool wait_status(const struct unit *u, u32 bit, bool set) {
  for (u64 i = 0; i < SPIN_LIMIT; i++) {
    if (set == (0 != (read32(u, REG_GSTS) & bit))) {
      return true;
    }
    __asm__ volatile("pause");
  }
  return false;
}

static bool command(const struct unit *u, u32 bit, bool enable) {
  u32 status = read32(u, REG_GSTS) & GCMD_PERSISTENT;
  write32(u, REG_GCMD, enable ? status | bit : status & ~bit);
  return wait_status(u, bit, enable);
}

static void flush_write_buffer(const struct unit *u) {
  if (!CAP_RWBF(u->cap)) {
    return;
  }
  write32(u, REG_GCMD, (read32(u, REG_GSTS) & GCMD_PERSISTENT) | GCMD_WBF);
  if (!wait_status(u, GCMD_WBF, false)) {
    panic("IOMMU: write buffer flush at %lx never completed", u->base);
  }
}

static void invalidate_context(const struct unit *u) {
  write64(u, REG_CCMD, CCMD_ICC | CCMD_GLOBAL);
  for (u64 i = 0; read64(u, REG_CCMD) & CCMD_ICC; i++) {
    if (i >= SPIN_LIMIT) {
      panic("IOMMU: context invalidation at %lx never completed", u->base);
    }
    __asm__ volatile("pause");
  }
}

// `granularity` is IOTLB_GLOBAL, or IOTLB_DOMAIN with the domain id at 47:32.
static void invalidate_iotlb(const struct unit *u, u64 granularity) {
  u32 reg = ECAP_IRO(u->ecap) + 8;
  u64 cmd = IOTLB_IVT | granularity;
  if (CAP_DRD(u->cap)) {
    cmd |= IOTLB_DRAIN_READS;
  }
  if (CAP_DWD(u->cap)) {
    cmd |= IOTLB_DRAIN_WRITES;
  }
  write64(u, reg, cmd);
  u64 result;
  for (u64 i = 0; (result = read64(u, reg)) & IOTLB_IVT; i++) {
    if (i >= SPIN_LIMIT) {
      panic("IOMMU: IOTLB invalidation at %lx never completed", u->base);
    }
    __asm__ volatile("pause");
  }
  if (!(result & IOTLB_GRANTED)) {
    panic("IOMMU: IOTLB invalidation at %lx refused", u->base);
  }
}

static void invalidate_domain(const struct iommu_domain *d) {
  invalidate_iotlb(d->unit, IOTLB_DOMAIN | ((u64)d->id << 32));
}

static bool table_init(const struct unit *u, struct table *t, bool last,
                       struct object *alloc) {
  paddr_t physical;
  if (!mmu_dma_alloc(PAGE_SIZE, alloc, &physical)) {
    return false;
  }
  u64 *entries =
      mmu_map_frames(physical, PAGE_SIZE, MMU_FLAG_RW | MMU_FLAG_PRESENT);
  if (!entries) {
    mmu_dma_free(physical, PAGE_SIZE);
    return false;
  }
  struct table **children = NULL;
  if (!last) {
    children = kcalloc_from(alloc, 512, sizeof(*children));
    if (!children) {
      mmu_unmap_frames(entries, PAGE_SIZE, false);
      mmu_dma_free(physical, PAGE_SIZE);
      return false;
    }
  }
  publish(u, entries, PAGE_SIZE);
  t->entries = entries;
  t->physical = physical;
  t->children = children;
  return true;
}

static void table_free(struct table *t) {
  if (t->children) {
    for (int i = 0; i < 512; i++) {
      if (t->children[i]) {
        table_free(t->children[i]);
        kfree(t->children[i]);
      }
    }
    kfree(t->children);
  }
  mmu_unmap_frames(t->entries, PAGE_SIZE, false);
  mmu_dma_free(t->physical, PAGE_SIZE);
}

static u32 table_index(u64 address, u8 level) {
  return (u32)(address >> (12 + 9 * (level - 1))) & 0x1FF;
}

// The last-level table covering `address`, false if it is absent.
static bool leaf_find(struct iommu_domain *d, u64 address, struct table **out) {
  struct table *t = &d->top;
  for (u8 level = d->unit->levels; level > 1; level--) {
    t = t->children[table_index(address, level)];
    if (!t) {
      return false;
    }
  }
  *out = t;
  return true;
}

// The last-level table covering `address`, created if it is absent.
static bool leaf_ensure(struct iommu_domain *d, u64 address,
                        struct object *alloc, struct table **out) {
  const struct unit *u = d->unit;
  struct table *t = &d->top;
  for (u8 level = u->levels; level > 1; level--) {
    u32 i = table_index(address, level);
    if (!t->children[i]) {
      struct table *child = kcalloc_from(alloc, 1, sizeof(*child));
      if (!child) {
        return false;
      }
      if (!table_init(u, child, 2 == level, alloc)) {
        kfree(child);
        return false;
      }
      t->children[i] = child;
      t->entries[i] = child->physical | SL_READ | SL_WRITE;
      publish(u, &t->entries[i], sizeof(u64));
    }
    t = t->children[i];
  }
  *out = t;
  return true;
}

static void clear_range(struct iommu_domain *d, u64 address, u64 size) {
  for (u64 offset = 0; offset < size; offset += PAGE_SIZE) {
    struct table *t;
    if (leaf_find(d, address + offset, &t)) {
      u32 i = table_index(address + offset, 1);
      t->entries[i] = 0;
      publish(d->unit, &t->entries[i], sizeof(u64));
    }
  }
}

static bool map_range(struct iommu_domain *d, u64 address, paddr_t physical,
                      u64 size, struct object *alloc) {
  for (u64 offset = 0; offset < size; offset += PAGE_SIZE) {
    struct table *t;
    if (!leaf_ensure(d, address + offset, alloc, &t)) {
      clear_range(d, address, offset);
      return false;
    }
    u32 i = table_index(address + offset, 1);
    t->entries[i] = ((physical + offset) & SL_ADDRESS) | SL_READ | SL_WRITE;
    publish(d->unit, &t->entries[i], sizeof(u64));
  }
  return true;
}

static bool take_domain_id(struct unit *u, u16 *out) {
  // Id 0 is what a unit in caching mode tags not-present entries with.
  for (u32 id = 1; id < u->num_domain_ids; id++) {
    if (!(u->domain_ids[id / 64] & (1ull << (id % 64)))) {
      u->domain_ids[id / 64] |= 1ull << (id % 64);
      *out = (u16)id;
      return true;
    }
  }
  return false;
}

static void release_domain_id(struct unit *u, u16 id) {
  u->domain_ids[id / 64] &= ~(1ull << (id % 64));
}

static bool rmrr_names(const struct rmrr *r, struct requester at) {
  for (u8 i = 0; i < r->num_devices; i++) {
    if (same(r->devices[i], at)) {
      return true;
    }
  }
  return false;
}

static void domain_free(struct iommu_domain *d) {
  table_free(&d->top);
  release_domain_id(d->unit, d->id);
  kfree(d);
}

static struct iommu_domain *domain_create(struct unit *u, struct requester at,
                                          struct object *alloc) {
  struct iommu_domain *d = kcalloc_from(alloc, 1, sizeof(*d));
  if (!d) {
    return NULL;
  }
  if (!take_domain_id(u, &d->id)) {
    kfree(d);
    return NULL;
  }
  d->unit = u;
  d->at = at;
  d->next_address = IOVA_BASE;
  if (!table_init(u, &d->top, false, alloc)) {
    release_domain_id(u, d->id);
    kfree(d);
    return NULL;
  }
  for (u8 i = 0; i < num_rmrrs; i++) {
    const struct rmrr *r = &rmrrs[i];
    if (!rmrr_names(r, at)) {
      continue;
    }
    if (!map_range(d, r->base, r->base, r->end - r->base, alloc)) {
      domain_free(d);
      return NULL;
    }
  }
  return d;
}

// For a requester context_entry_ensure() has already succeeded for.
static u64 *context_entry_existing(struct unit *u, struct requester at) {
  sa_assert_check(u->context[at.bus]);
  return &u->context[at.bus][at.devfn * 2];
}

static bool context_entry_ensure(struct unit *u, struct requester at,
                                 u64 **out) {
  if (!u->context[at.bus]) {
    struct table t;
    if (!table_init(u, &t, true, &kernel_allocator)) {
      return false;
    }
    u->context[at.bus] = t.entries;
    u->root.entries[at.bus * 2 + 1] = 0;
    u->root.entries[at.bus * 2] = t.physical | CONTEXT_PRESENT;
    publish(u, &u->root.entries[at.bus * 2], 16);
  }
  *out = &u->context[at.bus][at.devfn * 2];
  return true;
}

// NULL blocks the requester. A present entry goes through not-present,
// since the unit may cache it.
static void context_set(struct unit *u, u64 *entry, struct iommu_domain *d) {
  if (entry[0] & CONTEXT_PRESENT) {
    entry[0] = 0;
    publish(u, entry, 16);
    flush_write_buffer(u);
    invalidate_context(u);
    invalidate_iotlb(u, IOTLB_GLOBAL);
  }
  if (!d) {
    return;
  }
  entry[1] = u->address_width | ((u64)d->id << 8);
  __asm__ volatile("" ::: "memory");
  entry[0] = d->top.physical | CONTEXT_PRESENT;
  publish(u, entry, 16);
  flush_write_buffer(u);
  invalidate_context(u);
  invalidate_iotlb(u, IOTLB_GLOBAL);
}

static struct iommu_domain *boot_domain(struct requester at) {
  for (u8 i = 0; i < num_boot_domains; i++) {
    if (same(boot_domains[i].at, at)) {
      return boot_domains[i].domain;
    }
  }
  return NULL;
}

static bool scope_covers(const struct scope *s, struct requester at) {
  if (same(s->at, at)) {
    return true;
  }
  return SCOPE_BRIDGE == s->type && at.bus >= s->secondary &&
         at.bus <= s->subordinate && 0 != s->secondary;
}

static struct unit *unit_for(struct requester at) {
  for (u8 i = 0; i < num_units; i++) {
    if (units[i].include_all) {
      continue;
    }
    for (u8 j = 0; j < units[i].num_scopes; j++) {
      if (scope_covers(&units[i].scopes[j], at)) {
        return &units[i];
      }
    }
  }
  for (u8 i = 0; i < num_units; i++) {
    if (units[i].include_all) {
      return &units[i];
    }
  }
  return NULL;
}

static struct requester requester(u8 bus, u8 devfn) {
  return (struct requester){bus, devfn};
}

static u8 slot_of(u8 devfn) {
  return devfn >> 3;
}

static u8 func_of(u8 devfn) {
  return devfn & 7;
}

static u32 config_read(struct requester at, u16 offset) {
  return pci_config_read_at(at.bus, slot_of(at.devfn), func_of(at.devfn),
                            offset, 1);
}

// Walks the path through the bridges as they are programmed now.
static void resolve_scope(const struct dmar_scope *s, struct scope *out) {
  if (s->length < sizeof(*s) + 2) {
    panic("IOMMU: DMAR device scope of type %u has no path (length %u)",
          s->type, s->length);
  }
  u32 hops = (s->length - (u32)sizeof(*s)) / 2;
  struct requester at = {.bus = s->start_bus};
  for (u32 i = 0; i < hops; i++) {
    if (i > 0) {
      at.bus = (u8)config_read(at, CONFIG_SECONDARY_BUS);
    }
    at.devfn = (u8)((s->path[2 * i] << 3) | (s->path[2 * i + 1] & 7));
  }
  out->type = s->type;
  out->at = at;
  out->secondary = 0;
  out->subordinate = 0;
  if (SCOPE_BRIDGE == s->type) {
    out->secondary = (u8)config_read(at, CONFIG_SECONDARY_BUS);
    out->subordinate = (u8)config_read(at, CONFIG_SUBORDINATE_BUS);
  }
}

// The next endpoint or bridge scope in [*p, end), advancing *p past it.
static bool next_scope(const u8 **p, const u8 *end, struct scope *out) {
  while (*p + sizeof(struct dmar_scope) <= end) {
    const struct dmar_scope *s = (const struct dmar_scope *)*p;
    if (s->length < sizeof(*s) || *p + s->length > end) {
      panic("IOMMU: DMAR device scope of type %u has length %u, %lu bytes "
            "left",
            s->type, s->length, (u64)(end - *p));
    }
    *p += s->length;
    if (SCOPE_ENDPOINT != s->type && SCOPE_BRIDGE != s->type) {
      continue;
    }
    resolve_scope(s, out);
    return true;
  }
  return false;
}

static void parse_drhd(const struct dmar_drhd *e) {
  if (e->e.length < sizeof(*e)) {
    panic("IOMMU: DMAR DRHD of length %u", e->e.length);
  }
  if (0 != e->segment) {
    return;
  }
  if (num_units >= MAX_UNITS) {
    panic("IOMMU: more than %d remapping units", MAX_UNITS);
  }
  struct unit *u = &units[num_units++];
  u->base = e->base;
  u->register_pages = 1u << (e->size & 0xF);
  u->include_all = e->flags & DRHD_INCLUDE_ALL;
  const u8 *p = (const u8 *)(e + 1);
  struct scope scope;
  while (next_scope(&p, (const u8 *)e + e->e.length, &scope)) {
    if (u->num_scopes >= MAX_SCOPES) {
      panic("IOMMU: unit at %lx has more than %d device scopes", u->base,
            MAX_SCOPES);
    }
    u->scopes[u->num_scopes++] = scope;
  }
  klog(LOG_NOTE, "IOMMU: unit at %lx%s, %d scopes", u->base,
       u->include_all ? ", include-all" : "", (int)u->num_scopes);
}

static void parse_rmrr(const struct dmar_rmrr *e) {
  if (e->e.length < sizeof(*e)) {
    panic("IOMMU: DMAR RMRR of length %u", e->e.length);
  }
  if (0 != e->segment) {
    return;
  }
  if (num_rmrrs >= MAX_RMRRS) {
    panic("IOMMU: more than %d RMRRs", MAX_RMRRS);
  }
  if (0 != e->base % PAGE_SIZE || 0 != (e->limit + 1) % PAGE_SIZE ||
      e->limit < e->base) {
    panic("IOMMU: RMRR %lx-%lx is not a page-aligned range", e->base, e->limit);
  }
  struct rmrr *r = &rmrrs[num_rmrrs++];
  r->base = e->base;
  r->end = e->limit + 1;
  const u8 *p = (const u8 *)(e + 1);
  struct scope scope;
  while (next_scope(&p, (const u8 *)e + e->e.length, &scope)) {
    if (SCOPE_ENDPOINT != scope.type) {
      continue;
    }
    if (r->num_devices >= MAX_RMRR_DEVICES) {
      panic("IOMMU: RMRR %lx-%lx names more than %d devices", r->base,
            r->end - 1, MAX_RMRR_DEVICES);
    }
    r->devices[r->num_devices++] = scope.at;
  }
  for (u8 i = 0; i < r->num_devices; i++) {
    klog(LOG_NOTE, "IOMMU: RMRR %lx-%lx for %x:%x.%x", r->base, r->end - 1,
         (u32)r->devices[i].bus, (u32)slot_of(r->devices[i].devfn),
         (u32)func_of(r->devices[i].devfn));
  }
}

static void parse_dmar(const struct dmar *dmar) {
  const u8 *end = (const u8 *)dmar + dmar->h.length;
  for (const u8 *p = (const u8 *)(dmar + 1);
       p + sizeof(struct dmar_entry) <= end;) {
    const struct dmar_entry *e = (const struct dmar_entry *)p;
    if (e->length < sizeof(*e) || p + e->length > end) {
      panic("IOMMU: DMAR structure of type %u has length %u, %lu bytes left",
            e->type, e->length, (u64)(end - p));
    }
    if (DMAR_DRHD == e->type) {
      parse_drhd((const struct dmar_drhd *)e);
    } else if (DMAR_RMRR == e->type) {
      parse_rmrr((const struct dmar_rmrr *)e);
    }
    p += e->length;
  }
}

// A unit whose scope is display devices only is the integrated GPU's.
static bool is_graphics_unit(const struct unit *u) {
  if (u->include_all || 0 == u->num_scopes) {
    return false;
  }
  for (u8 i = 0; i < u->num_scopes; i++) {
    if (SCOPE_ENDPOINT != u->scopes[i].type) {
      return false;
    }
    if (CLASS_DISPLAY != config_read(u->scopes[i].at, CONFIG_CLASS_CODE)) {
      return false;
    }
  }
  return true;
}

static bool map_registers(struct unit *u) {
  u->regs = mmu_map_frames(u->base, PAGE_SIZE,
                           MMU_FLAG_PCD | MMU_FLAG_RW | MMU_FLAG_PRESENT);
  if (!u->regs) {
    return false;
  }
  u->cap = read64(u, REG_CAP);
  u->ecap = read64(u, REG_ECAP);
  u32 needed = ECAP_IRO(u->ecap) + 16;
  u32 faults = CAP_FRO(u->cap) + CAP_NFR(u->cap) * 16;
  needed = needed > faults ? needed : faults;
  u32 pages = (needed + PAGE_SIZE - 1) / PAGE_SIZE;
  pages = pages > u->register_pages ? pages : u->register_pages;
  if (pages > 1) {
    mmu_unmap_frames((void *)(vaddr_t)u->regs, PAGE_SIZE, false);
    u->regs = mmu_map_frames(u->base, pages * PAGE_SIZE,
                             MMU_FLAG_PCD | MMU_FLAG_RW | MMU_FLAG_PRESENT);
  }
  return NULL != u->regs;
}

// Everything but setting TE.
static bool unit_prepare(struct unit *u) {
  if (!map_registers(u)) {
    klog(LOG_WARN, "IOMMU: cannot map registers at %lx", u->base);
    return false;
  }
  u32 sagaw = CAP_SAGAW(u->cap);
  u32 width;
  if (sagaw & SAGAW_39) {
    u->levels = 3;
    u->address_width = 1;
    width = 39;
  } else if (sagaw & SAGAW_48) {
    u->levels = 4;
    u->address_width = 2;
    width = 48;
  } else {
    klog(LOG_WARN, "IOMMU: unit at %lx has no usable page-table depth (%x)",
         u->base, sagaw);
    return false;
  }
  if (CAP_MGAW(u->cap) < width) {
    width = CAP_MGAW(u->cap);
  }
  u->address_limit = (1ull << width) - 1;
  u32 ids = 1u << (4 + 2 * CAP_ND(u->cap));
  u->num_domain_ids = ids < DOMAIN_IDS ? ids : DOMAIN_IDS;

  if (!table_init(u, &u->root, true, &kernel_allocator)) {
    return false;
  }
  u32 status = read32(u, REG_GSTS);
  if (status & GCMD_IRE) {
    klog(LOG_WARN, "IOMMU: unit at %lx has interrupt remapping on", u->base);
  }
  if (status & GCMD_TE) {
    if (!command(u, GCMD_TE, false)) {
      return false;
    }
  }
  // Register-based invalidation is refused while the queue is enabled.
  if (status & GCMD_QIE) {
    if (!command(u, GCMD_QIE, false)) {
      return false;
    }
  }
  if (CAP_PLMR_PHMR(u->cap)) {
    if (read32(u, REG_PMEN) & PMEN_EPM) {
      write32(u, REG_PMEN, 0);
      for (u64 i = 0; read32(u, REG_PMEN) & PMEN_PRS; i++) {
        if (i >= SPIN_LIMIT) {
          return false;
        }
      }
    }
  }
  write32(u, REG_FECTL, FECTL_IM);
  write64(u, REG_RTADDR, u->root.physical);
  if (!command(u, GCMD_SRTP, true)) {
    klog(LOG_WARN, "IOMMU: unit at %lx did not take its root table", u->base);
    return false;
  }
  flush_write_buffer(u);
  invalidate_context(u);
  invalidate_iotlb(u, IOTLB_GLOBAL);
  klog(LOG_NOTE,
       "IOMMU: unit at %lx: %d-level, %d domains, %s, cap %lx ecap %lx",
       u->base, (int)u->levels, (int)u->num_domain_ids,
       ECAP_C(u->ecap) ? "coherent" : "not coherent", u->cap, u->ecap);
  return true;
}

static bool cmdline_has(struct multiboot_tag *tags, const char *word) {
  for (struct multiboot_tag *tag = tags; tag->type != MULTIBOOT_TAG_TYPE_END;
       tag = (struct multiboot_tag *)((multiboot_uint8_t *)tag +
                                      ((tag->size + 7) & ~7u))) {
    if (MULTIBOOT_TAG_TYPE_CMDLINE != tag->type) {
      continue;
    }
    struct sv rest = C_TO_SV(((struct multiboot_tag_string *)tag)->string);
    while (!sv_isempty(rest)) {
      if (sv_eq(sv_split_delim(rest, &rest, ' '), C_TO_SV(word))) {
        return true;
      }
    }
  }
  return false;
}

static void create_boot_domains(void) {
  for (u8 i = 0; i < num_rmrrs; i++) {
    for (u8 j = 0; j < rmrrs[i].num_devices; j++) {
      struct requester at = rmrrs[i].devices[j];
      struct unit *u = unit_for(at);
      if (!u || !u->ready) {
        continue;
      }
      if (boot_domain(at)) {
        continue;
      }
      if (num_boot_domains >= MAX_BOOT_DOMAINS) {
        panic("IOMMU: more than %d devices with RMRRs", MAX_BOOT_DOMAINS);
      }
      struct iommu_domain *d = domain_create(u, at, &kernel_allocator);
      if (!d) {
        panic("IOMMU: no memory for the RMRR domain of %x:%x.%x", (u32)at.bus,
              (u32)slot_of(at.devfn), (u32)func_of(at.devfn));
      }
      u64 *entry;
      if (!context_entry_ensure(u, at, &entry)) {
        panic("IOMMU: no memory for the RMRR context of %x:%x.%x", (u32)at.bus,
              (u32)slot_of(at.devfn), (u32)func_of(at.devfn));
      }
      context_set(u, entry, d);
      boot_domains[num_boot_domains++] = (struct boot_domain){at, d};
    }
  }
}

void iommu_init(struct multiboot_tag *tags) {
  if (cmdline_has(tags, "iommu=off")) {
    klog(LOG_NOTE, "IOMMU: off by request, device addresses are physical");
    return;
  }
  struct dmar *dmar;
  if (!acpi_find_table(tags, "DMAR", (void **)&dmar)) {
    klog(LOG_NOTE, "IOMMU: no DMAR table, device addresses are physical");
    return;
  }
  parse_dmar(dmar);
  acpi_unmap_table(dmar);
  bool graphics = cmdline_has(tags, "iommu=igfx");
  for (u8 i = 0; i < num_units; i++) {
    struct unit *u = &units[i];
    if (is_graphics_unit(u)) {
      if (!graphics) {
        klog(LOG_NOTE, "IOMMU: graphics unit at %lx left off", u->base);
        continue;
      }
    }
    u->ready = unit_prepare(u);
  }
  create_boot_domains();
  for (u8 i = 0; i < num_units; i++) {
    struct unit *u = &units[i];
    if (!u->ready) {
      continue;
    }
    if (!command(u, GCMD_TE, true)) {
      panic("IOMMU: unit at %lx did not enable translation", u->base);
    }
    u->translating = true;
    klog(LOG_SUCCESS, "IOMMU: unit at %lx translating", u->base);
  }
}

bool iommu_translates(u8 bus, u8 devfn) {
  struct unit *u = unit_for(requester(bus, devfn));
  return u && u->translating;
}

WARN_UNUSED err_t iommu_attach(u8 bus, u8 devfn, struct object *alloc,
                               struct iommu_domain **out) {
  struct requester at = requester(bus, devfn);
  struct unit *u = unit_for(at);
  sa_assert_check(u && u->translating);
  lock_acquire(&iommu_lock);
  struct iommu_domain *d = domain_create(u, at, alloc);
  if (!d) {
    lock_release(&iommu_lock);
    return ERROR_NO_MEMORY;
  }
  u64 *entry;
  if (!context_entry_ensure(u, at, &entry)) {
    domain_free(d);
    lock_release(&iommu_lock);
    return ERROR_NO_MEMORY;
  }
  context_set(u, entry, d);
  lock_release(&iommu_lock);
  *out = d;
  return ERROR_SUCCESS;
}

void iommu_detach(struct iommu_domain *d) {
  lock_acquire(&iommu_lock);
  struct unit *u = d->unit;
  context_set(u, context_entry_existing(u, d->at), boot_domain(d->at));
  domain_free(d);
  lock_release(&iommu_lock);
}

// Whether [start, last] overlaps a reserved range; *out is the first address
// past it.
static bool reserved_after(const struct iommu_domain *d, u64 start, u64 last,
                           u64 *out) {
  if (start <= INTERRUPT_WINDOW_END && INTERRUPT_WINDOW <= last) {
    *out = INTERRUPT_WINDOW_END + 1;
    return true;
  }
  for (u8 i = 0; i < num_rmrrs; i++) {
    if (!rmrr_names(&rmrrs[i], d->at)) {
      continue;
    }
    if (start < rmrrs[i].end && rmrrs[i].base <= last) {
      *out = rmrrs[i].end;
      return true;
    }
  }
  return false;
}

// Where `size` bytes fit below `limit` in the domain. Under iommu_lock.
static bool address_for(const struct iommu_domain *d, u64 size, u64 limit,
                        u64 *out) {
  u64 highest = limit < d->unit->address_limit ? limit : d->unit->address_limit;
  u64 start = d->next_address;
  for (;;) {
    if (size - 1 > highest || start > highest - (size - 1)) {
      return false;
    }
    u64 after;
    if (!reserved_after(d, start, start + size - 1, &after)) {
      break;
    }
    start = after;
  }
  *out = start;
  return true;
}

// The mapping at [start, start + size) is in place. Under iommu_lock.
static void mapped(struct iommu_domain *d, u64 start, u64 size) {
  const struct unit *u = d->unit;
  // The page after each buffer stays unmapped, so an overrun faults.
  d->next_address = start + size + PAGE_SIZE;
  flush_write_buffer(u);
  if (CAP_CM(u->cap)) {
    invalidate_domain(d);
  }
}

WARN_UNUSED err_t iommu_map(struct iommu_domain *d, paddr_t physical, u64 size,
                            u64 limit, struct object *alloc, u64 *out_address) {
  if (0 == size || 0 != size % PAGE_SIZE) {
    return ERROR_INVALID_ARGUMENT;
  }
  lock_acquire(&iommu_lock);
  u64 start;
  if (!address_for(d, size, limit, &start)) {
    lock_release(&iommu_lock);
    return ERROR_NO_MEMORY;
  }
  if (!map_range(d, start, physical, size, alloc)) {
    // The entries map_range() cleared were present for a while, and the
    // unit may have cached them; the caller frees the frames next.
    flush_write_buffer(d->unit);
    invalidate_domain(d);
    lock_release(&iommu_lock);
    return ERROR_NO_MEMORY;
  }
  mapped(d, start, size);
  lock_release(&iommu_lock);
  *out_address = start;
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t iommu_map_frames(struct iommu_domain *d,
                                   const paddr_t *frames, u64 count, u64 limit,
                                   struct object *alloc, u64 *out_address) {
  u64 size;
  if (0 == count || __builtin_mul_overflow(count, (u64)PAGE_SIZE, &size)) {
    return ERROR_INVALID_ARGUMENT;
  }
  lock_acquire(&iommu_lock);
  u64 start;
  if (!address_for(d, size, limit, &start)) {
    lock_release(&iommu_lock);
    return ERROR_NO_MEMORY;
  }
  for (u64 i = 0; i < count; i++) {
    if (!map_range(d, start + i * PAGE_SIZE, frames[i], PAGE_SIZE, alloc)) {
      // As in iommu_map(): what was mapped so far may be cached.
      clear_range(d, start, i * PAGE_SIZE);
      flush_write_buffer(d->unit);
      invalidate_domain(d);
      lock_release(&iommu_lock);
      return ERROR_NO_MEMORY;
    }
  }
  mapped(d, start, size);
  lock_release(&iommu_lock);
  *out_address = start;
  return ERROR_SUCCESS;
}

void iommu_unmap(struct iommu_domain *d, u64 address, u64 size) {
  lock_acquire(&iommu_lock);
  clear_range(d, address, size);
  flush_write_buffer(d->unit);
  invalidate_domain(d);
  lock_release(&iommu_lock);
}

static void poll_unit(const struct unit *u) {
  u32 status = read32(u, REG_FSTS);
  if (!(status & (FSTS_PPF | FSTS_PFO))) {
    return;
  }
  u32 count = CAP_NFR(u->cap);
  u32 first = (status >> 8) & 0xFF;
  for (u32 n = 0; n < count; n++) {
    u32 record = CAP_FRO(u->cap) + ((first + n) % count) * 16;
    u64 high = read64(u, record + 8);
    if (!(high & (1ull << 63))) {
      break;
    }
    u64 address = read64(u, record) & ~(u64)0xFFF;
    u16 source = (u16)high;
    klog(LOG_WARN, "IOMMU: %x:%x.%x DMA %s at %lx refused, reason %x",
         (u32)(source >> 8), (u32)slot_of((u8)source), (u32)func_of((u8)source),
         (high >> 62) & 1 ? "read" : "write", address,
         (u32)(high >> 32) & 0xFF);
    write32(u, record + 12, FAULT_F);
  }
  if (status & FSTS_PFO) {
    klog(LOG_WARN, "IOMMU: fault records overflowed at %lx", u->base);
  }
  write32(u, REG_FSTS, FSTS_CLEAR);
}

void iommu_poll_faults(void) {
  lock_acquire(&iommu_lock);
  for (u8 i = 0; i < num_units; i++) {
    if (units[i].translating) {
      poll_unit(&units[i]);
    }
  }
  lock_release(&iommu_lock);
}
