// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef TIMER_H
#define TIMER_H
#include <multiboot2.h>
#include <object.h>
#include <sv.h>
#include <sys/time.h>

void timer_mark_boot(void);
void timer_init(struct multiboot_tag *tags);
WARN_UNUSED struct object *timer_adjtime_object_create(struct object *alloc);
WARN_UNUSED err_t timer_adjtime(struct timespec delta);
u64 timer_get_ns(void);
u64 timer_get_ms(void);
u64 timer_get_us(void);
u64 timer_get_user_facing_ns(void);
u64 timer_get_tsc_mhz(void);
// The TSC and local APIC bus rates a hypervisor publishes, in kHz.
bool timer_hypervisor_khz(u32 *out_tsc_khz, u32 *out_apic_bus_khz);
#endif // TIMER_H
