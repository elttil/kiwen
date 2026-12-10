; SPDX-License-Identifier: GPL-3.0-or-later
; Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
%define MAGIC         0xE85250D6
%define ARCH          0
%define HEADER_LENGTH (mbend-mbhead)
%define CHECKSUM -(MAGIC+ARCH+HEADER_LENGTH)

; Maps one more 2MB chunk of the early identity map, the same way PT (chunk
; 0) is mapped above: %1 = chunk index (1-based), %2 = that chunk's page
; table symbol, %3 = entries to fill (512 full, or 511 to leave a guard
; page at the very top).
%macro MAP_IDENTITY_CHUNK 3
    mov edi, PDT
    add edi, 8 * %1
    mov eax, %2
    or eax, 0x3
    mov DWORD [edi], eax

    mov edi, %2
    mov eax, (0x200000 * %1) | 0x3
    mov ecx, %3
%%fill:
    mov DWORD [edi], eax
    add eax, 0x1000
    add edi, 8
    loop %%fill
%endmacro

extern PML4T
extern PDPT

bits 32
section .multiboot.bss write nobits
	align 4096
PML4T:
	resb 4096
	resb 4096
PDPT:
	resb 4096
	resb 4096
PDT:
	resb 4096
	resb 4096
PT:
	resb 4096
; PT2..PT8: extend the early identity map to ~16MB (see MAP_IDENTITY_CHUNK).
PT2:
	resb 4096
PT3:
	resb 4096
PT4:
	resb 4096
PT5:
	resb 4096
PT6:
	resb 4096
PT7:
	resb 4096
PT8:
	resb 4096

align 4096
section .multiboot
section .multiboot.data
mbhead:
    dd MAGIC
    dd ARCH
    dd HEADER_LENGTH
    dd CHECKSUM
	align 8
	; Framebuffer
framebuffer_tag_start:
    dw 5 ; type
    dw 0 ; flags
    dq framebuffer_tag_end - framebuffer_tag_start ; size
    dq 0 ; width
    dq 0 ; height
    dq 32 ; depth
framebuffer_tag_end:
	align 8
mb2_tag_end_start:
    dw 0                                    ; last tag
    dw 0
    dd mb2_tag_end_end - mb2_tag_end_start
mb2_tag_end_end:
	mbend:

; Access bits
PRESENT        equ 1 << 7
NOT_SYS        equ 1 << 4
EXEC           equ 1 << 3
DC             equ 1 << 2
RW             equ 1 << 1
ACCESSED       equ 1 << 0

; Flags bits
GRAN_4K       equ 1 << 7
SZ_32         equ 1 << 6
LONG_MODE     equ 1 << 5

GDT:
    .Null: equ $ - GDT
        dq 0
    .Code: equ $ - GDT
        dd 0xFFFF                                   ; Limit & Base (low, bits 0-15)
        db 0                                        ; Base (mid, bits 16-23)
        db PRESENT | NOT_SYS | EXEC | RW            ; Access
        db GRAN_4K | LONG_MODE | 0xF                ; Flags & Limit (high, bits 16-19)
        db 0                                        ; Base (high, bits 24-31)
    .Data: equ $ - GDT
        dd 0xFFFF                                   ; Limit & Base (low, bits 0-15)
        db 0                                        ; Base (mid, bits 16-23)
        db PRESENT | NOT_SYS | RW                   ; Access
        db GRAN_4K | SZ_32 | 0xF                    ; Flags & Limit (high, bits 16-19)
        db 0                                        ; Base (high, bits 24-31)
    .TSS: equ $ - GDT
        dd 0x00000068
        dd 0x00CF8900
    .Pointer:
        dw $ - GDT - 1
        dq GDT

global boot_page_directory
global boot_page_table1

global _start
extern _kernel_end


section .multiboot.text
_start:
	mov edx, eax

	; Disable paging
	mov eax, cr0
	and eax, 01111111111111111111111111111111b
	mov cr0, eax

	mov edi, PML4T
    mov cr3, edi
    xor eax, eax
    mov ecx, 4096
    rep stosd
    mov edi, cr3

	mov eax, PDPT
	or eax, 0x3
	mov DWORD [edi], eax ; PML4T[0]
	add edi, 4088
	mov DWORD [edi], eax ; PML4T[511]

    mov edi, PDPT
	mov eax, PDT
	or eax, 0x3
    mov DWORD [edi], eax

    mov edi, PDT
	mov eax, PT
	or eax, 0x3
    mov DWORD [edi], eax

    mov edi, PT
	mov eax, 0x00000003
    mov ecx, 512
    
.SetEntry:
    mov DWORD [edi], eax
    add eax, 0x1000
    add edi, 8
    loop .SetEntry

    MAP_IDENTITY_CHUNK 1, PT2, 512
    MAP_IDENTITY_CHUNK 2, PT3, 512
    MAP_IDENTITY_CHUNK 3, PT4, 512
    MAP_IDENTITY_CHUNK 4, PT5, 512
    MAP_IDENTITY_CHUNK 5, PT6, 512
    MAP_IDENTITY_CHUNK 6, PT7, 512
    MAP_IDENTITY_CHUNK 7, PT8, 511

	; Enable PAE
    mov eax, cr4
    or eax, 1 << 5
    mov cr4, eax

	mov edi, edx
	; Enter compat mode
	mov ecx, 0xC0000080
    rdmsr
    or eax, 1 << 8
    wrmsr
	mov edx, edi

    ; Enable paging
    mov eax, cr0
    or eax, 1 << 31
    mov cr0, eax

    lgdt [GDT.Pointer]
    jmp GDT.Code:tmp_jump

bits 64

tmp_jump:
	mov rax, Realm64
	jmp rax

section .bootstrap_stack write nobits align=16
stack_bottom:
resb 16384 ; 16 KiB
stack_top:

extern kmain

global flush_tlb

section .text

Realm64:
	cli

	mov rsp, stack_top
	mov rbp, rsp

	push rbx
	push rdx

    mov ax, GDT.Data
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax

    ; setup SSE
    mov rdx, 0

    mov eax, 0x1
    cpuid
    test edx, 1<<25
    jz .noSSE

    mov rax, cr0
    and ax, 0xFFFB
    or ax, 0x2
    mov cr0, rax
    mov rax, cr4
    or ax, 3 << 9
    mov cr4, rax

    mov rdx, 1

.noSSE:

	pop rdi
	pop rsi
	call kmain

;	mov rdi, 0xFFFFFF80000B8000
;
;	mov ebx, 0xFFFFFFFF
;    mov ecx, 512                 ; Set the C-register to 512.
;.Screen:
;    mov DWORD [rdi], ebx         ; Set the u32 at the destination index to the B-register.
;    add rdi, 2                   ; Add eight to the destination index.
;    loop .Screen               ; Set the next entry.

loop:
;	cli
	hlt
	jmp loop

flush_tlb:
    mov rax, cr3
    mov cr3, rax
	ret

extern mmu_enable_write_protection
mmu_enable_write_protection:
	mov rax, cr0
	or rax, (1 << 16)
	mov cr0, rax
	ret
