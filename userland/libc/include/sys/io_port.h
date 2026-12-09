// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_IO_PORT_H
#define SYS_IO_PORT_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <typedefs.h>

// For a single-port object such as "/hw/ps2_data", at the width it was
// minted for. Not privilege-gated - holding `od` is already the entire
// capability.
err_t sa_io_port_read(int od, u64 *out_value);
err_t sa_io_port_write(int od, u64 value);

// For a port range from sa_pci_open_bar() over an I/O BAR. Every access is
// bounds-checked against the range, so these are not gated. Width is
// per-call because one range holds registers of different widths.
err_t sa_io_port_read_at(int od, u16 off, u8 width, u64 *out_value);
err_t sa_io_port_write_at(int od, u16 off, u8 width, u64 value);

#ifdef __cplusplus
}
#endif
#endif // SYS_IO_PORT_H
