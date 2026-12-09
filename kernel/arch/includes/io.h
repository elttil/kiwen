// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <typedefs.h>

extern void outsw(u16, u32);
extern void outb(u16, u8);
extern void outw(u16, u16);
extern void outl(u16, u32);

extern u32 inl(u16);
extern u16 inw(u16);
extern u8 inb(u16);

bool rdrand(u64 *output);

u64 cr2_get(void);

extern void rep_outsw(u16 count, u16 port, volatile void *addy);
__attribute__((no_caller_saved_registers)) extern void
rep_insw(u16 count, u16 port, volatile void *addy);
