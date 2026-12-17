// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/inputproto.h>
#include <sys/io_port.h>
#include <sys/irq.h>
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

// The Linux input event code of the key with this set-1 scancode. 0 for a
// code that names no key.
static u16 key_code(u8 code, bool extended) {
  // Linux numbered its codes after set 1.
  if (!extended) {
    return code;
  }
  // 0xE0 prefixes the post-XT keys, whose codes collide with older ones: E0
  // 48 is the up arrow, a bare 48 is keypad 8.
  switch (code) {
  case 0x1C:
    return 96; // keypad Enter
  case 0x1D:
    return 97; // right ctrl
  case 0x35:
    return 98; // keypad /
  case 0x37:
    return 99; // print screen
  case 0x38:
    return 100; // right alt
  case 0x47:
    return 102; // home
  case 0x48:
    return 103; // up
  case 0x49:
    return 104; // page up
  case 0x4B:
    return 105; // left
  case 0x4D:
    return 106; // right
  case 0x4F:
    return 107; // end
  case 0x50:
    return 108; // down
  case 0x51:
    return 109; // page down
  case 0x52:
    return 110; // insert
  case 0x53:
    return 111; // delete
  case 0x5B:
    return 125; // left super
  case 0x5C:
    return 126; // right super
  case 0x5D:
    return 127; // menu
  // Among the rest: E0 2A and E0 36, shifts the keyboard makes up around
  // some of the keys above.
  default:
    return 0;
  }
}

#define KEY_EVENT_MAX 128
static struct input_key key_events[KEY_EVENT_MAX];
static size_t key_head = 0, key_count = 0;

static void key_push(struct input_key ev) {
  if (key_count == KEY_EVENT_MAX) {
    key_head = (key_head + 1) % KEY_EVENT_MAX;
    key_count--;
  }
  key_events[(key_head + key_count) % KEY_EVENT_MAX] = ev;
  key_count++;
}

static bool key_pop(struct input_key *out) {
  if (0 == key_count) {
    return false;
  }
  *out = key_events[key_head];
  key_head = (key_head + 1) % KEY_EVENT_MAX;
  key_count--;
  return true;
}

// The keys held now, by key_code(): a make code for one of them is the
// keyboard repeating it.
static bool key_down[128];
static bool extended_pending = false;

static void handle_keyboard_byte(u8 c) {
  if (0xE0 == c) {
    extended_pending = true;
    return;
  }
  bool extended = extended_pending;
  extended_pending = false;

  u16 code = key_code(c & 0x7F, extended);
  if (0 == code) {
    return;
  }
  struct input_key ev = {.code = code};
  // Bit 7 set is the break code: the key went up.
  if (c & 0x80) {
    ev.value = INPUT_KEY_RELEASED;
    key_down[code] = false;
  } else if (key_down[code]) {
    ev.value = INPUT_KEY_REPEATED;
  } else {
    ev.value = INPUT_KEY_PRESSED;
    key_down[code] = true;
  }
  key_push(ev);
}

static u8 mouse_cycle = 0;
static u8 mouse_bytes[4];
static u8 mouse_buttons;
// 4 with the IntelliMouse wheel.
static u8 mouse_packet_size = 3;

#define MOUSE_EVENT_MAX 32
static struct input_mouse mouse_events[MOUSE_EVENT_MAX];
static size_t mouse_head = 0, mouse_count = 0;
static bool mouse_tail_is_motion = false;

// Movement adds to the newest event while that is movement itself: added to
// a press or release it would move where that happened.
static void mouse_push(struct input_mouse ev, bool is_motion) {
  if (is_motion && mouse_tail_is_motion && mouse_count > 0) {
    struct input_mouse *tail =
        &mouse_events[(mouse_head + mouse_count - 1) % MOUSE_EVENT_MAX];
    tail->dx += ev.dx;
    tail->dy += ev.dy;
    tail->wheel += ev.wheel;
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

static bool mouse_pop(struct input_mouse *out) {
  if (0 == mouse_count) {
    return false;
  }
  *out = mouse_events[mouse_head];
  mouse_head = (mouse_head + 1) % MOUSE_EVENT_MAX;
  mouse_count--;
  return true;
}

static void handle_mouse_packet(void) {
  int16_t dx = mouse_bytes[1];
  int16_t dy = mouse_bytes[2];
  if (mouse_bytes[0] & (1 << 4)) {
    dx |= 0xFF00;
  }
  if (mouse_bytes[0] & (1 << 5)) {
    dy |= 0xFF00;
  }
  // The packet's y grows upwards.
  struct input_mouse e = {.dx = dx, .dy = -dy};
  if (4 == mouse_packet_size) {
    e.wheel = (i8)mouse_bytes[3];
  }
  // Bits 0 to 2 are left, right and middle, as INPUT_MOUSE_* are.
  e.buttons = mouse_bytes[0] & 0x7;
  bool is_motion = e.buttons == mouse_buttons;
  if (is_motion && 0 == e.dx && 0 == e.dy && 0 == e.wheel) {
    return;
  }
  mouse_push(e, is_motion);
  mouse_buttons = e.buttons;
}

static void handle_mouse_byte(u8 b) {
  // Bit 3 of the first byte is always set: a byte without it is not the
  // start of a packet.
  if (0 == mouse_cycle && !(b & (1 << 3))) {
    return;
  }
  mouse_bytes[mouse_cycle] = b;
  mouse_cycle++;
  if (mouse_cycle < mouse_packet_size) {
    return;
  }
  mouse_cycle = 0;
  handle_mouse_packet();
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

static u8 ps2_read(void) {
  ps2_wait_for_read();
  u8 v = 0;
  port_in(ps2d_data_port, &v);
  return v;
}

static void ps2_mouse_set_rate(u8 samples_per_second) {
  ps2_mouse_call_arg(0xF3); // set sample rate
  ps2_mouse_call_arg(samples_per_second);
}

// Sets mouse_packet_size from the mouse's ID. False for an ID whose packets
// we do not know.
static bool ps2_mouse_detect_wheel(void) {
  // The IntelliMouse knock: a mouse with a wheel then answers Get ID with 3.
  ps2_mouse_set_rate(200);
  ps2_mouse_set_rate(100);
  ps2_mouse_set_rate(80);
  ps2_mouse_call_arg(0xF2); // get ID
  u8 id = ps2_read();
  // Back to the rate 0xF6 set.
  ps2_mouse_set_rate(100);
  switch (id) {
  case 0x00:
    mouse_packet_size = 3;
    LOG("mouse has no wheel\n");
    return true;
  case 0x03:
    mouse_packet_size = 4;
    LOG("mouse has a wheel\n");
    return true;
  default:
    LOG("mouse answered Get ID with %02x, an ID we do not know\n", id);
    return false;
  }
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
    LOG("controller self-test failed: expected 0x55 got %02x\n", result);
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
  // A mouse whose packets we cannot read is left silent.
  if (ps2_mouse_detect_wheel()) {
    ps2_mouse_call_arg(0xF4); // enable mouse data streaming
  }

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

// A read waiting on an empty queue, NULL for none.
static struct fs_server_request *keyboard_parked, *mouse_parked;

static struct fs_server_request **parked_slot(int connection) {
  if (connection == keyboard_conn) {
    return &keyboard_parked;
  }
  if (connection == mouse_conn) {
    return &mouse_parked;
  }
  return NULL;
}

static size_t take_events(int connection, void *buf, size_t count) {
  size_t n = 0;
  if (connection == keyboard_conn) {
    struct input_key ev;
    while (n + sizeof(ev) <= count && key_pop(&ev)) {
      memcpy((u8 *)buf + n, &ev, sizeof(ev));
      n += sizeof(ev);
    }
  } else {
    struct input_mouse ev;
    while (n + sizeof(ev) <= count && mouse_pop(&ev)) {
      memcpy((u8 *)buf + n, &ev, sizeof(ev));
      n += sizeof(ev);
    }
  }
  return n;
}

// Queued events into r's answer, 0 when there were none. Into the client's
// buffer when it named one, else into ours.
static size_t take_into(struct fs_server_request *r) {
  static u8 bytes[FS_DATA_MAX];
  if (!r->buf) {
    r->buf = bytes;
  }
  return take_events(r->connection, r->buf, r->count);
}

static void answer_parked(struct fs_server_request **p) {
  if (!*p) {
    return;
  }
  size_t n = take_into(*p);
  if (0 == n) {
    return;
  }
  (*p)->length = n;
  fs_server_complete(*p, ERROR_SUCCESS);
  *p = NULL;
}

// An empty queue parks the read until an event arrives.
static err_t ps2d_read(struct fs_server_request *r) {
  struct fs_server_request **p = parked_slot(r->connection);
  if (!p) {
    return ERROR_INVALID_ARGUMENT;
  }
  size_t event_size = r->connection == keyboard_conn
                          ? sizeof(struct input_key)
                          : sizeof(struct input_mouse);
  r->length = take_into(r);
  if (0 != r->length || r->count < event_size) {
    return ERROR_SUCCESS;
  }
  if (*p) {
    fs_server_complete(*p, ERROR_SUCCESS);
  }
  *p = r;
  return ERROR_COMPLETES_LATER;
}

static void ps2d_close(int connection) {
  struct fs_server_request **p = parked_slot(connection);
  if (!p) {
    return;
  }
  if (!*p) {
    return;
  }
  fs_server_complete(*p, ERROR_IPC_CHANNEL_CLOSED);
  *p = NULL;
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
  // Ack before draining: the ack clears the pending interrupt, so one raised
  // by a byte arriving mid-drain would otherwise be lost.
  for (int i = 0; i < 2; i++) {
    if (irqs[i].fired) {
      irqs[i].fired = false;
      UNUSED(sa_irq_ack(irqs[i].od));
    }
  }
  poll_once();
  answer_parked(&keyboard_parked);
  answer_parked(&mouse_parked);
  irq_watch();
}

static const struct fs_server_ops ps2d_ops = {
    .open = NULL,
    .read = ps2d_read,
    .write = NULL,
    .close = ps2d_close,
};

int main(int argc, char **argv) {
  if (argc < 4) {
    printf("usage: %s <input-path> <data-port-path> <status-port-path> "
           "[<keyboard-irq-path> <mouse-irq-path>]\n",
           argc > 0 ? argv[0] : "ps2d");
    return 1;
  }

  LOG("started\n");

  int input;
  if (-1 == mount_table_resolve(argv[1], &input, NULL)) {
    LOG("'%s' not in our mount table\n", argv[1]);
    return 1;
  }
  if (-1 == mount_table_resolve(argv[2], &ps2d_data_port, NULL)) {
    LOG("'%s' not in our mount table\n", argv[2]);
    return 1;
  }
  if (-1 == mount_table_resolve(argv[3], &ps2d_status_port, NULL)) {
    LOG("'%s' not in our mount table\n", argv[3]);
    return 1;
  }

  if (argc >= 6) {
    if (-1 == mount_table_resolve(argv[4], &irqs[0].od, NULL) ||
        -1 == mount_table_resolve(argv[5], &irqs[1].od, NULL)) {
      LOG("no IRQ capabilities, polling only: %s (errno %d)\n", strerror(errno),
          errno);
      irqs[0].od = irqs[1].od = -1;
    }
  }

  if (!ps2_controller_init()) {
    return 1;
  }

  // The compositor gets the writer of each new channel and reads events from
  // it; we serve the reader.
  err_t e;
  struct input_announce keyboard = {.kind = INPUT_SOURCE_KEYBOARD};
  if (ERROR_SUCCESS !=
      (e = sa_ipc_call(input, &keyboard, sizeof(keyboard), NULL, 0,
                       &keyboard_conn, TIMEOUT_IPC_DEFAULT))) {
    LOG("announcing the keyboard failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  struct input_announce mouse = {.kind = INPUT_SOURCE_MOUSE};
  if (ERROR_SUCCESS != (e = sa_ipc_call(input, &mouse, sizeof(mouse), NULL, 0,
                                        &mouse_conn, TIMEOUT_IPC_DEFAULT))) {
    LOG("announcing the mouse failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  sa_close(input);
  LOG("announced a keyboard and a mouse on '%s'\n", argv[1]);

  int server_channels[] = {keyboard_conn, mouse_conn};
  irq_watch();
  fs_server_set_own_output(FS_OP_READ);
  if (!fs_server_init(server_channels, 2, &ps2d_ops)) {
    return 1;
  }
  for (;;) {
    fs_server_wait(-1 == irqs[0].od ? 10 : -1);
    fs_server_dispatch();
    ps2d_poll();
  }
}
