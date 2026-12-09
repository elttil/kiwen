// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/hpet.h>
#include <arch/amd64/msr.h>
#include <kprintf.h>
#include <sb.h>
#include <stdbool.h>
#include <timer.h>

u64 tsc_mhz;
u64 tsc_start;

__extension__ typedef unsigned __int128 u128;

#define TSC_TO_NS_SHIFT 32
static u64 tsc_to_ns_mult;

static bool tsc_is_invariant(void) {
  struct cpuid_values v;
  cpuid(0x80000000, &v);
  if (v.eax < 0x80000007) {
    return false;
  }
  cpuid(0x80000007, &v);
  return v.edx & (1 << 8);
}

void timer_mark_boot(void) {
  tsc_start = rdtsc();
}

bool timer_hypervisor_khz(u32 *out_tsc_khz, u32 *out_apic_bus_khz) {
  struct cpuid_values v;
  cpuid(1, &v);
  if (!(v.ecx & (1u << 31))) {
    return false;
  }
  cpuid(0x40000000, &v);
  // Leaf 0x40000010 is VMware's timing leaf, which KVM also provides.
  bool kvm = 0x4b4d564b == v.ebx && 0x564b4d56 == v.ecx && 0x4d == v.edx;
  bool vmware =
      0x61774d56 == v.ebx && 0x4d566572 == v.ecx && 0x65726177 == v.edx;
  if (!(kvm || vmware) || v.eax < 0x40000010) {
    return false;
  }
  cpuid(0x40000010, &v);
  if (0 == v.eax || 0 == v.ebx) {
    return false;
  }
  *out_tsc_khz = v.eax;
  *out_apic_bus_khz = v.ebx;
  return true;
}

void timer_init(struct multiboot_tag *tags) {
  u32 tsc_khz, apic_bus_khz;
  if (timer_hypervisor_khz(&tsc_khz, &apic_bus_khz)) {
    tsc_mhz = (tsc_khz + 500) / 1000;
  } else {
    tsc_mhz = hpet_get_tsc_mhz(tags);
  }
  if (0 == tsc_mhz) {
    kprintf("HPET Failed\n");
    tsc_mhz = tsc_ticks_per_10ms() / 10000;
  }
  tsc_to_ns_mult = (1000ULL << TSC_TO_NS_SHIFT) / tsc_mhz;
  if (!tsc_is_invariant()) {
    kprintf("TSC is not invariant: rdtsc may disagree across cores and "
            "drift across halts\n");
  }
}

static inline u64 ticks_to_ns(u64 t) {
  return (u64)(((u128)t * tsc_to_ns_mult) >> TSC_TO_NS_SHIFT);
}

u64 timer_get_ns(void) {
  u64 ticks = rdtsc() - tsc_start;
  return ticks_to_ns(ticks);
}

#define ADJTIME_SLEW_NS 20000000000ULL
#define ADJTIME_MAX_PPM 100000

static lock_t adjtime_lock;
static bool has_adjusted = false;
static u64 adjusted_ticks_start;
static u64 adjusted_ticks_end;
static u64 adjusted_tsc_to_ns_mult;
static u64 pre_adjust_ns_start;

// Assumes caller has the adjtime_lock
static inline u64 user_facing_ns_at(u64 t) {
  if (!has_adjusted) {
    return ticks_to_ns(t - tsc_start);
  }

  if (t < adjusted_ticks_start) {
    t = adjusted_ticks_start;
  }

  u64 ticks_adjust_window = t - adjusted_ticks_start;

  u64 ticks_post_adjust = 0;

  if (t > adjusted_ticks_end) {
    ticks_post_adjust = (t - adjusted_ticks_end);
    ticks_adjust_window -= ticks_post_adjust;
  }

  u64 r = pre_adjust_ns_start;
  r += (u64)(((u128)ticks_adjust_window * adjusted_tsc_to_ns_mult) >>
             TSC_TO_NS_SHIFT);
  r += (u64)(((u128)ticks_post_adjust * tsc_to_ns_mult) >> TSC_TO_NS_SHIFT);
  return r;
}

WARN_UNUSED struct object *timer_adjtime_object_create(struct object *alloc) {
  return object_allocate(alloc, OBJECT_TYPE_ADJTIME);
}

WARN_UNUSED err_t timer_adjtime(struct timespec delta) {
  if (delta.tv_nsec >= 1000000000 || delta.tv_nsec < 0) {
    return ERROR_INVALID_ARGUMENT;
  }

  i64 sec = delta.tv_sec;
  if (sec > 1000) {
    sec = 1000;
  } else if (sec < -1000) {
    sec = -1000;
  }
  i64 delta_ns = sec * 1000000000LL + delta.tv_nsec;
  u64 magnitude = delta_ns < 0 ? -(u64)delta_ns : (u64)delta_ns;

  i64 ppm = (i64)magnitude / (i64)(ADJTIME_SLEW_NS / 1000000);
  if (ppm > ADJTIME_MAX_PPM) {
    ppm = ADJTIME_MAX_PPM;
  }
  i64 diff = (i64)tsc_to_ns_mult * ppm / 1000000;
  if (delta_ns < 0) {
    diff *= -1;
  }

  lock_acquire(&adjtime_lock);
  u64 now = rdtsc();
  pre_adjust_ns_start = user_facing_ns_at(now);
  adjusted_ticks_start = now;
  adjusted_tsc_to_ns_mult = (u64)((i64)tsc_to_ns_mult + diff);
  adjusted_ticks_end = now + (ADJTIME_SLEW_NS / 1000) * tsc_mhz;
  has_adjusted = true;
  lock_release(&adjtime_lock);

  return ERROR_SUCCESS;
}

u64 timer_get_user_facing_ns(void) {
  lock_acquire(&adjtime_lock);
  u64 r = user_facing_ns_at(rdtsc());
  lock_release(&adjtime_lock);
  return r;
}

u64 timer_get_us(void) {
  return timer_get_ns() / 1000;
}

u64 timer_get_ms(void) {
  return timer_get_ns() / 1000000;
}

u64 timer_get_tsc_mhz(void) {
  return tsc_mhz;
}
