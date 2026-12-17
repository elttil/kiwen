// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_INPUTPROTO_H
#define SYS_INPUTPROTO_H
#include <typedefs.h>

// An input driver reaches the compositor by sending a struct input_announce
// on "input" for each stream it serves, with the writer of that stream's
// channel attached. Reads of the channel then give events of `kind`.

#define INPUT_SOURCE_KEYBOARD 1 // struct input_key
#define INPUT_SOURCE_MOUSE 2    // struct input_mouse

struct input_announce {
  u32 kind; // INPUT_SOURCE_*
  u32 reserved;
};
_Static_assert(8 == sizeof(struct input_announce), "input_announce is ABI");

// What a read of a keyboard source gives: one struct input_key for every key
// that went down or up, in order.

#define INPUT_KEY_RELEASED 0
#define INPUT_KEY_PRESSED 1
// The keyboard itself repeating a key that is held down.
#define INPUT_KEY_REPEATED 2

struct input_key {
  // The key's Linux input event code (the A key is 30). It names where the
  // key sits on the keyboard, not what it types: shift is a key like any
  // other, and the reader works out the character.
  u16 code;
  u8 value; // INPUT_KEY_*
  u8 reserved;
};
_Static_assert(4 == sizeof(struct input_key), "input_key is ABI");

// What a read of a mouse source gives: one struct input_mouse for every
// movement, wheel turn or button change, in order.

#define INPUT_MOUSE_LEFT (1 << 0)
#define INPUT_MOUSE_RIGHT (1 << 1)
#define INPUT_MOUSE_MIDDLE (1 << 2)

struct input_mouse {
  // How far the mouse moved since the previous event, y growing downwards.
  // Where the pointer is on a screen is the reader's to keep.
  i32 dx, dy;
  i32 wheel;  // notches, positive towards the user
  u8 buttons; // INPUT_MOUSE_* held once it has moved
  u8 reserved[3];
};
_Static_assert(16 == sizeof(struct input_mouse), "input_mouse is ABI");

#endif // SYS_INPUTPROTO_H
