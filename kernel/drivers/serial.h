// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef SERIAL_H
#define SERIAL_H
#include <error.h>
#include <object.h>
#include <stdbool.h>
#include <stddef.h>

// False if the loopback self-test fails.
bool serial_init(void);
// Queues `s` in one piece; serial_kick() or serial_flush() sends it.
void serial_print(const char *s, size_t length);
// Sends everything queued, unless another core is already sending, which then
// sends it instead.
void serial_kick(void);
// Returns once everything queued before the call is out the port.
void serial_flush(void);
// Interrupts masked. Sends at most one FIFO of what is queued; false if it
// sent nothing.
bool serial_drain_some(void);
// For panic_begin() only, once every other core has stopped.
void serial_panic_force_unlock(void);
// Copies what was written to the console from `position`, or from the oldest
// byte still held if that is later. `buf` must be writable for `capacity`.
void serial_history_read(u64 position, char *buf, u64 capacity,
                         u64 *out_position, u64 *out_length);

// Mints a kernel-serviced IPC channel (see channel.h) that speaks
// fs_request/fs_reply FS_OP_WRITE for serial output - the IPC
// replacement for opening the classic /dev/serial vfs node.
WARN_UNUSED err_t serial_channel_object_create(struct object **out);
#endif // SERIAL_H
