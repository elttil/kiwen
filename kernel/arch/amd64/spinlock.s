; SPDX-License-Identifier: 0BSD
; Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
section .text

extern tlb_shootdown_waiters
extern tlb_quiesce

global lock_acquire
global lock_release
global lock_try

lock_try:
	;cli
    lock bts dword [rdi],0        ;Attempt to acquire the lock (in case lock is uncontended)
    jc .fail
	mov rax, 1
    ret
.fail:
	mov rax, 0
    ret

lock_acquire:
	;cli
    lock bts dword [rdi],0        ;Attempt to acquire the lock (in case lock is uncontended)
    jc .spin_with_pause
    ret

.spin_with_pause:
	;sti
    pause ; Tell CPU we're spinning
	;cli
    cmp dword [rel tlb_shootdown_waiters], 0
    jne .service_shootdown
.check:
    test dword [rdi],1 ; Is the lock free?
    jnz .spin_with_pause ; no, wait
    jmp lock_acquire ; retry

; The holder may be waiting for this core's flush, with interrupts masked
; here. rsp is 16-aligned after the push.
.service_shootdown:
    push rdi
    call tlb_quiesce
    pop rdi
    jmp .check

lock_release:
	;cli
    mov dword [rdi],0
    ret
