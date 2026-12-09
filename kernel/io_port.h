// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef IO_PORT_H
#define IO_PORT_H
#include <object.h>
#include <typedefs.h>

// Legacy x86 port I/O, capability-scoped the same way BAR mapping is: the
// kernel mints these only at boot ("/hw/") or from a PCI function
// (SYS_PCI_OPEN_BAR), and the object is the whole capability from then on,
// with no further check on read/write.
WARN_UNUSED struct object *io_port_object_create(u16 port, u8 width,
                                                 struct object *alloc);
WARN_UNUSED err_t io_port_read(struct object *obj, u64 *out_value);
WARN_UNUSED err_t io_port_write(struct object *obj, u64 value);

// The same capability over a contiguous range rather than a single port: a
// device with registers in I/O space needs dozens at assorted widths, and
// one od each would mean one mount-table entry each. `base`/`count` bound
// every access, and an offset reaching outside the range is rejected.
// Width moves to the call because one range holds registers of several.
WARN_UNUSED struct object *io_port_range_object_create(u16 base, u16 count,
                                                       struct object *alloc);
WARN_UNUSED err_t io_port_read_at(struct object *obj, u16 off, u8 width,
                                  u64 *out_value);
WARN_UNUSED err_t io_port_write_at(struct object *obj, u16 off, u8 width,
                                   u64 value);

#endif // IO_PORT_H
