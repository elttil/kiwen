// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef KERNEL_STACK_H
#define KERNEL_STACK_H
// Included by nob.c, a host program: plain defines only, no includes.

// Every kernel stack, boot or per-task, is this big.
#define KERNEL_STACK_SIZE 0xE000
#endif // KERNEL_STACK_H
