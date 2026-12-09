; SPDX-License-Identifier: 0BSD
; Copyright (C) 2026 Anton Kling <anton@kling.gg>
; See kernel/ticket_lock.h for why this exists alongside spinlock.s's
; plain test-and-set lock rather than replacing it.
;
; struct ticket_lock_t { u32 next_ticket; u32 now_serving; } - rdi
; points at it throughout.

section .text

extern tlb_shootdown_waiters
extern tlb_quiesce

global ticket_lock_init
global ticket_lock_acquire
global ticket_lock_release

ticket_lock_init:
    mov dword [rdi], 0
    mov dword [rdi+4], 0
    ret

ticket_lock_acquire:
    mov eax, 1
    lock xadd dword [rdi], eax   ; eax = our ticket (the pre-increment value of next_ticket)
.spin:
    mov ecx, dword [rdi+4]       ; now_serving
    cmp ecx, eax
    je .done
    pause                        ; tell the CPU we're spinning, same as spinlock.s
    cmp dword [rel tlb_shootdown_waiters], 0
    jne .service_shootdown
    jmp .spin
.done:
    ret

; As in spinlock.s. Two pushes and the pad keep rsp 16-aligned at the call.
.service_shootdown:
    push rdi
    push rax
    sub rsp, 8
    call tlb_quiesce
    add rsp, 8
    pop rax
    pop rdi
    jmp .spin

ticket_lock_release:
    inc dword [rdi+4]            ; now_serving++ - lets exactly the next ticket holder in
    ret
