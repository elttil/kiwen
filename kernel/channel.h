// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef CHANNEL_H
#define CHANNEL_H
#include <object.h>
#include <typedefs.h>

// Bytes a channel queues, node headers included, before its writer blocks.
// One max-size message plus slack; larger capacities fragment the frame pool
// under per-call reply channels.
#define IPC_QUEUE_CAPACITY (40 * 1024)

// A one-directional pipe. `alloc` pays for the channel and every message
// queued on it, with a reference held.
WARN_UNUSED err_t channel_object_create(struct object *alloc,
                                        struct object **out_reader,
                                        struct object **out_writer);

// Which allocator pays for `obj`, an OBJECT_TYPE_CHANNEL_READER or
// _WRITER, or NULL for any other type.
struct object *channel_allocator(struct object *obj);

// For object.c's dispatchers only.
WARN_UNUSED err_t channel_ipc_send(struct object *obj, struct ubuf buffer,
                                   struct object *const *objects,
                                   u32 object_count, size_t *rc);
// Hands out the first `capacity` attached objects and closes the rest.
// *out_count is how many were attached, not how many were handed out.
WARN_UNUSED err_t channel_ipc_recv(struct object *obj, struct ubuf buffer,
                                   size_t *rc, struct object **out_objects,
                                   u32 capacity, u32 *out_count);
void channel_close(struct object *obj);
// After channel_close(): drops `obj`'s share of the channel, whose
// allocation `obj` is part of.
void channel_release(struct object *obj);

#endif // CHANNEL_H
