// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/inputproto.h>
#include <sys/irq.h>
#include <typedefs.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"
#include "../libpci/pci_client.h"
#include "../libvirtio/virtio.h"

#define LOG(fmt, ...) logmsg("virtio_inputd", fmt, ##__VA_ARGS__)

// The device speaks Linux evdev: these are its event types and codes.
#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_REL 0x02
#define EV_ABS 0x03
#define SYN_REPORT 0
#define REL_X 0
#define REL_Y 1
#define REL_WHEEL 8
#define KEY_ESC 1
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#define BTN_MIDDLE 0x112

struct virtio_input_event {
  le16 type;
  le16 code;
  le32 value;
};
_Static_assert(8 == sizeof(struct virtio_input_event), "");

#define VIRTIO_INPUT_CFG_ID_NAME 0x01
#define VIRTIO_INPUT_CFG_EV_BITS 0x11

// What the device answers is in `u`, `size` bytes of it, once the driver has
// written `select` and `subsel`.
struct virtio_input_config {
  u8 select;
  u8 subsel;
  u8 size;
  u8 reserved[5];
  u8 u[128];
};

// A bitmap answer covers at most this many codes.
#define CFG_BITS (8 * sizeof(((struct virtio_input_config *)0)->u))

static struct pci_device device;
static struct virtio_ctx v_ctx;
// Queue 0. Queue 1, the status queue, carries LED state to the device and is
// never set up.
static struct virtq_ctx eventq;

static void cfg_write8(size_t offset, u8 value) {
  ((volatile u8 *)v_ctx.device_cfg)[offset] = value;
}

// The device's answer to select/subsel into out, CFG_BITS / 8 bytes zeroed
// past what it gave. The answer's size.
static u8 cfg_query(u8 select, u8 subsel, u8 out[CFG_BITS / 8]) {
  cfg_write8(offsetof(struct virtio_input_config, select), select);
  cfg_write8(offsetof(struct virtio_input_config, subsel), subsel);
  u8 size;
  virtio_read_device_cfg(&v_ctx, offsetof(struct virtio_input_config, size),
                         &size, sizeof(size));
  if (size > CFG_BITS / 8) {
    LOG("config select %02x/%02x answered %u bytes\n", select, subsel, size);
    virtio_device_fault(&v_ctx);
  }
  memset(out, 0, CFG_BITS / 8);
  virtio_read_device_cfg(&v_ctx, offsetof(struct virtio_input_config, u), out,
                         size);
  return size;
}

static bool bit_set(const u8 *bitmap, size_t bit) {
  return bitmap[bit / 8] & (1 << (bit % 8));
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

// What the device can report, from its EV_BITS.
static bool has_keys;
static bool has_pointer;

// The keys held now: a press of one of them is the key repeating.
static bool key_down[CFG_BITS];

// The frame being built until SYN_REPORT ends it.
static i32 frame_dx, frame_dy, frame_wheel;
static u8 frame_buttons;
// The buttons of the last frame that went out.
static u8 mouse_buttons;

static u8 button_bit(u16 code) {
  switch (code) {
  case BTN_LEFT:
    return INPUT_MOUSE_LEFT;
  case BTN_RIGHT:
    return INPUT_MOUSE_RIGHT;
  case BTN_MIDDLE:
    return INPUT_MOUSE_MIDDLE;
  default:
    return 0;
  }
}

static void handle_key(u16 code, u32 value) {
  if (code >= CFG_BITS) {
    LOG("key code %u is past any the device can announce\n", code);
    virtio_device_fault(&v_ctx);
  }
  u8 bit = button_bit(code);
  if (0 != bit) {
    if (0 == value) {
      frame_buttons &= ~bit;
    } else {
      frame_buttons |= bit;
    }
    return;
  }
  // BTN_SIDE, BTN_EXTRA and the other buttons have no INPUT_MOUSE_*.
  if (code >= 0x100 && code < 0x160) {
    return;
  }
  struct input_key ev = {.code = code};
  if (0 == value) {
    ev.value = INPUT_KEY_RELEASED;
    key_down[code] = false;
  } else if (2 == value || key_down[code]) {
    ev.value = INPUT_KEY_REPEATED;
  } else {
    ev.value = INPUT_KEY_PRESSED;
    key_down[code] = true;
  }
  key_push(ev);
}

static void handle_frame_end(void) {
  struct input_mouse e = {.dx = frame_dx, .dy = frame_dy, .wheel = frame_wheel};
  e.buttons = frame_buttons;
  frame_dx = 0;
  frame_dy = 0;
  frame_wheel = 0;
  bool is_motion = e.buttons == mouse_buttons;
  if (is_motion && 0 == e.dx && 0 == e.dy && 0 == e.wheel) {
    return;
  }
  mouse_push(e, is_motion);
  mouse_buttons = e.buttons;
}

static void handle_event(const struct virtio_input_event *ev) {
  switch (ev->type) {
  case EV_SYN:
    if (SYN_REPORT == ev->code) {
      handle_frame_end();
    }
    break;
  case EV_KEY:
    handle_key(ev->code, ev->value);
    break;
  case EV_REL:
    // REL_HWHEEL and the rest have no field in struct input_mouse.
    switch (ev->code) {
    case REL_X:
      frame_dx += (i32)ev->value;
      break;
    case REL_Y:
      frame_dy += (i32)ev->value;
      break;
    case REL_WHEEL:
      // Positive away from the user.
      frame_wheel -= (i32)ev->value;
      break;
    default:
      break;
    }
    break;
  default:
    break;
  }
}

// Buffers handed back since the device was last kicked.
static size_t unannounced;

// Every event the device has put in the queue, each buffer handed back.
static void drain_events(void) {
  u16 id;
  u8 *p;
  u32 len;
  for (; virtq_get_used(&eventq, &id, &p, &len);) {
    if (sizeof(struct virtio_input_event) != len) {
      LOG("device used %u bytes for an event of %u\n", len,
          (unsigned)sizeof(struct virtio_input_event));
      virtio_device_fault(&v_ctx);
    }
    struct virtio_input_event ev;
    memcpy(&ev, p, sizeof(ev));
    handle_event(&ev);
    virtq_push(&eventq, id);
    unannounced++;
  }
  // A kick traps out of the guest, which costs more than the events it is
  // for. Kicked once half the ring is back, the device knows of the other
  // half at all times.
  if (unannounced < eventq.queue_size / 2) {
    return;
  }
  unannounced = 0;
  virtq_kick(&eventq);
}

struct stream {
  // Our end of the channel the reader's requests arrive on, -1 when the
  // device has nothing for it.
  int od;
  size_t event_size;
  // A read waiting on an empty queue, NULL for none.
  struct fs_server_request *parked;
};
static struct stream keyboard = {-1, sizeof(struct input_key), NULL};
static struct stream mouse = {-1, sizeof(struct input_mouse), NULL};

static struct stream *stream_of(int connection) {
  if (connection == keyboard.od) {
    return &keyboard;
  }
  if (connection == mouse.od) {
    return &mouse;
  }
  return NULL;
}

static size_t take_events(struct stream *s, void *buf, size_t count) {
  size_t n = 0;
  if (s == &keyboard) {
    struct input_key ev;
    for (; n + sizeof(ev) <= count;) {
      if (!key_pop(&ev)) {
        break;
      }
      memcpy((u8 *)buf + n, &ev, sizeof(ev));
      n += sizeof(ev);
    }
    return n;
  }
  struct input_mouse ev;
  for (; n + sizeof(ev) <= count;) {
    if (!mouse_pop(&ev)) {
      break;
    }
    memcpy((u8 *)buf + n, &ev, sizeof(ev));
    n += sizeof(ev);
  }
  return n;
}

// Queued events into r's answer, 0 when there were none. Into the client's
// buffer when it named one, else into ours.
static size_t take_into(struct stream *s, struct fs_server_request *r) {
  static u8 bytes[FS_DATA_MAX];
  if (!r->buf) {
    r->buf = bytes;
  }
  return take_events(s, r->buf, r->count);
}

static void answer_parked(struct stream *s) {
  if (!s->parked) {
    return;
  }
  size_t n = take_into(s, s->parked);
  if (0 == n) {
    return;
  }
  s->parked->length = n;
  fs_server_complete(s->parked, ERROR_SUCCESS);
  s->parked = NULL;
}

// An empty queue parks the read until an event arrives.
static err_t virtio_inputd_read(struct fs_server_request *r) {
  struct stream *s = stream_of(r->connection);
  if (!s) {
    return ERROR_INVALID_ARGUMENT;
  }
  r->length = take_into(s, r);
  if (0 != r->length || r->count < s->event_size) {
    return ERROR_SUCCESS;
  }
  if (s->parked) {
    fs_server_complete(s->parked, ERROR_SUCCESS);
  }
  s->parked = r;
  return ERROR_COMPLETES_LATER;
}

static void virtio_inputd_close(int connection) {
  struct stream *s = stream_of(connection);
  if (!s) {
    return;
  }
  if (!s->parked) {
    return;
  }
  fs_server_complete(s->parked, ERROR_IPC_CHANNEL_CLOSED);
  s->parked = NULL;
}

static void deliver(void) {
  drain_events();
  answer_parked(&keyboard);
  answer_parked(&mouse);
}

static void virtio_inputd_on_irq(int od) {
  (void)od;
  // Before the ISR read: the watch is one-shot, and an interrupt that arrives
  // with no listener is lost.
  pci_irq_arm(&device, virtio_inputd_on_irq);
  // Read-to-clear, which deasserts INTx; an event used after this raises it
  // again.
  (void)*v_ctx.isr_reg;
  deliver();
  (void)pci_irq_ack(&device);
}

static void virtio_inputd_on_msi(int od) {
  pci_irq_watch(od, virtio_inputd_on_msi);
  // Before the drain: a message raised between the drain and the ack is lost.
  (void)sa_irq_ack(od);
  deliver();
}

// The eventq's MSI-X interrupt, or -1 for INTx.
static int event_irq = -1;
#define VIRTIO_INPUTD_EVENT_ENTRY 0

static const struct fs_server_ops virtio_inputd_ops = {
    .open = NULL,
    .read = virtio_inputd_read,
    .write = NULL,
    .close = virtio_inputd_close,
};

// has_keys and has_pointer from what the device says it reports.
static void probe(void) {
  u8 bits[CFG_BITS / 8];
  char name[CFG_BITS / 8 + 1];
  u8 size = cfg_query(VIRTIO_INPUT_CFG_ID_NAME, 0, (u8 *)name);
  name[size] = '\0';

  cfg_query(VIRTIO_INPUT_CFG_EV_BITS, EV_KEY, bits);
  // A keyboard has escape, a mouse only buttons.
  has_keys = bit_set(bits, KEY_ESC);
  bool has_buttons = bit_set(bits, BTN_LEFT);

  cfg_query(VIRTIO_INPUT_CFG_EV_BITS, EV_REL, bits);
  has_pointer = has_buttons && bit_set(bits, REL_X) && bit_set(bits, REL_Y);

  cfg_query(VIRTIO_INPUT_CFG_EV_BITS, EV_ABS, bits);
  bool has_abs = false;
  for (size_t i = 0; i < sizeof(bits); i++) {
    if (0 != bits[i]) {
      has_abs = true;
    }
  }
  LOG("'%s':%s%s%s\n", name, has_keys ? " keys" : "",
      has_pointer ? " pointer" : "", has_abs ? " absolute (not served)" : "");
}

int main(int argc, char **argv) {
  if (argc < 3) {
    LOG("usage: virtio_inputd <pci-path> <input-path>\n");
    return 1;
  }

  err_t e;
  if (ERROR_SUCCESS != (e = pci_open(&device, argv[1]))) {
    LOG("'%s' not in our mount table: %s (%d)\n", argv[1], error_name(e), e);
    return 1;
  }
  if (!virtio_init(&v_ctx, &device)) {
    LOG("virtio_init failed\n");
    return 1;
  }
  // virtio-input defines no feature bits.
  u64 features;
  if (!virtio_negotiate(&v_ctx, 0, 0, &features)) {
    return 1;
  }
  probe();
  if (!has_keys) {
    if (!has_pointer) {
      LOG("nothing this driver serves\n");
      return 1;
    }
  }

  e = pci_open_msi(&device, VIRTIO_INPUTD_EVENT_ENTRY, &event_irq);
  if (ERROR_SUCCESS == e) {
    // MSI-X is on from here, which turns INTx off: no falling back.
    if (!virtq_set_msix_entry(&v_ctx, 0, VIRTIO_INPUTD_EVENT_ENTRY)) {
      LOG("device refused MSI-X entry %d for the eventq\n",
          VIRTIO_INPUTD_EVENT_ENTRY);
      return 1;
    }
  } else if (ERROR_OPERATION_NOT_SUPPORTED != e) {
    LOG("pci_open_msi failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  if (ERROR_SUCCESS !=
      (e = virtq_init(&v_ctx, 0, &eventq, sizeof(struct virtio_input_event),
                      VIRTQ_DESC_F_WRITE))) {
    LOG("eventq init failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  for (u16 id; virtq_pop_free(&eventq, &id);) {
    virtq_push(&eventq, id);
  }
  // Events arrive only when someone touches the device, and the queue has to
  // be drained for more to come: interrupts stay on.
  virtq_set_interrupts(&eventq, true);

  if (-1 == event_irq) {
    if (ERROR_SUCCESS != (e = pci_open_interrupt(&device, NULL))) {
      LOG("failed to subscribe to interrupt: %s (%d)\n", error_name(e), e);
      return 1;
    }
  }

  int input;
  if (-1 == mount_table_resolve(argv[2], &input, NULL)) {
    LOG("'%s' not in our mount table\n", argv[2]);
    return 1;
  }
  int server_channels[2];
  size_t n_channels = 0;
  // The compositor gets the writer of each new channel and reads events from
  // it; we serve the reader.
  if (has_keys) {
    struct input_announce a = {.kind = INPUT_SOURCE_KEYBOARD};
    if (ERROR_SUCCESS != (e = sa_ipc_call(input, &a, sizeof(a), NULL, 0,
                                          &keyboard.od, TIMEOUT_IPC_DEFAULT))) {
      LOG("announcing the keyboard failed: %s (%d)\n", error_name(e), e);
      return 1;
    }
    server_channels[n_channels++] = keyboard.od;
  }
  if (has_pointer) {
    struct input_announce a = {.kind = INPUT_SOURCE_MOUSE};
    if (ERROR_SUCCESS != (e = sa_ipc_call(input, &a, sizeof(a), NULL, 0,
                                          &mouse.od, TIMEOUT_IPC_DEFAULT))) {
      LOG("announcing the mouse failed: %s (%d)\n", error_name(e), e);
      return 1;
    }
    server_channels[n_channels++] = mouse.od;
  }
  sa_close(input);

  virtio_driver_ok(&v_ctx);
  virtq_kick(&eventq);

  // Registers the first watch, so fs_server_run() needs no poll callback.
  if (-1 != event_irq) {
    pci_irq_watch(event_irq, virtio_inputd_on_msi);
  } else {
    pci_irq_arm(&device, virtio_inputd_on_irq);
  }

  fs_server_set_own_output(FS_OP_READ);
  fs_server_run(server_channels, n_channels, &virtio_inputd_ops, NULL);
}
