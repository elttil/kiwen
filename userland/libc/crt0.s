/* SPDX-License-Identifier: 0BSD */
/* Copyright (C) 2022-2026 Anton Kling <anton@kling.gg> */
.global _start
.extern main
_start:
	movq 0(%rsp), %rdi
	mov 8(%rsp), %rsi
	mov 16(%rsp), %rdx
	mov %r12, %rcx  # mounts blob, set by __exec_trampoline (init: jump_usermode)
	mov %r13, %r8   # mounts blob length
	call _libc_setup
