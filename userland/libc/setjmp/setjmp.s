/* SPDX-License-Identifier: 0BSD */
/* Copyright (C) 2026 Anton Kling <anton@kling.gg> */
/* Offsets match struct __jmp_buf_tag in setjmp.h. */
.global setjmp
.global _setjmp
.global sigsetjmp
.global longjmp
.global _longjmp
.type setjmp,@function
.type _setjmp,@function
.type sigsetjmp,@function
.type longjmp,@function
.type _longjmp,@function

setjmp:
_setjmp:
	movl $0, 64(%rdi)
.Lsave:
	mov %rbx, 0(%rdi)
	mov %rbp, 8(%rdi)
	mov %r12, 16(%rdi)
	mov %r13, 24(%rdi)
	mov %r14, 32(%rdi)
	mov %r15, 40(%rdi)
	lea 8(%rsp), %rax
	mov %rax, 48(%rdi)
	mov (%rsp), %rax
	mov %rax, 56(%rdi)
	xor %eax, %eax
	ret

sigsetjmp:
	movl %esi, 64(%rdi)
	test %esi, %esi
	jz .Lsave
	push %rdi
	lea 72(%rdi), %rdx
	xor %esi, %esi
	mov $2, %edi
	call sigprocmask
	pop %rdi
	jmp .Lsave

longjmp:
_longjmp:
	mov %esi, %eax
	test %eax, %eax
	jnz 1f
	mov $1, %eax
1:
	mov 0(%rdi), %rbx
	mov 8(%rdi), %rbp
	mov 16(%rdi), %r12
	mov 24(%rdi), %r13
	mov 32(%rdi), %r14
	mov 40(%rdi), %r15
	mov 48(%rdi), %rsp
	jmp *56(%rdi)
