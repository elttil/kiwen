// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_TERMPROTO_H
#define SYS_TERMPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <typedefs.h>

// What a program asks the terminal that it cannot say in the output
// stream.
//
// Everything that is an *effect on the stream* - clear, move the
// cursor, change colour - is an escape sequence in the output itself,
// the ones xterm defines. That is what makes a program work
// unchanged whether its output reaches this terminal, a terminal
// emulator at the other end of an ssh session, or Linux.
//
// What is left is the two things escape sequences do badly, because
// ANSI's only reply channel is a report that comes back interleaved
// with the user's own keystrokes: asking how big the terminal is, and
// changing what a read on stdin means. Both are exactly what Unix
// does with ioctls on the tty, and both are answerable by whatever is
// hosting the shell - including, later, an sshd that knows the size
// from the ssh client rather than from any terminal at all.
//
// Carried on FS_OP_CTL over the program's own stdio connection, so it
// is ordered against the text and crosses no capability.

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

struct term_ctl_size {
  u32 cols, rows;
  // Pixels, for a client that wants to know how big a cell is. 0 if
  // the terminal has no pixels of its own to speak of.
  u32 width, height;
};

#ifdef __cplusplus
}
#endif
#endif // SYS_TERMPROTO_H
