// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
# Rust binaries do not link libc.a, so libc's crt0 (which calls _libc_setup) cannot be used.
# Entry: rsp+0 argc, rsp+8 argv, rsp+16 envp, r12/r13 mount table blob ptr/len, rsp 16-aligned.

.global _start
.global __salsola_mounts_ptr
.global __salsola_mounts_len
.extern main
.extern __salsola_tls_init

.bss
.align 8
__salsola_mounts_ptr: .quad 0
__salsola_mounts_len: .quad 0

.text
_start:
	movq %r12, __salsola_mounts_ptr(%rip)
	movq %r13, __salsola_mounts_len(%rip)
	# Before main: std touches thread-locals before its own init runs.
	call __salsola_tls_init
	movq 0(%rsp), %rdi   # argc
	movq 8(%rsp), %rsi   # argv
	call main

	# No libc exit(): SYS_EXIT directly, rdi = syscall number, rsi = status.
	movslq %eax, %rsi
	movq $13, %rdi       # SYS_EXIT
	syscall

.Lhang:
	jmp .Lhang
