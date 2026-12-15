// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <typedefs.h>

#define GDT_KERNEL_CODE_SELECTOR 0x08
// Ring 3 selectors. sysret derives the same two from the STAR MSR that
// setup_syscall() writes.
#define GDT_USER_CODE_SELECTOR 0x23
#define GDT_USER_DATA_SELECTOR 0x1b

void gdt_init(void);
void gdt_change_rsp0(u64 rsp0);
void gdt_set_ist(u8 index, u64 rsp);
void *gdt_df_stack_top(void);
void *gdt_gp_stack_top(void);
void *gdt_pf_stack_top(void);
void *gdt_nmi_stack_top(void);
void *gdt_db_stack_top(void);
