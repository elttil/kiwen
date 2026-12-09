; SPDX-License-Identifier: GPL-3.0-or-later
; Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
; preserve rbx, rsp, rbp, r12, r13, r14, and r15; 

section .text
global cpuid
cpuid:
    push rbp
	mov rbp, rsp
	push rbx ; CPUID modifies rbx

	mov rax, rdi
	xor ecx, ecx ; subleaf 0 for the leaves that take one, e.g. 7
	cpuid

	mov [rsi+0], eax
	mov [rsi+4*1], ebx
	mov [rsi+4*2], ecx
	mov [rsi+4*3], edx

	pop rbx
    pop rbp
	ret

global msr_is_available
msr_is_available:
	push rbx ; CPUID modifies rbx

	mov rax, 1
	cpuid

	shr edx, 5
	and edx, 1
	mov eax, edx

	pop rbx ; CPUID modifies rbx
	ret

; u32 msr
; return value is the gotten value
global msr_get
msr_get:
	mov ecx, edi
	rdmsr
	shl rdx, 32
	or rax, rdx
	ret

global rdtsc
rdtsc:
	rdtsc
	shl rdx, 32
	or rax, rdx
	ret

; u32 msr
; u64 value
; return type is void
global msr_set
msr_set:
	mov ecx, edi

	mov eax, esi
	shr rsi, 32
	mov edx, esi

	wrmsr
	ret

global tsc_ticks_per_10ms

; Returns TSC ticks per 10 ms, timed with PIT channel 2.
tsc_ticks_per_10ms:
	pushfq
	cli

	; Port 0x61: bit 0 gates channel 2, bit 1 drives the speaker from it
	in al, 0x61
	and al, 0xFD
	or al, 0x01
	out 0x61, al

	; Channel 2, lo/hi byte, mode 0: OUT2 goes low now and high at zero
	mov al, 0b10110000
	out 0x43, al

	; 11931 = 1193182 Hz / 100
	mov al, 0x9b
	out 0x42, al
	mov al, 0x2e
	out 0x42, al

	rdtsc
	shl rdx, 32
	or rdx, rax
	mov rcx, rdx

.wait:
	in al, 0x61
	test al, 0x20
	jz .wait

	rdtsc
	shl rdx, 32
	or rax, rdx
	sub rax, rcx

	popfq
	ret
