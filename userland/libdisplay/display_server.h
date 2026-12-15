// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef DISPLAY_SERVER_H
#define DISPLAY_SERVER_H
#include <stdbool.h>
#include <sys/displayproto.h>
#include <typedefs.h>

// The driver side of <sys/displayproto.h>. The keyboard and mouse are not
// served here; the compositor reads those from ps2d.

struct display_server_buffer {
  int od; // handed out, and kept: the compositor gets its own copy
  u32 pitch;
  u64 size;
};

struct display_server {
  struct display_info info;
  // Creates the buffer DISPLAY_REQ_GET_BUFFER will hand out as `index`. An
  // index is never one that is in use, and the lowest that is free. False
  // when the driver has no room for it.
  bool (*create)(u32 index, struct display_server_buffer *out);
  // Frees what create() made for `index`, except the od, which is closed
  // after. Never the buffer shown, or one the device may still read.
  void (*destroy)(u32 index);
  // Shows buffer `index`. `damage` is where it differs from the buffer shown
  // before it, and is the whole screen on the first present; it is checked
  // to be empty or inside the screen. The driver calls
  // display_server_presented() once the buffer shown before it is free,
  // during the call or later.
  void (*present)(u32 index, struct display_damage damage);
  // Only with DISPLAY_INFO_CURSOR.
  void (*cursor)(const struct display_cursor *cursor);
};

void display_server_presented(void);

// Never returns. `poll`, which may be NULL, is called at least every 10 ms.
void display_server_run(int serve_reader, struct display_server *screen,
                        void (*poll)(void));

#endif // DISPLAY_SERVER_H
