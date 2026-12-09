// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <log.h>
#include <sys/irq.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/gfxproto.h>
#include <sys/io_port.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"

#define LOG(fmt, ...) logmsg("ps2d", fmt, ##__VA_ARGS__)

static int ps2d_data_port = -1;
static int ps2d_status_port = -1;

#define PS2_STATUS_OUTPUT_FULL (1 << 0)
#define PS2_STATUS_INPUT_FULL (1 << 1)
#define PS2_STATUS_AUX_DATA (1 << 5) // 0 = port1 (keyboard), 1 = port2 (mouse)

static err_t port_in(int port, u8 *out) {
  u64 value;
  TRY(sa_io_port_read(port, &value));
  *out = (u8)value;
  return ERROR_SUCCESS;
}

static err_t port_out(int port, u8 value) {
  return sa_io_port_write(port, value);
}

static bool is_shift_down = false;
static bool is_alt_down = false;
static bool is_ctrl_down = false;

// 0 is "no character": consumers type ev.c as is, so the modifiers (0x1D,
// 0x2A, 0x36, 0x38) must stay 0.
static const u8 ascii_table[] = {
    0, '\x1B', '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', 8,
    '\t', 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n', 0,
    'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`', 0, '\\', 'z',
    'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0, 0, 0, ' ',
};

// As long as ascii_table: keyboard_to_ascii() bounds both by its size.
static const u8 capital_ascii_table[] = {
    0, '\x1B', '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', 8,
    '\t', 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n', 0,
    'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '\"', '~', 0, '|', 'Z',
    'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0, 0, 0, ' ',
};

static u8 keyboard_to_ascii(u16 key, bool capital) {
  if ((key & 0xFF) >= sizeof(ascii_table)) {
    return 0;
  }
  return capital ? capital_ascii_table[key & 0xFF] : ascii_table[key & 0xFF];
}

// Set-1 make codes of the keys that produce no character.
static u8 named_key(u8 code, bool extended) {
  if (extended) {
    switch (code) {
    case 0x48: return KEY_UP;
    case 0x50: return KEY_DOWN;
    case 0x4B: return KEY_LEFT;
    case 0x4D: return KEY_RIGHT;
    case 0x47: return KEY_HOME;
    case 0x4F: return KEY_END;
    case 0x49: return KEY_PAGE_UP;
    case 0x51: return KEY_PAGE_DOWN;
    case 0x52: return KEY_INSERT;
    case 0x53: return KEY_DELETE;
    default: return KEY_NONE;
    }
  }
  if (code >= 0x3B && code <= 0x44) {
    return (u8)(KEY_F1 + (code - 0x3B)); // F1..F10
  }
  if (0x57 == code) {
    return KEY_F1 + 10; // F11
  }
  if (0x58 == code) {
    return KEY_F1 + 11; // F12
  }
  return KEY_NONE;
}

// Keypad Enter and '/' arrive behind 0xE0 with the main keys' codes.
static char extended_ascii(u8 code) {
  switch (code) {
  case 0x1C: return '\n';
  case 0x35: return '/';
  default: return 0;
  }
}

#define KEY_EVENT_MAX 128
static struct key_event key_events[KEY_EVENT_MAX];
static size_t key_head = 0, key_count = 0;

static void key_push(struct key_event ev) {
  if (key_count == KEY_EVENT_MAX) {
    key_head = (key_head + 1) % KEY_EVENT_MAX;
    key_count--;
  }
  key_events[(key_head + key_count) % KEY_EVENT_MAX] = ev;
  key_count++;
}

static bool key_pop(struct key_event *out) {
  if (0 == key_count) {
    return false;
  }
  *out = key_events[key_head];
  key_head = (key_head + 1) % KEY_EVENT_MAX;
  key_count--;
  return true;
}

// 0xE0 prefixes the post-XT keys, whose codes collide with the keypad's:
// E0 48 is the up arrow, a bare 48 is keypad 8.
static bool extended_pending = false;

static void handle_keyboard_byte(u8 c) {
  if (0xE0 == c) {
    extended_pending = true;
    return;
  }
  bool extended = extended_pending;
  extended_pending = false;

  bool key_set = true;
  switch (c & 0xFF) {
  case 0x2A:
  case 0x36:
  case 0x38:
  case 0x1D:
    key_set = false;
    break;
  }

  u8 released;
  if (c & 0x80) {
    switch ((c & ~0x80) & 0xFF) {
    case 0x2A:
    case 0x36:
      is_shift_down = false;
      break;
    case 0x38:
      is_alt_down = false;
      break;
    case 0x1D:
      is_ctrl_down = false;
      break;
    }
    released = 1;
  } else {
    switch (c & 0xFF) {
    case 0x2A:
    case 0x36:
      is_shift_down = true;
      break;
    case 0x38:
      is_alt_down = true;
      break;
    case 0x1D:
      is_ctrl_down = true;
      break;
    }
    released = 0;
  }

  struct key_event ev;
  // An extended code must not reach keyboard_to_ascii(): it would return
  // the keypad key that shares the code.
  u8 code = (c & ~0x80) & 0xFF;
  ev.key = named_key(code, extended);
  if (KEY_NONE != ev.key) {
    ev.c = 0;
  } else if (extended) {
    ev.c = extended_ascii(code);
  } else {
    ev.c = key_set ? (char)keyboard_to_ascii(code, is_shift_down) : 0;
  }
  ev.release = released;
  ev.mode = (u8)((is_shift_down << 0) | (is_alt_down << 1) |
                (is_ctrl_down << 2) | (key_set << 3));
  key_push(ev);
}

static u8 mouse_cycle = 0;
static u8 mouse_bytes[3];
static int mouse_x = 0, mouse_y = 0;
static struct mouse_event previous_mouse_event = {0, 0, 0};

#define MOUSE_EVENT_MAX 32
static struct mouse_event mouse_events[MOUSE_EVENT_MAX];
static size_t mouse_head = 0, mouse_count = 0;
static bool mouse_tail_is_motion = false;

// Only into a tail that is motion itself: merging into a press or release
// would move where it happened.
static void mouse_push(struct mouse_event ev, bool is_motion) {
  if (is_motion && mouse_tail_is_motion && mouse_count > 0) {
    mouse_events[(mouse_head + mouse_count - 1) % MOUSE_EVENT_MAX] = ev;
    return;
  }
  mouse_tail_is_motion = is_motion;
  if (mouse_count == MOUSE_EVENT_MAX) {
    mouse_head = (mouse_head + 1) % MOUSE_EVENT_MAX;
    mouse_count--;
  }
  mouse_events[(mouse_head + mouse_count) % MOUSE_EVENT_MAX] = ev;
  mouse_count++;
}

static bool mouse_pop(struct mouse_event *out) {
  if (0 == mouse_count) {
    return false;
  }
  *out = mouse_events[mouse_head];
  mouse_head = (mouse_head + 1) % MOUSE_EVENT_MAX;
  mouse_count--;
  return true;
}

static void handle_mouse_byte(u8 b) {
  switch (mouse_cycle) {
  case 0:
    mouse_bytes[0] = b;
    if (!(b & (1 << 3))) {
      mouse_cycle = 0;
      break;
    }
    mouse_cycle = 1;
    break;
  case 1:
    mouse_bytes[1] = b;
    mouse_cycle = 2;
    break;
  case 2: {
    mouse_bytes[2] = b;
    int16_t dx = mouse_bytes[1];
    int16_t dy = mouse_bytes[2];
    if (mouse_bytes[0] & (1 << 4)) {
      dx |= 0xFF00;
    }
    if (mouse_bytes[0] & (1 << 5)) {
      dy |= 0xFF00;
    }
    mouse_x += dx;
    mouse_y -= dy;
    if (mouse_x < 0) {
      mouse_x = 0;
    }
    if (mouse_y < 0) {
      mouse_y = 0;
    }

    struct mouse_event e;
    e.buttons = mouse_bytes[0] & 0x7;
    e.x = mouse_x;
    e.y = mouse_y;
    if (e.buttons != previous_mouse_event.buttons ||
        e.x != previous_mouse_event.x || e.y != previous_mouse_event.y) {
      mouse_push(e, e.buttons == previous_mouse_event.buttons);
      previous_mouse_event = e;
    }
    mouse_cycle = 0;
    break;
  }
  }
}

static void ps2_wait_for_write(void) {
  for (int i = 0; i < 1000000; i++) {
    u8 status;
    if (ERROR_SUCCESS != port_in(ps2d_status_port, &status)) {
      return;
    }
    if (!(status & PS2_STATUS_INPUT_FULL)) {
      return;
    }
  }
}

static void ps2_wait_for_read(void) {
  for (int i = 0; i < 1000000; i++) {
    u8 status;
    if (ERROR_SUCCESS != port_in(ps2d_status_port, &status)) {
      return;
    }
    if (status & PS2_STATUS_OUTPUT_FULL) {
      return;
    }
  }
}

static void ps2_command(u8 command) {
  ps2_wait_for_write();
  port_out(ps2d_status_port, command);
}

static u8 ps2_command_call(u8 command) {
  ps2_wait_for_write();
  port_out(ps2d_status_port, command);
  ps2_wait_for_read();
  u8 v = 0;
  port_in(ps2d_data_port, &v);
  return v;
}

// Scancodes and command responses share the untagged output buffer, so a
// late scancode can precede the response; only the expected value tells.
static u8 ps2_command_call_expect(u8 command, u8 expect_a, u8 expect_b) {
  u8 result = 0;
  for (int attempt = 0; attempt < 4; attempt++) {
    result = ps2_command_call(command);
    if (expect_a == result || expect_b == result) {
      break;
    }
  }
  return result;
}

static u8 ps2_mouse_call_arg(u8 command) {
  ps2_wait_for_write();
  port_out(ps2d_status_port, 0xD4);
  ps2_wait_for_write();
  port_out(ps2d_data_port, command);
  ps2_wait_for_read();
  u8 v = 0;
  port_in(ps2d_data_port, &v);
  return v;
}

static u8 read_config(void) {
  ps2_wait_for_write();
  port_out(ps2d_status_port, 0x20);
  ps2_wait_for_read();
  u8 v = 0;
  port_in(ps2d_data_port, &v);
  return v;
}

static void write_config(u8 config) {
  ps2_wait_for_write();
  port_out(ps2d_status_port, 0x60);
  ps2_wait_for_write();
  port_out(ps2d_data_port, config);
}

static bool ps2_controller_init(void) {
  ps2_command(0xAD); // disable port1
  ps2_command(0xA7); // disable port2

  // Drain on the status bit: a scancode in flight when the ports were
  // disabled can land later than any fixed read count covers.
  for (int i = 0; i < 1024; i++) {
    u8 status;
    if (ERROR_SUCCESS != port_in(ps2d_status_port, &status)) {
      break;
    }
    if (!(status & PS2_STATUS_OUTPUT_FULL)) {
      break;
    }
    u8 discard;
    port_in(ps2d_data_port, &discard);
  }

  u8 config = read_config();
  config &= ~(1 << 0);
  config &= ~(1 << 6);
  config &= ~(1 << 4);
  write_config(config);

  // 0x55 passed, 0xFC failed; anything else is stray data worth retrying.
  u8 result = ps2_command_call_expect(0xAA, 0x55, 0xFC); // controller self-test
  if (0x55 != result) {
    LOG("controller self-test failed: expected 0x55 got %02x\n",
           result);
    return false;
  }

  config = read_config();
  bool dual_channel = !(config & (1 << 5));
  if (dual_channel) {
    config &= ~(1 << 1);
    config &= ~(1 << 5);
    write_config(config);
  }

  result = ps2_command_call_expect(0xAB, 0x00, 0x00); // port1 test
  if (0x00 != result) {
    LOG("port1 test failed: expected 0x00 got %02x\n", result);
    return false;
  }
  if (dual_channel) {
    result = ps2_command_call_expect(0xA9, 0x00, 0x00); // port2 test
    if (0x00 != result) {
      LOG("port2 test failed: expected 0x00 got %02x\n", result);
    }
  }

  ps2_mouse_call_arg(0xF6); // set mouse defaults
  ps2_mouse_call_arg(0xF4); // enable mouse data streaming

  ps2_command(0xAE); // enable port1
  ps2_command(0xA8); // enable port2

  config = read_config();
  config |= (1 << 0) | (1 << 6) | (1 << 1);
  write_config(config);

  LOG("controller self-test passed\n");
  return true;
}

// Bounded so a device that never stops talking cannot starve the readers.
#define PS2_DRAIN_MAX 64

static void poll_once(void) {
  for (int i = 0; i < PS2_DRAIN_MAX; i++) {
    u8 status;
    if (ERROR_SUCCESS != port_in(ps2d_status_port, &status)) {
      return;
    }
    if (!(status & PS2_STATUS_OUTPUT_FULL)) {
      return;
    }

    u8 byte;
    if (ERROR_SUCCESS != port_in(ps2d_data_port, &byte)) {
      return;
    }

    if (status & PS2_STATUS_AUX_DATA) {
      handle_mouse_byte(byte);
    } else {
      handle_keyboard_byte(byte);
    }
  }
}

static int keyboard_conn = -1;
static int mouse_conn = -1;

struct parked_read {
  bool parked;
  u64 request_id;
  int reply;
  size_t count;
};
static struct parked_read keyboard_parked, mouse_parked;

static size_t take_events(int connection, void *buf, size_t count) {
  size_t n = 0;
  if (connection == keyboard_conn) {
    struct key_event ev;
    while (n + sizeof(ev) <= count && key_pop(&ev)) {
      memcpy((u8 *)buf + n, &ev, sizeof(ev));
      n += sizeof(ev);
    }
  } else {
    struct mouse_event ev;
    while (n + sizeof(ev) <= count && mouse_pop(&ev)) {
      memcpy((u8 *)buf + n, &ev, sizeof(ev));
      n += sizeof(ev);
    }
  }
  return n;
}

static void answer_parked(int connection, struct parked_read *p) {
  static u8 buf[FS_DATA_MAX];
  if (!p->parked) {
    return;
  }
  size_t n = take_events(connection, buf, p->count);
  if (0 == n) {
    return;
  }
  fs_server_reply(p->request_id, p->reply, ERROR_SUCCESS, buf, n, -1);
  p->parked = false;
}

// An empty queue parks the read until an event arrives.
static err_t ps2d_read(int connection, void *buf, size_t count, size_t offset,
                       size_t *out_len, u64 request_id, int reply) {
  (void)offset;
  struct parked_read *p = connection == keyboard_conn ? &keyboard_parked
                          : connection == mouse_conn  ? &mouse_parked
                                                      : NULL;
  if (!p) {
    return ERROR_INVALID_ARGUMENT;
  }
  size_t event_size = connection == keyboard_conn ? sizeof(struct key_event)
                                                  : sizeof(struct mouse_event);
  *out_len = take_events(connection, buf, count);
  if (0 != *out_len || count < event_size) {
    return ERROR_SUCCESS;
  }
  if (p->parked) {
    fs_server_reply(p->request_id, p->reply, ERROR_SUCCESS, NULL, 0, -1);
  }
  p->parked = true;
  p->request_id = request_id;
  p->reply = reply;
  p->count = count;
  return ERROR_READ_WOULD_BLOCK;
}

static void ps2d_close(int connection) {
  struct parked_read *p = connection == keyboard_conn ? &keyboard_parked
                          : connection == mouse_conn  ? &mouse_parked
                                                      : NULL;
  if (p && p->parked) {
    fs_server_reply(p->request_id, p->reply, ERROR_IPC_CHANNEL_CLOSED, NULL, 0,
                    -1);
    p->parked = false;
  }
}

// Without these ods, only the poll timeout wakes us.
struct ps2_irq {
  int od;
  bool watched;
  bool fired;
};
static struct ps2_irq irqs[2] = {{-1, false, false}, {-1, false, false}};

static void on_irq(int od) {
  for (int i = 0; i < 2; i++) {
    if (irqs[i].od == od) {
      irqs[i].watched = false;
      irqs[i].fired = true;
    }
  }
}

static void irq_watch(void) {
  for (int i = 0; i < 2; i++) {
    if (-1 != irqs[i].od && !irqs[i].watched) {
      irqs[i].watched = fs_server_watch_od(irqs[i].od, on_irq);
    }
  }
}

static void ps2d_poll(void) {
  // Ack before draining: the line is edge-triggered and masked until acked,
  // so a byte arriving mid-drain would otherwise raise no interrupt.
  for (int i = 0; i < 2; i++) {
    if (irqs[i].fired) {
      irqs[i].fired = false;
      UNUSED(sa_irq_ack(irqs[i].od));
    }
  }
  poll_once();
  answer_parked(keyboard_conn, &keyboard_parked);
  answer_parked(mouse_conn, &mouse_parked);
  irq_watch();
}

static const struct fs_server_ops ps2d_ops = {
  .open = NULL,
  .read = ps2d_read,
  .write = NULL,
  .close = ps2d_close,
};

int main(int argc, char **argv) {
  if (argc < 5) {
    printf("usage: %s <keyboard-attach-path> <mouse-attach-path> "
           "<data-port-path> <status-port-path>\n",
           argc > 0 ? argv[0] : "ps2d");
    return 1;
  }

  LOG("started\n");

  if (-1 == mount_table_resolve(argv[1], &keyboard_conn, NULL) ||
      -1 == mount_table_resolve(argv[2], &mouse_conn, NULL) ||
      -1 == mount_table_resolve(argv[3], &ps2d_data_port, NULL) ||
      -1 == mount_table_resolve(argv[4], &ps2d_status_port, NULL)) {
    LOG("one of our expected capabilities isn't in our mount table: %s "
        "(errno %d)\n",
        strerror(errno), errno);
    return 1;
  }

  if (argc >= 7) {
    if (-1 == mount_table_resolve(argv[5], &irqs[0].od, NULL) ||
        -1 == mount_table_resolve(argv[6], &irqs[1].od, NULL)) {
      LOG("no IRQ capabilities, polling only: %s (errno %d)\n",
          strerror(errno), errno);
      irqs[0].od = irqs[1].od = -1;
    }
  }

  if (!ps2_controller_init()) {
    return 1;
  }

  LOG("serving '%s' and '%s'\n", argv[1], argv[2]);

  int server_channels[] = {keyboard_conn, mouse_conn};
  irq_watch();
  fs_server_run(server_channels, 2, &ps2d_ops, ps2d_poll);
}
