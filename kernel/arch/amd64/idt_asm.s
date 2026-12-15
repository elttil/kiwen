; SPDX-License-Identifier: GPL-3.0-or-later
; Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
global asm_load_idt
global interrupts_enable
global interrupts_disable
global load_gdt

global get_current_sp
global get_current_sbp
global set_sp
global set_sbp
global set_cr3
global goto_function_with_stack

; struct kernel_thread (arch/amd64/smp.h)
%define PERCPU_KERNEL_STACK 0x10
%define PERCPU_USER_RSP 0x18
%define MSR_GS_BASE 0xC0000101

extern set_kernel_stack
set_kernel_stack:
	mov gs:PERCPU_KERNEL_STACK, rdi
	mov rax, rdi
	ret

extern syscall_handler
asm_syscall_handler:
	cli
	; Ring 3 can leave DF set, and string instructions run backwards then.
	cld

	swapgs
	mov gs:PERCPU_USER_RSP, rsp
	mov rsp, gs:PERCPU_KERNEL_STACK

	mov rax, gs:PERCPU_USER_RSP
	push rax

	push r15
	push r14
	push r13
	push r12
	push r11
	push r10
	push r9 
	push r8 
	push rbp
	push rdi
	push rsi
	push rdx
	push rcx
	push rbx

	mov rbp, rsp
	mov rdi, rsp
	call syscall_handler

; rsp must point at a struct syscall_arguments (kernel/syscall.h) and
; rax hold the value userland sees.
syscall_restore_and_sysret:
	; Callers can arrive with IF set (switch_to_task ends in sti), and an
	; IRQ after the swapgs or pop rsp would run on the user's GS or stack.
	cli
	pop rbx
	pop rcx
	pop rdx
	pop rsi
	pop rdi
	pop rbp
	pop r8 
	pop r9 
	pop r10
	pop r11
	pop r12
	pop r13
	pop r14
	pop r15

	swapgs
	pop rsp

	; No sti: sysret loads IF from r11. An NMI after an sti would iretq
	; here with IF set and the sti shadow gone, letting an IRQ in on the
	; user's GS and stack.
	o64 sysret

; Enters userland through the frame at rdi, returning rsi. The return
; path for a task whose first run is a synthetic syscall frame - see
; task_first_run() (kernel/task.c).
global syscall_return_to_user
syscall_return_to_user:
	cli
	mov rsp, rdi
	mov rax, rsi
	jmp syscall_restore_and_sysret

; preserve rbx, rsp, rbp, r12, r13, r14, and r15;
global setup_syscall
setup_syscall:
	;mov rcx, 0xc0000082
	;wrmsr
	mov rcx, 0xc0000080
	rdmsr
	or eax, 1
	wrmsr

    ; (0xC0000082) The kernel's RIP SYSCALL entry for 64 bit software
    mov ecx, 0xC0000082
    mov rdx, asm_syscall_handler
    mov eax,edx
    shr rdx,32
    wrmsr

	; 32, 48

	mov rcx, 0xc0000081
	rdmsr
	mov rdx, 0x00130008
	wrmsr

	; SFMASK: SYSCALL clears TF, IF, DF, IOPL, NT and AC
	mov ecx, 0xC0000084
	mov eax, 0x47700
	xor edx, edx
	wrmsr

    ret

goto_function_with_stack:
	mov r9, rsp
	mov r10, rbp
	mov rsp, rsi
	xor rbp, rbp
	push r9
	push r10
	call rdi
	pop r10
	pop r9
	mov rbp, r10
	mov rsp, r9
	ret

set_cr3:
	mov cr3, rdi
	ret

get_current_sp:
	mov rax, rsp
	ret

get_current_sbp:
	mov rax, rbp
	ret

set_sp:
	mov rsp, rdi
	ret

set_sbp:
	mov rbp, rdi
	ret

load_gdt:
	lgdt [rdi]
	ret

asm_load_idt:
	lidt [rdi]
	ret

interrupts_enable:
	sti
	ret

interrupts_disable:
	cli
	ret

%macro ISR_NOERRCODE 1
    global isr%1
isr%1:
    cli
    push 0
    push %1
    jmp interrupt_stub
%endmacro

; For a vector the CPU itself pushes an error code for. ISR_NOERRCODE
; must not be used for those: it pushes a second, dummy one, which
; shifts struct cpu_status's whole iret block by 8 bytes - every field
; from iret_rip on reads the slot below it, and interrupt_stub's own
; "add rsp, 16" then iretq's from the wrong place. On x86-64 that is
; vectors 8, 10, 11, 12, 13, 14, 17, 21, 29 and 30.
%macro ISR_ERRCODE 1
    global isr%1
isr%1:
    cli
    push %1
    jmp interrupt_stub
%endmacro

%macro ISR_PARANOID_NOERRCODE 1
    global isr%1
isr%1:
    cli
    push 0
    push %1
    jmp paranoid_stub
%endmacro

%macro ISR_PARANOID_ERRCODE 1
    global isr%1
isr%1:
    cli
    push %1
    jmp paranoid_stub
%endmacro

ISR_NOERRCODE 0
ISR_NOERRCODE 1
ISR_PARANOID_NOERRCODE 2
ISR_NOERRCODE 3
ISR_NOERRCODE 4
ISR_NOERRCODE 5
ISR_NOERRCODE 6
ISR_NOERRCODE 7
ISR_PARANOID_ERRCODE 8
ISR_NOERRCODE 9
ISR_ERRCODE 10
ISR_ERRCODE 11
ISR_ERRCODE 12
ISR_PARANOID_ERRCODE 13
ISR_ERRCODE 14
ISR_NOERRCODE 15
ISR_NOERRCODE 16
ISR_ERRCODE 17
ISR_NOERRCODE 18
ISR_NOERRCODE 19
ISR_NOERRCODE 20
ISR_ERRCODE 21
ISR_NOERRCODE 22
ISR_NOERRCODE 23
ISR_NOERRCODE 24
ISR_NOERRCODE 25
ISR_NOERRCODE 26
ISR_NOERRCODE 27
ISR_NOERRCODE 28
ISR_ERRCODE 29
ISR_ERRCODE 30
ISR_NOERRCODE 31
ISR_NOERRCODE 32
ISR_NOERRCODE 33
ISR_NOERRCODE 34
ISR_NOERRCODE 35
ISR_NOERRCODE 36
ISR_NOERRCODE 37
ISR_NOERRCODE 38
ISR_NOERRCODE 39
ISR_NOERRCODE 40
ISR_NOERRCODE 41
ISR_NOERRCODE 42
ISR_NOERRCODE 43
ISR_NOERRCODE 44
ISR_NOERRCODE 45
ISR_NOERRCODE 46
ISR_NOERRCODE 47
ISR_NOERRCODE 48
ISR_NOERRCODE 49
ISR_NOERRCODE 50
ISR_NOERRCODE 51
ISR_NOERRCODE 52
ISR_NOERRCODE 53
ISR_NOERRCODE 54
ISR_NOERRCODE 55
ISR_NOERRCODE 56
ISR_NOERRCODE 57
ISR_NOERRCODE 58
ISR_NOERRCODE 59
ISR_NOERRCODE 60
ISR_NOERRCODE 61
ISR_NOERRCODE 62
ISR_NOERRCODE 63
ISR_NOERRCODE 64
ISR_NOERRCODE 65
ISR_NOERRCODE 66
ISR_NOERRCODE 67
ISR_NOERRCODE 68
ISR_NOERRCODE 69
ISR_NOERRCODE 70
ISR_NOERRCODE 71
ISR_NOERRCODE 72
ISR_NOERRCODE 73
ISR_NOERRCODE 74
ISR_NOERRCODE 75
ISR_NOERRCODE 76
ISR_NOERRCODE 77
ISR_NOERRCODE 78
ISR_NOERRCODE 79
ISR_NOERRCODE 80
ISR_NOERRCODE 81
ISR_NOERRCODE 82
ISR_NOERRCODE 83
ISR_NOERRCODE 84
ISR_NOERRCODE 85
ISR_NOERRCODE 86
ISR_NOERRCODE 87
ISR_NOERRCODE 88
ISR_NOERRCODE 89
ISR_NOERRCODE 90
ISR_NOERRCODE 91
ISR_NOERRCODE 92
ISR_NOERRCODE 93
ISR_NOERRCODE 94
ISR_NOERRCODE 95
ISR_NOERRCODE 96
ISR_NOERRCODE 97
ISR_NOERRCODE 98
ISR_NOERRCODE 99
ISR_NOERRCODE 100
ISR_NOERRCODE 101
ISR_NOERRCODE 102
ISR_NOERRCODE 103
ISR_NOERRCODE 104
ISR_NOERRCODE 105
ISR_NOERRCODE 106
ISR_NOERRCODE 107
ISR_NOERRCODE 108
ISR_NOERRCODE 109
ISR_NOERRCODE 110
ISR_NOERRCODE 111
ISR_NOERRCODE 112
ISR_NOERRCODE 113
ISR_NOERRCODE 114
ISR_NOERRCODE 115
ISR_NOERRCODE 116
ISR_NOERRCODE 117
ISR_NOERRCODE 118
ISR_NOERRCODE 119
ISR_NOERRCODE 120
ISR_NOERRCODE 121
ISR_NOERRCODE 122
ISR_NOERRCODE 123
ISR_NOERRCODE 124
ISR_NOERRCODE 125
ISR_NOERRCODE 126
ISR_NOERRCODE 127
ISR_NOERRCODE 128
ISR_NOERRCODE 129
ISR_NOERRCODE 130
ISR_NOERRCODE 131
ISR_NOERRCODE 132
ISR_NOERRCODE 133
ISR_NOERRCODE 134
ISR_NOERRCODE 135
ISR_NOERRCODE 136
ISR_NOERRCODE 137
ISR_NOERRCODE 138
ISR_NOERRCODE 139
ISR_NOERRCODE 140
ISR_NOERRCODE 141
ISR_NOERRCODE 142
ISR_NOERRCODE 143
ISR_NOERRCODE 144
ISR_NOERRCODE 145
ISR_NOERRCODE 146
ISR_NOERRCODE 147
ISR_NOERRCODE 148
ISR_NOERRCODE 149
ISR_NOERRCODE 150
ISR_NOERRCODE 151
ISR_NOERRCODE 152
ISR_NOERRCODE 153
ISR_NOERRCODE 154
ISR_NOERRCODE 155
ISR_NOERRCODE 156
ISR_NOERRCODE 157
ISR_NOERRCODE 158
ISR_NOERRCODE 159
ISR_NOERRCODE 160
ISR_NOERRCODE 161
ISR_NOERRCODE 162
ISR_NOERRCODE 163
ISR_NOERRCODE 164
ISR_NOERRCODE 165
ISR_NOERRCODE 166
ISR_NOERRCODE 167
ISR_NOERRCODE 168
ISR_NOERRCODE 169
ISR_NOERRCODE 170
ISR_NOERRCODE 171
ISR_NOERRCODE 172
ISR_NOERRCODE 173
ISR_NOERRCODE 174
ISR_NOERRCODE 175
ISR_NOERRCODE 176
ISR_NOERRCODE 177
ISR_NOERRCODE 178
ISR_NOERRCODE 179
ISR_NOERRCODE 180
ISR_NOERRCODE 181
ISR_NOERRCODE 182
ISR_NOERRCODE 183
ISR_NOERRCODE 184
ISR_NOERRCODE 185
ISR_NOERRCODE 186
ISR_NOERRCODE 187
ISR_NOERRCODE 188
ISR_NOERRCODE 189
ISR_NOERRCODE 190
ISR_NOERRCODE 191
ISR_NOERRCODE 192
ISR_NOERRCODE 193
ISR_NOERRCODE 194
ISR_NOERRCODE 195
ISR_NOERRCODE 196
ISR_NOERRCODE 197
ISR_NOERRCODE 198
ISR_NOERRCODE 199
ISR_NOERRCODE 200
ISR_NOERRCODE 201
ISR_NOERRCODE 202
ISR_NOERRCODE 203
ISR_NOERRCODE 204
ISR_NOERRCODE 205
ISR_NOERRCODE 206
ISR_NOERRCODE 207
ISR_NOERRCODE 208
ISR_NOERRCODE 209
ISR_NOERRCODE 210
ISR_NOERRCODE 211
ISR_NOERRCODE 212
ISR_NOERRCODE 213
ISR_NOERRCODE 214
ISR_NOERRCODE 215
ISR_NOERRCODE 216
ISR_NOERRCODE 217
ISR_NOERRCODE 218
ISR_NOERRCODE 219
ISR_NOERRCODE 220
ISR_NOERRCODE 221
ISR_NOERRCODE 222
ISR_NOERRCODE 223
ISR_NOERRCODE 224
ISR_NOERRCODE 225
ISR_NOERRCODE 226
ISR_NOERRCODE 227
ISR_NOERRCODE 228
ISR_NOERRCODE 229
ISR_NOERRCODE 230
ISR_NOERRCODE 231
ISR_NOERRCODE 232
ISR_NOERRCODE 233
ISR_NOERRCODE 234
ISR_NOERRCODE 235
ISR_NOERRCODE 236
ISR_NOERRCODE 237
ISR_NOERRCODE 238
ISR_NOERRCODE 239
ISR_NOERRCODE 240
ISR_NOERRCODE 241
ISR_NOERRCODE 242
ISR_NOERRCODE 243
ISR_NOERRCODE 244
ISR_NOERRCODE 245
ISR_NOERRCODE 246
ISR_NOERRCODE 247
ISR_NOERRCODE 248
ISR_NOERRCODE 249
ISR_NOERRCODE 250
ISR_NOERRCODE 251
ISR_NOERRCODE 252
ISR_NOERRCODE 253
ISR_NOERRCODE 254
ISR_NOERRCODE 255

%macro PUSH_REGS 0
	push r15
	push r14
	push r13
	push r12
	push r11
	push r10
	push r9
	push r8
	push rbp
	push rdi
	push rsi
	push rdx
	push rcx
	push rbx
	push rax
%endmacro

%macro POP_REGS 0
	pop rax
	pop rbx
	pop rcx
	pop rdx
	pop rsi
	pop rdi
	pop rbp
	pop r8
	pop r9
	pop r10
	pop r11
	pop r12
	pop r13
	pop r14
	pop r15
%endmacro

; Offsets from rsp after PUSH_REGS
%define FRAME_CS (15 * 8 + 3 * 8)
%define FRAME_IST_PERCPU (15 * 8 + 7 * 8 + 8)

extern interrupt_dispatch
global interrupt_stub
interrupt_stub:
	cli
	; The interrupted code, ring 3 included, may have left DF set.
	cld
	PUSH_REGS
	test byte [rsp + FRAME_CS], 3
	jz .from_kernel
	swapgs
.from_kernel:

	mov rdi, rsp
	call interrupt_dispatch

; rsp must point at a struct cpu_status (kernel/arch/amd64/idt.h).
interrupt_restore_and_iret:
	; interrupt_dispatch can return with IF set after a task switch
	cli
	test byte [rsp + FRAME_CS], 3
	jz .to_kernel
	swapgs
.to_kernel:
	POP_REGS

	add rsp, 16
	;sti
	iretq

; Enters userland through the struct cpu_status at rdi.
global interrupt_return_to_user
interrupt_return_to_user:
	cli
	mov rsp, rdi
	jmp interrupt_restore_and_iret

; NMI, #DF and #GP can land in a swapgs window in ring 0, so CS cannot say
; which GS is live; gdt_init() puts this core's GS base above their frames.
paranoid_stub:
	cld
	PUSH_REGS
	xor ebx, ebx
	mov ecx, MSR_GS_BASE
	rdmsr
	shl rdx, 32
	or rax, rdx
	cmp rax, [rsp + FRAME_IST_PERCPU]
	je .kernel_gs
	swapgs
	mov ebx, 1
.kernel_gs:

	mov rdi, rsp
	call interrupt_dispatch

	cli
	test ebx, ebx
	jz .restored
	swapgs
.restored:
	POP_REGS

	add rsp, 16
	iretq
