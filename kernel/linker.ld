/* SPDX-License-Identifier: 0BSD */
/* Copyright (C) 2022-2026 Anton Kling <anton@kling.gg> */
ENTRY (_start)
OUTPUT_FORMAT("elf64-x86-64")

SECTIONS
{
	_kernel_start = .;

    . = 0x00008000;
    .trampoline.text : {
        *(.trampoline.text)
     }
    .trampoline.bss : {
        *(.trampoline.bss)
     }
    .trampoline.data : {
        *(.trampoline.data)
     }

    . = 0x00100000;

    .multiboot.data : {
         *(.multiboot.data)
     }
    .multiboot.bss : {
        *(.multiboot.bss)
     }
    .multiboot.text : {
        *(.multiboot.text)
     }
	
	KERNEL_VMA = 0xffffff8000000000;

	. += KERNEL_VMA;
	.text ALIGN (4K) : AT (ADDR (.text) - KERNEL_VMA)
	{
		*(.text .text.*)
	}
	.rodata ALIGN (4K) : AT (ADDR (.rodata) - KERNEL_VMA)
	{
		*(.rodata .rodata.*)
	}
	.data ALIGN (4K) : AT (ADDR (.data) - KERNEL_VMA)
	{
		*(.data .data.*)
	}
	.bss ALIGN (4K) : AT (ADDR (.bss) - KERNEL_VMA)
	{
		*(.bss .bss.bss.*)
		*(COMMON)
		*(.bootstrap_stack)
	}
	_kernel_end = .;

	/* boot.s maps eight 2MB chunks, the last one short a guard page, and
	   nothing grows that map later - so an image past it faults before
	   there is any way to say so. */
	ASSERT(_kernel_end - KERNEL_VMA < 16M - 4K,
	       "kernel image outgrew boot.s's 16MB identity map")
}
