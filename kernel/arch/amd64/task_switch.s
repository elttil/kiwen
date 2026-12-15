; SPDX-License-Identifier: GPL-3.0-or-later
; Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
section .text
global switch_to_task

; preserve: rbx, rsp, rbp, r12, r13, r14, and r15
; args: rdi, rsi
switch_to_task:
    cli
	push rbx
	push rbp
	push r12
	push r13
	push r14
	push r15

    cmp rdi, 0
	je skip_null

	; Preserve current state
	mov [rdi], rsp ; rsp
	mov rax, cr3
	mov [rdi+8], rax ; cr3
skip_null:

	mov rsp, [rsi] ; rsp
	mov rax, [rsi+8] ; cr3

    mov rcx,cr3
 
    cmp rax,rcx

    je .doneVAS
    mov cr3,rax
.doneVAS:
 
	pop r15
	pop r14
	pop r13
	pop r12
	pop rbp
	pop rbx

	; No sti: the kernel runs with IF=0, and the return to ring 3 (sysret
	; or iretq) restores the task's IF.
	ret

global jump_usermode
jump_usermode:
	; rdi = entry, rsi = stack, rdx = mounts, rcx = mounts_length
	cli
	mov r12, rdx    ; delivered to _start in r12, untouched by sysret below
	mov r13, rcx    ; delivered to _start in r13, untouched by sysret below
	mov rsp, rsi
	mov rcx, rdi
	mov r11, 0x202
	swapgs
	; No sti: sysret loads IF from r11.
	o64 sysret
