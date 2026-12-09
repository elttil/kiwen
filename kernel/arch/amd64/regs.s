; SPDX-License-Identifier: GPL-3.0-or-later
; Copyright (C) 2025 Anton Kling <anton@kling.gg>
global get_cr3

get_cr3:
	mov rax, cr3
	ret
