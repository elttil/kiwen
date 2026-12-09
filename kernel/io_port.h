// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef IO_PORT_H
#define IO_PORT_H
#include <object.h>
#include <typedefs.h>

// Legacy x86 port I/O. The object is the whole capability: reads and writes
// check nothing beyond its range.
WARN_UNUSED struct object *io_port_object_create(u16 port, u8 width,
                                                 struct object *alloc);
WARN_UNUSED err_t io_port_read(struct object *obj, u64 *out_value);
WARN_UNUSED err_t io_port_write(struct object *obj, u64 value);

// A contiguous range of ports; each access names its own width.
WARN_UNUSED struct object *io_port_range_object_create(u16 base, u16 count,
                                                       struct object *alloc);
WARN_UNUSED err_t io_port_read_at(struct object *obj, u16 off, u8 width,
                                  u64 *out_value);
WARN_UNUSED err_t io_port_write_at(struct object *obj, u16 off, u8 width,
                                   u64 value);

#endif // IO_PORT_H
