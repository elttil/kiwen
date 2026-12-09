// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_TERMPROTO_H
#define SYS_TERMPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <typedefs.h>

// What a program asks the terminal outside the output stream: its size, and
// what a read on stdin means. Carried on FS_OP_CTL over the program's stdio
// connection, so it is ordered against the text.

#define TERM_CTL_SIZE 1
// Answered with a u32 of TERM_MODE_* bits.
#define TERM_CTL_GET_MODE 2
// `a` is the new set of TERM_MODE_* bits.
#define TERM_CTL_SET_MODE 3

// Ctrl-C is SIGINT to the shell rather than the byte 0x03. termios' ISIG.
#define TERM_MODE_INTERRUPT (1u << 0)
// Ctrl-D ends a read with 0 bytes rather than being the byte 0x04.
// termios' ICANON, which here means nothing else.
#define TERM_MODE_EOF (1u << 1)

struct term_ctl {
  u32 op;
  u32 a;
};
_Static_assert(8 == sizeof(struct term_ctl), "term_ctl is ABI");

struct term_ctl_size {
  u32 cols, rows;
  // Pixels, 0 if the terminal has none of its own.
  u32 width, height;
};
_Static_assert(16 == sizeof(struct term_ctl_size), "term_ctl_size is ABI");

#ifdef __cplusplus
}
#endif
#endif // SYS_TERMPROTO_H
