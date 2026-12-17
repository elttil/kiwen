// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <assert.h>
#include <errno.h>
#include <log.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/tsc.h>
#include <sys/uptime.h>
#include <unistd.h>
#include <wayland-client.h>

#include "gfx_client.h"
#include "xdg-shell-client-protocol.h"

#define LOG(fmt, ...) logmsg("libgfx", fmt, ##__VA_ARGS__)

// wl_surface.damage_buffer needs version 4.
#define WL_COMPOSITOR_VERSION 4
#define WL_SHM_VERSION 1
#define XDG_WM_BASE_VERSION 1
#define WL_SEAT_VERSION 5

// For a configure that leaves the size to the client.
#define GFX_DEFAULT_WIDTH 640
#define GFX_DEFAULT_HEIGHT 480

#define GFX_MAX_OPEN_WINDOWS 8

// Linux input event codes, as wl_keyboard.key carries them.
#define CODE_LEFTCTRL 29
#define CODE_LEFTSHIFT 42
#define CODE_RIGHTSHIFT 54
#define CODE_LEFTALT 56
#define CODE_F1 59
#define CODE_F10 68
#define CODE_F11 87
#define CODE_F12 88
#define CODE_KPENTER 96
#define CODE_RIGHTCTRL 97
#define CODE_KPSLASH 98
#define CODE_RIGHTALT 100
#define CODE_HOME 102
#define CODE_UP 103
#define CODE_PAGEUP 104
#define CODE_LEFT 105
#define CODE_RIGHT 106
#define CODE_END 107
#define CODE_DOWN 108
#define CODE_PAGEDOWN 109
#define CODE_INSERT 110
#define CODE_DELETE 111

// Linux input event codes, as wl_pointer.button carries them.
#define CODE_BTN_LEFT 0x110
#define CODE_BTN_RIGHT 0x111
#define CODE_BTN_MIDDLE 0x112

// struct mouse_event's buttons.
#define MOUSE_LEFT (1u << 0)
#define MOUSE_RIGHT (1u << 1)
#define MOUSE_MIDDLE (1u << 2)

#define MOD_LEFT_SHIFT (1u << 0)
#define MOD_RIGHT_SHIFT (1u << 1)
#define MOD_LEFT_CTRL (1u << 2)
#define MOD_RIGHT_CTRL (1u << 3)
#define MOD_LEFT_ALT (1u << 4)
#define MOD_RIGHT_ALT (1u << 5)
#define MOD_SHIFT (MOD_LEFT_SHIFT | MOD_RIGHT_SHIFT)
#define MOD_CTRL (MOD_LEFT_CTRL | MOD_RIGHT_CTRL)
#define MOD_ALT (MOD_LEFT_ALT | MOD_RIGHT_ALT)

// US layout, indexed by key code. 0 is no character.
static const u8 ascii_table[] = {
    0,   '\x1B', '1', '2',  '3',  '4', '5', '6',  '7', '8', '9', '0',
    '-', '=',    8,   '\t', 'q',  'w', 'e', 'r',  't', 'y', 'u', 'i',
    'o', 'p',    '[', ']',  '\n', 0,   'a', 's',  'd', 'f', 'g', 'h',
    'j', 'k',    'l', ';',  '\'', '`', 0,   '\\', 'z', 'x', 'c', 'v',
    'b', 'n',    'm', ',',  '.',  '/', 0,   0,    0,   ' ',
};

static const u8 capital_ascii_table[] = {
    0,   '\x1B', '!', '@',  '#',  '$', '%', '^', '&', '*', '(', ')',
    '_', '+',    8,   '\t', 'Q',  'W', 'E', 'R', 'T', 'Y', 'U', 'I',
    'O', 'P',    '{', '}',  '\n', 0,   'A', 'S', 'D', 'F', 'G', 'H',
    'J', 'K',    'L', ':',  '\"', '~', 0,   '|', 'Z', 'X', 'C', 'V',
    'B', 'N',    'M', '<',  '>',  '?', 0,   0,   0,   ' ',
};
_Static_assert(sizeof(ascii_table) == sizeof(capital_ascii_table),
               "the key tables cover the same codes");

static struct wl_display *display;
static struct wl_registry *registry;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static struct wl_seat *seat;         // NULL when the compositor has none
static struct wl_keyboard *keyboard; // NULL while the seat has no keyboard
static struct wl_pointer *pointer;   // NULL while the seat has no pointer
// Set once the connection has failed; nothing is read or sent after it.
static bool lost;

static struct gfx_window *open_windows[GFX_MAX_OPEN_WINDOWS];

static struct gfx_window *key_focus; // the window that has the keyboard
static u32 held_modifiers;           // MOD_*
// From wl_keyboard.repeat_info. A rate of 0 repeats nothing.
static i32 repeat_rate;
static i32 repeat_delay_ms;
static bool repeating;
static u32 repeat_code;
static u64 repeat_due_ms;

static struct gfx_window *pointer_focus; // the window the pointer is over
static i32 pointer_x, pointer_y;         // in pointer_focus
static u8 pointer_buttons;               // MOUSE_* held, as far as it knows

static void connection_lost(void) {
  if (lost) {
    return;
  }
  lost = true;
  LOG("lost the compositor: %s (errno %d)\n",
      strerror(wl_display_get_error(display)), wl_display_get_error(display));
  for (int i = 0; i < GFX_MAX_OPEN_WINDOWS; i++) {
    if (open_windows[i]) {
      open_windows[i]->should_close = true;
    }
  }
}

static void flush(void) {
  if (lost) {
    return;
  }
  if (-1 == wl_display_flush(display)) {
    connection_lost();
  }
}

static u32 modifier_of(u32 code) {
  switch (code) {
  case CODE_LEFTSHIFT:
    return MOD_LEFT_SHIFT;
  case CODE_RIGHTSHIFT:
    return MOD_RIGHT_SHIFT;
  case CODE_LEFTCTRL:
    return MOD_LEFT_CTRL;
  case CODE_RIGHTCTRL:
    return MOD_RIGHT_CTRL;
  case CODE_LEFTALT:
    return MOD_LEFT_ALT;
  case CODE_RIGHTALT:
    return MOD_RIGHT_ALT;
  }
  return 0;
}

static u8 named_key(u32 code) {
  if (code >= CODE_F1 && code <= CODE_F10) {
    return (u8)(KEY_F1 + (code - CODE_F1));
  }
  switch (code) {
  case CODE_F11:
    return KEY_F1 + 10;
  case CODE_F12:
    return KEY_F1 + 11;
  case CODE_HOME:
    return KEY_HOME;
  case CODE_UP:
    return KEY_UP;
  case CODE_PAGEUP:
    return KEY_PAGE_UP;
  case CODE_LEFT:
    return KEY_LEFT;
  case CODE_RIGHT:
    return KEY_RIGHT;
  case CODE_END:
    return KEY_END;
  case CODE_DOWN:
    return KEY_DOWN;
  case CODE_PAGEDOWN:
    return KEY_PAGE_DOWN;
  case CODE_INSERT:
    return KEY_INSERT;
  case CODE_DELETE:
    return KEY_DELETE;
  }
  return KEY_NONE;
}

static char key_char(u32 code, bool shift) {
  if (code < sizeof(ascii_table)) {
    return (char)(shift ? capital_ascii_table[code] : ascii_table[code]);
  }
  switch (code) {
  case CODE_KPENTER:
    return '\n';
  case CODE_KPSLASH:
    return '/';
  }
  return 0;
}

static struct key_event key_translate(u32 code, bool released) {
  bool shift = 0 != (held_modifiers & MOD_SHIFT);
  bool alt = 0 != (held_modifiers & MOD_ALT);
  bool ctrl = 0 != (held_modifiers & MOD_CTRL);
  bool key_set = 0 == modifier_of(code);
  struct key_event ev;
  ev.key = named_key(code);
  ev.c = KEY_NONE == ev.key ? key_char(code, shift) : 0;
  ev.release = released ? 1 : 0;
  ev.mode = (u8)((shift << 0) | (alt << 1) | (ctrl << 2) | (key_set << 3));
  return ev;
}

// The oldest key goes when the queue is full.
static void key_push(struct gfx_window *w, struct key_event ev) {
  if (!w->want_keyboard) {
    return;
  }
  if (GFX_KEY_QUEUE_MAX == w->key_count) {
    w->key_head = (w->key_head + 1) % GFX_KEY_QUEUE_MAX;
    w->key_count--;
  }
  w->keys[(w->key_head + w->key_count) % GFX_KEY_QUEUE_MAX] = ev;
  w->key_count++;
}

static u64 repeat_interval_ms(void) {
  return 1000 / (u64)repeat_rate;
}

static void repeat_tick(void) {
  if (!repeating) {
    return;
  }
  u64 now = uptime_ms();
  if (now < repeat_due_ms) {
    return;
  }
  key_push(key_focus, key_translate(repeat_code, false));
  repeat_due_ms += repeat_interval_ms();
  if (repeat_due_ms <= now) {
    repeat_due_ms = now + repeat_interval_ms();
  }
}

static void keyboard_keymap(void *data, struct wl_keyboard *from,
                            uint32_t format, int32_t fd, uint32_t size) {
  (void)data;
  (void)from;
  (void)format;
  (void)size;
  // A key is known by its code alone.
  sa_close(fd);
}

static void keyboard_enter(void *data, struct wl_keyboard *from,
                           uint32_t serial, struct wl_surface *entered,
                           struct wl_array *keys) {
  (void)data;
  (void)from;
  (void)serial;
  (void)keys;
  // NULL for a surface this side has already destroyed.
  if (!entered) {
    return;
  }
  struct gfx_window *w = wl_surface_get_user_data(entered);
  assert(w);
  w->focused = true;
  key_focus = w;
  held_modifiers = 0;
  repeating = false;
}

static void keyboard_leave(void *data, struct wl_keyboard *from,
                           uint32_t serial, struct wl_surface *left) {
  (void)data;
  (void)from;
  (void)serial;
  (void)left;
  // Keys released while another window has the keyboard are never seen.
  if (key_focus) {
    key_focus->focused = false;
  }
  key_focus = NULL;
  held_modifiers = 0;
  repeating = false;
}

static void keyboard_key(void *data, struct wl_keyboard *from, uint32_t serial,
                         uint32_t time, uint32_t code, uint32_t state) {
  (void)data;
  (void)from;
  (void)serial;
  (void)time;
  bool pressed = WL_KEYBOARD_KEY_STATE_PRESSED == state;
  u32 modifier = modifier_of(code);
  if (pressed) {
    held_modifiers |= modifier;
  } else {
    held_modifiers &= ~modifier;
  }
  // The window that had the keyboard was closed.
  if (!key_focus) {
    return;
  }
  struct key_event ev = key_translate(code, !pressed);
  key_push(key_focus, ev);

  if (!pressed) {
    if (repeating && code == repeat_code) {
      repeating = false;
    }
    return;
  }
  if (0 != modifier) {
    return;
  }
  if (0 == ev.c && KEY_NONE == ev.key) {
    return;
  }
  if (repeat_rate <= 0) {
    return;
  }
  repeating = true;
  repeat_code = code;
  repeat_due_ms = uptime_ms() + (u64)repeat_delay_ms;
}

// Not needed: modifier keys arrive as keys too, and held_modifiers is kept
// from those.
static void keyboard_modifiers(void *data, struct wl_keyboard *from,
                               uint32_t serial, uint32_t depressed,
                               uint32_t latched, uint32_t locked,
                               uint32_t group) {
  (void)data;
  (void)from;
  (void)serial;
  (void)depressed;
  (void)latched;
  (void)locked;
  (void)group;
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *from,
                                 int32_t rate, int32_t delay) {
  (void)data;
  (void)from;
  repeat_rate = rate;
  repeat_delay_ms = delay;
  if (repeat_rate <= 0) {
    repeating = false;
  }
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

// Queues where the pointer is and what it holds. `moved` says only the
// position changed, which may replace the position of a queued movement. The
// oldest event goes when the queue is full.
static void mouse_push(struct gfx_window *w, bool moved, i32 wheel) {
  if (!w->want_mouse) {
    return;
  }
  struct mouse_event ev;
  memset(&ev, 0, sizeof(ev));
  ev.buttons = pointer_buttons;
  ev.x = pointer_x;
  ev.y = pointer_y;
  ev.wheel = wheel;
  if (moved && w->mouse_count > 0 && w->mouse_tail_moved) {
    u32 tail = (w->mouse_head + w->mouse_count - 1) % GFX_MOUSE_QUEUE_MAX;
    w->mice[tail] = ev;
    return;
  }
  if (GFX_MOUSE_QUEUE_MAX == w->mouse_count) {
    w->mouse_head = (w->mouse_head + 1) % GFX_MOUSE_QUEUE_MAX;
    w->mouse_count--;
  }
  w->mice[(w->mouse_head + w->mouse_count) % GFX_MOUSE_QUEUE_MAX] = ev;
  w->mouse_count++;
  w->mouse_tail_moved = moved;
}

static u8 button_of(u32 code) {
  switch (code) {
  case CODE_BTN_LEFT:
    return MOUSE_LEFT;
  case CODE_BTN_RIGHT:
    return MOUSE_RIGHT;
  case CODE_BTN_MIDDLE:
    return MOUSE_MIDDLE;
  }
  return 0;
}

static void pointer_enter(void *data, struct wl_pointer *from, uint32_t serial,
                          struct wl_surface *entered, wl_fixed_t x,
                          wl_fixed_t y) {
  (void)data;
  (void)from;
  (void)serial;
  // NULL for a surface this side has already destroyed.
  if (!entered) {
    return;
  }
  struct gfx_window *w = wl_surface_get_user_data(entered);
  assert(w);
  pointer_focus = w;
  pointer_x = wl_fixed_to_int(x);
  pointer_y = wl_fixed_to_int(y);
  pointer_buttons = 0;
  mouse_push(w, true, 0);
}

static void pointer_leave(void *data, struct wl_pointer *from, uint32_t serial,
                          struct wl_surface *left) {
  (void)data;
  (void)from;
  (void)serial;
  (void)left;
  // Their release will not come to this window.
  if (pointer_focus && 0 != pointer_buttons) {
    pointer_buttons = 0;
    mouse_push(pointer_focus, false, 0);
  }
  pointer_focus = NULL;
  pointer_buttons = 0;
}

static void pointer_motion(void *data, struct wl_pointer *from, uint32_t time,
                           wl_fixed_t x, wl_fixed_t y) {
  (void)data;
  (void)from;
  (void)time;
  pointer_x = wl_fixed_to_int(x);
  pointer_y = wl_fixed_to_int(y);
  // The window the pointer was over was closed.
  if (!pointer_focus) {
    return;
  }
  mouse_push(pointer_focus, true, 0);
}

static void pointer_button(void *data, struct wl_pointer *from, uint32_t serial,
                           uint32_t time, uint32_t code, uint32_t state) {
  (void)data;
  (void)from;
  (void)serial;
  (void)time;
  // struct mouse_event has no bit for the other buttons.
  u8 button = button_of(code);
  if (0 == button) {
    return;
  }
  if (WL_POINTER_BUTTON_STATE_PRESSED == state) {
    pointer_buttons |= button;
  } else {
    pointer_buttons &= (u8)~button;
  }
  if (!pointer_focus) {
    return;
  }
  mouse_push(pointer_focus, false, 0);
}

// The wheel comes from axis_discrete.
static void pointer_axis(void *data, struct wl_pointer *from, uint32_t time,
                         uint32_t axis, wl_fixed_t value) {
  (void)data;
  (void)from;
  (void)time;
  (void)axis;
  (void)value;
}

// Each event is queued as it comes, so a frame adds nothing.
static void pointer_frame(void *data, struct wl_pointer *from) {
  (void)data;
  (void)from;
}

static void pointer_axis_source(void *data, struct wl_pointer *from,
                                uint32_t source) {
  (void)data;
  (void)from;
  (void)source;
}

static void pointer_axis_stop(void *data, struct wl_pointer *from,
                              uint32_t time, uint32_t axis) {
  (void)data;
  (void)from;
  (void)time;
  (void)axis;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *from,
                                  uint32_t axis, int32_t discrete) {
  (void)data;
  (void)from;
  if (WL_POINTER_AXIS_VERTICAL_SCROLL != axis) {
    return;
  }
  if (!pointer_focus) {
    return;
  }
  mouse_push(pointer_focus, false, discrete);
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
};

static void seat_capabilities(void *data, struct wl_seat *from,
                              uint32_t capabilities) {
  (void)data;
  bool has_keyboard = 0 != (capabilities & WL_SEAT_CAPABILITY_KEYBOARD);
  if (has_keyboard && !keyboard) {
    keyboard = wl_seat_get_keyboard(from);
    wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
  }
  if (!has_keyboard && keyboard) {
    wl_keyboard_release(keyboard);
    keyboard = NULL;
    if (key_focus) {
      key_focus->focused = false;
    }
    key_focus = NULL;
    held_modifiers = 0;
    repeating = false;
  }
  bool has_pointer = 0 != (capabilities & WL_SEAT_CAPABILITY_POINTER);
  if (has_pointer && !pointer) {
    pointer = wl_seat_get_pointer(from);
    wl_pointer_add_listener(pointer, &pointer_listener, NULL);
  }
  if (!has_pointer && pointer) {
    wl_pointer_release(pointer);
    pointer = NULL;
    pointer_focus = NULL;
    pointer_buttons = 0;
  }
}

static void seat_name(void *data, struct wl_seat *from, const char *name) {
  (void)data;
  (void)from;
  (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

static void wm_base_ping(void *data, struct xdg_wm_base *pinged,
                         uint32_t serial) {
  (void)data;
  xdg_wm_base_pong(pinged, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

static void registry_global(void *data, struct wl_registry *from, uint32_t name,
                            const char *interface, uint32_t version) {
  (void)data;
  if (0 == strcmp(interface, wl_compositor_interface.name)) {
    if (version >= WL_COMPOSITOR_VERSION) {
      compositor = wl_registry_bind(from, name, &wl_compositor_interface,
                                    WL_COMPOSITOR_VERSION);
    }
  } else if (0 == strcmp(interface, wl_shm_interface.name)) {
    shm = wl_registry_bind(from, name, &wl_shm_interface, WL_SHM_VERSION);
  } else if (0 == strcmp(interface, xdg_wm_base_interface.name)) {
    wm_base = wl_registry_bind(from, name, &xdg_wm_base_interface,
                               XDG_WM_BASE_VERSION);
    xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
  } else if (0 == strcmp(interface, wl_seat_interface.name)) {
    if (version >= WL_SEAT_VERSION) {
      seat = wl_registry_bind(from, name, &wl_seat_interface, WL_SEAT_VERSION);
      wl_seat_add_listener(seat, &seat_listener, NULL);
    }
  }
}

static void registry_global_remove(void *data, struct wl_registry *from,
                                   uint32_t name) {
  (void)data;
  (void)from;
  (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

// Frees the proxies on this side only, so nothing is sent.
static void connection_close(void) {
  if (keyboard) {
    wl_proxy_destroy((struct wl_proxy *)keyboard);
  }
  if (pointer) {
    wl_proxy_destroy((struct wl_proxy *)pointer);
  }
  if (seat) {
    wl_proxy_destroy((struct wl_proxy *)seat);
  }
  if (wm_base) {
    wl_proxy_destroy((struct wl_proxy *)wm_base);
  }
  if (shm) {
    wl_proxy_destroy((struct wl_proxy *)shm);
  }
  if (compositor) {
    wl_proxy_destroy((struct wl_proxy *)compositor);
  }
  wl_proxy_destroy((struct wl_proxy *)registry);
  wl_display_disconnect(display);
  display = NULL;
  registry = NULL;
  compositor = NULL;
  shm = NULL;
  wm_base = NULL;
  seat = NULL;
  keyboard = NULL;
  pointer = NULL;
  lost = false;
  key_focus = NULL;
  held_modifiers = 0;
  repeat_rate = 0;
  repeat_delay_ms = 0;
  repeating = false;
  pointer_focus = NULL;
  pointer_x = 0;
  pointer_y = 0;
  pointer_buttons = 0;
}

static err_t connection_open(void) {
  display = wl_display_connect(NULL);
  if (!display) {
    LOG("wl_display_connect() failed: %s (errno %d)\n", strerror(errno), errno);
    return ERROR_NO_FILE;
  }
  registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &registry_listener, NULL);
  // The globals, then what binding the seat sends.
  if (-1 == wl_display_roundtrip(display)) {
    goto err_lost;
  }
  if (-1 == wl_display_roundtrip(display)) {
    goto err_lost;
  }
  if (!compositor) {
    LOG("the compositor has no wl_compositor version %d\n",
        WL_COMPOSITOR_VERSION);
    goto err_unsupported;
  }
  if (!shm) {
    LOG("the compositor has no wl_shm\n");
    goto err_unsupported;
  }
  if (!wm_base) {
    LOG("the compositor has no xdg_wm_base\n");
    goto err_unsupported;
  }
  return ERROR_SUCCESS;
err_lost:
  LOG("no reply from the compositor: %s (errno %d)\n", strerror(errno), errno);
  connection_close();
  return ERROR_CONNECTION_RESET;
err_unsupported:
  connection_close();
  return ERROR_OPERATION_NOT_SUPPORTED;
}

static int open_window_count(void) {
  int n = 0;
  for (int i = 0; i < GFX_MAX_OPEN_WINDOWS; i++) {
    if (open_windows[i]) {
      n++;
    }
  }
  return n;
}

static bool track_window(struct gfx_window *w) {
  for (int i = 0; i < GFX_MAX_OPEN_WINDOWS; i++) {
    if (!open_windows[i]) {
      open_windows[i] = w;
      return true;
    }
  }
  return false;
}

static void untrack_window(struct gfx_window *w) {
  for (int i = 0; i < GFX_MAX_OPEN_WINDOWS; i++) {
    if (open_windows[i] == w) {
      open_windows[i] = NULL;
    }
  }
}

static void buffer_release(void *data, struct wl_buffer *released) {
  (void)released;
  struct gfx_buffer *b = data;
  b->busy = false;
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

static err_t buffers_create(struct gfx_window *w, u32 width, u32 height) {
  u32 stride = width * sizeof(u32);
  u64 one = (u64)stride * height;
  u64 bytes = 2 * one;
  int od;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_shm_create(bytes, &od))) {
    LOG("shm of %llu bytes failed: %s (%d)\n", (unsigned long long)bytes,
        error_name(e), e);
    return e;
  }
  void *map;
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, od, 0, &map))) {
    LOG("mmap of %llu bytes failed: %s (%d)\n", (unsigned long long)bytes,
        error_name(e), e);
    sa_close(od);
    return e;
  }
  struct wl_shm_pool *pool = wl_shm_create_pool(shm, od, (int32_t)bytes);
  for (int i = 0; i < 2; i++) {
    struct gfx_buffer *b = &w->buffers[i];
    b->buffer = wl_shm_pool_create_buffer(
        pool, (int32_t)(i * one), (int32_t)width, (int32_t)height,
        (int32_t)stride, WL_SHM_FORMAT_XRGB8888);
    wl_buffer_add_listener(b->buffer, &buffer_listener, b);
    b->pixels = (u32 *)((u8 *)map + i * one);
    b->busy = false;
  }
  wl_shm_pool_destroy(pool);
  sa_close(od);
  w->map = map;
  w->bytes = bytes;
  w->width = width;
  w->height = height;
  w->front = -1;
  return ERROR_SUCCESS;
}

// `tell` sends wl_buffer.destroy; otherwise only this side forgets.
static void buffers_destroy(struct gfx_window *w, bool tell) {
  if (!w->map) {
    return;
  }
  for (int i = 0; i < 2; i++) {
    if (tell) {
      wl_buffer_destroy(w->buffers[i].buffer);
    } else {
      wl_proxy_destroy((struct wl_proxy *)w->buffers[i].buffer);
    }
    w->buffers[i].buffer = NULL;
    w->buffers[i].pixels = NULL;
    w->buffers[i].busy = false;
  }
  UNUSED(sa_munmap(w->map, w->bytes));
  w->map = NULL;
  w->bytes = 0;
}

static err_t window_configure(struct gfx_window *w) {
  w->configure_pending = false;
  u32 width = w->configure_width > 0 ? (u32)w->configure_width : w->width;
  u32 height = w->configure_height > 0 ? (u32)w->configure_height : w->height;
  if (0 == width) {
    width = GFX_DEFAULT_WIDTH;
  }
  if (0 == height) {
    height = GFX_DEFAULT_HEIGHT;
  }
  if (width != w->width || height != w->height) {
    bool had_size = NULL != w->map;
    buffers_destroy(w, true);
    err_t e;
    if (ERROR_SUCCESS != (e = buffers_create(w, width, height))) {
      // The old buffers are gone, so there is nothing left to draw into.
      w->should_close = true;
      return e;
    }
    w->resized = had_size;
  }
  xdg_surface_ack_configure(w->xdg_surface, w->configure_serial);
  return ERROR_SUCCESS;
}

static void xdg_surface_configure(void *data, struct xdg_surface *configured,
                                  uint32_t serial) {
  (void)configured;
  struct gfx_window *w = data;
  w->configure_pending = true;
  w->configure_serial = serial;
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *configured,
                               int32_t width, int32_t height,
                               struct wl_array *states) {
  (void)configured;
  (void)states;
  struct gfx_window *w = data;
  w->configure_width = width;
  w->configure_height = height;
}

static void toplevel_close(void *data, struct xdg_toplevel *to_close) {
  (void)to_close;
  struct gfx_window *w = data;
  w->should_close = true;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
};

static void init_window(struct gfx_window *out, int want) {
  memset(out, 0, sizeof(*out));
  out->want_keyboard = 0 != (want & GFX_WANT_KEYBOARD);
  out->want_mouse = 0 != (want & GFX_WANT_MOUSE);
  out->front = -1;
}

// `tell` sends the destroy requests; otherwise only this side forgets.
static void window_forget(struct gfx_window *w, bool tell) {
  w->open = false;
  untrack_window(w);
  if (key_focus == w) {
    key_focus = NULL;
    repeating = false;
  }
  if (pointer_focus == w) {
    pointer_focus = NULL;
    pointer_buttons = 0;
  }
  buffers_destroy(w, tell);
  if (tell) {
    xdg_toplevel_destroy(w->toplevel);
    xdg_surface_destroy(w->xdg_surface);
    wl_surface_destroy(w->surface);
  } else {
    wl_proxy_destroy((struct wl_proxy *)w->toplevel);
    wl_proxy_destroy((struct wl_proxy *)w->xdg_surface);
    wl_proxy_destroy((struct wl_proxy *)w->surface);
  }
  w->toplevel = NULL;
  w->xdg_surface = NULL;
  w->surface = NULL;
}

static err_t window_open(int want, u32 width, u32 height,
                         struct gfx_window *out) {
  init_window(out, want);
  err_t e;
  if (!display) {
    if (ERROR_SUCCESS != (e = connection_open())) {
      return e;
    }
  }
  if (lost) {
    e = ERROR_CONNECTION_RESET;
    goto err_connection;
  }
  if (out->want_keyboard) {
    if (!keyboard) {
      LOG("the compositor has no keyboard\n");
      e = ERROR_OPERATION_NOT_SUPPORTED;
      goto err_connection;
    }
  }
  if (out->want_mouse) {
    if (!pointer) {
      LOG("the compositor has no pointer\n");
      e = ERROR_OPERATION_NOT_SUPPORTED;
      goto err_connection;
    }
  }
  if (!track_window(out)) {
    LOG("more than %d windows\n", GFX_MAX_OPEN_WINDOWS);
    e = ERROR_EXHAUSTED;
    goto err_connection;
  }

  out->surface = wl_compositor_create_surface(compositor);
  wl_surface_set_user_data(out->surface, out);
  out->xdg_surface = xdg_wm_base_get_xdg_surface(wm_base, out->surface);
  xdg_surface_add_listener(out->xdg_surface, &xdg_surface_listener, out);
  out->toplevel = xdg_surface_get_toplevel(out->xdg_surface);
  xdg_toplevel_add_listener(out->toplevel, &toplevel_listener, out);
  if (0 != width) {
    xdg_toplevel_set_min_size(out->toplevel, (i32)width, (i32)height);
    xdg_toplevel_set_max_size(out->toplevel, (i32)width, (i32)height);
  }
  out->open = true;
  // A commit with no buffer asks for the first configure.
  wl_surface_commit(out->surface);
  while (!out->configure_pending) {
    if (-1 == wl_display_dispatch(display)) {
      connection_lost();
      e = ERROR_CONNECTION_RESET;
      goto err_window;
    }
  }
  if (ERROR_SUCCESS != (e = window_configure(out))) {
    goto err_window;
  }
  flush();
  return ERROR_SUCCESS;
err_window:
  window_forget(out, !lost);
err_connection:
  if (0 == open_window_count()) {
    connection_close();
  }
  return e;
}

err_t gfx_window_open(int want, struct gfx_window *out) {
  return window_open(want, 0, 0, out);
}

err_t gfx_window_open_fixed(int want, u32 width, u32 height,
                            struct gfx_window *out) {
  return window_open(want, width, height, out);
}

err_t gfx_window_open_argv(int argc, char **argv, int want,
                           struct gfx_window *out) {
  (void)argc;
  (void)argv;
  return gfx_window_open(want, out);
}

void gfx_window_close(struct gfx_window *w) {
  if (!w->open) {
    return;
  }
  window_forget(w, !lost);
  if (0 == open_window_count()) {
    connection_close();
    return;
  }
  flush();
}

void gfx_close_all(void) {
  if (!display) {
    return;
  }
  for (int i = 0; i < GFX_MAX_OPEN_WINDOWS; i++) {
    if (open_windows[i]) {
      window_forget(open_windows[i], false);
    }
  }
  connection_close();
}

static int back_index(struct gfx_window *w) {
  return 0 == w->front ? 1 : 0;
}

u32 *gfx_begin_frame(struct gfx_window *w) {
  struct gfx_buffer *b = &w->buffers[back_index(w)];
  while (b->busy) {
    if (lost) {
      break;
    }
    if (-1 == wl_display_dispatch(display)) {
      connection_lost();
    }
  }
  return b->pixels;
}

static u64 now_us(void) {
  u64 mhz = tsc_mhz_cached();
  return mhz ? rdtsc_cycles() / mhz : 0;
}

void gfx_set_target_fps(struct gfx_window *w, u32 fps) {
  w->frame_interval_us = fps ? 1000000 / fps : 0;
  w->next_frame_us = 0;
}

static void pace(struct gfx_window *w) {
  u64 now = now_us();
  if (now < w->next_frame_us) {
    // Capped: rdtsc() need not agree between the cores this task runs on.
    u64 wait = w->next_frame_us - now;
    msleep((wait < w->frame_interval_us ? wait : w->frame_interval_us) / 1000);
    w->next_frame_us += w->frame_interval_us;
  } else {
    w->next_frame_us = now + w->frame_interval_us;
  }
}

void gfx_set_manual_dirty(struct gfx_window *w, bool manual) {
  w->manual_dirty = manual;
}

void gfx_mark_dirty(struct gfx_window *w) {
  w->dirty = true;
}

void gfx_set_damage(struct gfx_window *w, i32 x0, i32 y0, i32 x1, i32 y1) {
  w->damage.x0 = x0;
  w->damage.y0 = y0;
  w->damage.x1 = x1;
  w->damage.y1 = y1;
}

bool gfx_can_draw(struct gfx_window *w) {
  return !w->buffers[back_index(w)].busy;
}

void gfx_end_frame(struct gfx_window *w) {
  int back = back_index(w);
  struct gfx_buffer *b = &w->buffers[back];
  bool publish;
  if (-1 == w->front) {
    publish = true;
  } else if (w->manual_dirty) {
    publish = w->dirty;
  } else {
    publish = 0 != memcmp(b->pixels, w->buffers[w->front].pixels,
                          (size_t)w->width * w->height * sizeof(u32));
  }
  w->dirty = false;
  if (publish) {
    wl_surface_attach(w->surface, b->buffer, 0, 0);
    if (w->damage.x1 > w->damage.x0 && w->damage.y1 > w->damage.y0) {
      wl_surface_damage_buffer(w->surface, w->damage.x0, w->damage.y0,
                               w->damage.x1 - w->damage.x0,
                               w->damage.y1 - w->damage.y0);
    } else {
      wl_surface_damage_buffer(w->surface, 0, 0, (int32_t)w->width,
                               (int32_t)w->height);
    }
    wl_surface_commit(w->surface);
    b->busy = true;
    w->front = back;
    memset(&w->damage, 0, sizeof(w->damage));
    flush();
  }
  if (w->frame_interval_us) {
    pace(w);
  }
}

int gfx_pending_ods(struct gfx_window *w, int *out, int max) {
  (void)w;
  if (lost) {
    return 0;
  }
  if (max < 1) {
    return 0;
  }
  out[0] = wl_display_get_fd(display);
  return 1;
}

i32 gfx_wait_ms(struct gfx_window *w) {
  if (w->key_count > 0) {
    return 0;
  }
  if (w->mouse_count > 0) {
    return 0;
  }
  if (w->configure_pending) {
    return 0;
  }
  if (w->should_close) {
    return 0;
  }
  if (!repeating) {
    return -1;
  }
  if (key_focus != w) {
    return -1;
  }
  u64 now = uptime_ms();
  if (now >= repeat_due_ms) {
    return 0;
  }
  return (i32)(repeat_due_ms - now);
}

// Reads what has arrived and runs its handlers, never waiting.
static void connection_pump(void) {
  if (lost) {
    return;
  }
  while (0 != wl_display_prepare_read(display)) {
    if (-1 == wl_display_dispatch_pending(display)) {
      connection_lost();
      return;
    }
  }
  if (-1 == wl_display_read_events(display)) {
    connection_lost();
    return;
  }
  if (-1 == wl_display_dispatch_pending(display)) {
    connection_lost();
    return;
  }
  flush();
}

bool gfx_poll(struct gfx_window *w) {
  connection_pump();
  repeat_tick();
  if (w->configure_pending) {
    if (!w->should_close) {
      UNUSED(window_configure(w));
      flush();
    }
  }
  return !w->should_close;
}

bool gfx_take_resized(struct gfx_window *w) {
  bool was = w->resized;
  w->resized = false;
  return was;
}

bool gfx_next_key(struct gfx_window *w, struct key_event *out) {
  if (0 == w->key_count) {
    return false;
  }
  *out = w->keys[w->key_head];
  w->key_head = (w->key_head + 1) % GFX_KEY_QUEUE_MAX;
  w->key_count--;
  return true;
}

bool gfx_next_mouse(struct gfx_window *w, struct mouse_event *out) {
  if (0 == w->mouse_count) {
    return false;
  }
  *out = w->mice[w->mouse_head];
  w->mouse_head = (w->mouse_head + 1) % GFX_MOUSE_QUEUE_MAX;
  w->mouse_count--;
  return true;
}

err_t gfx_set_title(struct gfx_window *w, const char *title) {
  if (lost) {
    return ERROR_CONNECTION_RESET;
  }
  xdg_toplevel_set_title(w->toplevel, title);
  flush();
  return ERROR_SUCCESS;
}
