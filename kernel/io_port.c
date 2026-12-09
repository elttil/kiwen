// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <io.h>
#include <io_port.h>
#include <panic.h>

// No separate kmalloc'd internal struct anymore - port/width live
// inline in the object's own union (see object.h) - and with nothing
// left to free, this type needs no close callback at all (see
// object_release()'s exhaustive switch in object.c).
struct object *io_port_object_create(u16 port, u8 width, struct object *alloc) {
  if (1 != width && 2 != width && 4 != width) {
    return NULL;
  }

  struct object *obj = object_allocate(alloc, OBJECT_TYPE_IO_PORT);
  if (!obj) {
    return NULL;
  }
  obj->as.io_port.base = port;
  obj->as.io_port.count = width;
  obj->as.io_port.width = width;
  return obj;
}

struct object *io_port_range_object_create(u16 base, u16 count,
                                           struct object *alloc) {
  if (0 == count) {
    return NULL;
  }
  // The range has to fit in the 16-bit I/O space without wrapping, or
  // a bounds-checked offset could still address a port outside it.
  if ((u32)base + (u32)count > 0x10000u) {
    return NULL;
  }

  struct object *obj = object_allocate(alloc, OBJECT_TYPE_IO_PORT);
  if (!obj) {
    return NULL;
  }
  obj->as.io_port.base = base;
  obj->as.io_port.count = count;
  obj->as.io_port.width = 0;
  return obj;
}

// The bounds check both _at accessors share: the whole access has to
// lie inside the minted range, which is what keeps this od scoped to
// exactly the ports it was granted.
static WARN_UNUSED err_t check_at(struct object *obj, u16 off, u8 width) {
  if (OBJECT_TYPE_IO_PORT != obj->type) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (1 != width && 2 != width && 4 != width) {
    return ERROR_INVALID_ARGUMENT;
  }
  if ((u32)off + (u32)width > (u32)obj->as.io_port.count) {
    return ERROR_INVALID_ARGUMENT;
  }
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t io_port_read_at(struct object *obj, u16 off, u8 width,
                                  u64 *out_value) {
  TRY(check_at(obj, off, width));
  u16 port = obj->as.io_port.base + off;
  switch (width) {
  case 1:
    *out_value = inb(port);
    break;
  case 2:
    *out_value = inw(port);
    break;
  case 4:
    *out_value = inl(port);
    break;
  default:
    panic("io_port: read of width %u passed check_at()", width);
  }
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t io_port_write_at(struct object *obj, u16 off, u8 width,
                                   u64 value) {
  TRY(check_at(obj, off, width));
  u16 port = obj->as.io_port.base + off;
  switch (width) {
  case 1:
    outb(port, (u8)value);
    break;
  case 2:
    outw(port, (u16)value);
    break;
  case 4:
    outl(port, (u32)value);
    break;
  default:
    panic("io_port: write of width %u passed check_at()", width);
  }
  return ERROR_SUCCESS;
}

// A range mint carries no fixed width, so it has no meaningful "the"
// port to read - such a caller has to use io_port_read_at/write_at.
WARN_UNUSED err_t io_port_read(struct object *obj, u64 *out_value) {
  if (OBJECT_TYPE_IO_PORT != obj->type || 0 == obj->as.io_port.width) {
    return ERROR_INVALID_ARGUMENT;
  }
  return io_port_read_at(obj, 0, obj->as.io_port.width, out_value);
}

WARN_UNUSED err_t io_port_write(struct object *obj, u64 value) {
  if (OBJECT_TYPE_IO_PORT != obj->type || 0 == obj->as.io_port.width) {
    return ERROR_INVALID_ARGUMENT;
  }
  return io_port_write_at(obj, 0, obj->as.io_port.width, value);
}
