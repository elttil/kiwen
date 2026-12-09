// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef CHANNEL_H
#define CHANNEL_H
#include <object.h>
#include <typedefs.h>

// IPC_MAX_MSG_SIZE caps any single message. IPC_QUEUE_CAPACITY is how much a
// channel holds across however many queued messages before its writer
// blocks, counting each message's node header as well as its payload -
// what the queue costs the kernel, not what it carries.
#define IPC_MAX_MSG_SIZE (32 * 1024)
// Comfortably fits one max-size message with a little slack. Kept modest
// deliberately: a client that mints and tears down a one-shot reply channel
// per call fragments the physical frame pool at large capacities. A sender
// relying on more slack gets ERROR_WRITE_WOULD_BLOCK, an already-handled
// path.
#define IPC_QUEUE_CAPACITY (40 * 1024)

// A one-directional pipe. `alloc` pays for the channel and every message
// queued on it, with a reference held.
WARN_UNUSED err_t channel_object_create(struct object *alloc,
                                        struct object **out_reader,
                                        struct object **out_writer);

// Which allocator pays for `obj`, an OBJECT_TYPE_CHANNEL_READER or
// _WRITER, or NULL for any other type and for a serviced channel.
struct object *channel_allocator(struct object *obj);

// A channel with only a writer end: `service` answers each send
// synchronously, replying over the writer the sender attached.
typedef err_t (*channel_service_fn)(void *ctx, const void *request,
                                    size_t request_length, void *reply,
                                    size_t *reply_length);

WARN_UNUSED err_t channel_serviced_object_create(struct object **out,
                                                 channel_service_fn service,
                                                 void *ctx);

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
