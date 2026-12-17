// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <assert.h>
#include <emmintrin.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server.h>

#include "../libtheme/theme.h"
#include "../libui/linear.h"
#include "../libui/shadow.h"
#include "keymap.h"
#include "kiwen-background-server-protocol.h"
#include "kiwen-bar-server-protocol.h"
#include "platform.h"
#include "viewporter-server-protocol.h"
#include "xdg-shell-server-protocol.h"

#define FRAME_MS 16

#define WL_COMPOSITOR_VERSION 4
#define XDG_WM_BASE_VERSION 1
// wl_keyboard.repeat_info needs version 4, wl_seat.release version 5.
#define WL_SEAT_VERSION 5
// wl_output.scale and wl_output.done need version 2.
#define WL_OUTPUT_VERSION 2
#define WP_VIEWPORTER_VERSION 1
#define KIWEN_BACKGROUND_VERSION 1
#define KIWEN_BAR_VERSION 1

// What a client does with a key that stays down: this many repeats a second,
// starting after this many milliseconds.
#define REPEAT_RATE 25
#define REPEAT_DELAY_MS 600

// SUPER+1 shows workspace 0, SUPER+9 workspace 8.
#define WORKSPACES 9

// Linux input event codes, which is what an output_key carries.
#define KEY_1 2
#define KEY_9 10
#define KEY_Q 16
#define KEY_P 25
#define KEY_I 23
#define KEY_ENTER 28
#define KEY_LEFTCTRL 29
#define KEY_D 32
#define KEY_H 35
#define KEY_J 36
#define KEY_K 37
#define KEY_L 38
#define KEY_LEFTSHIFT 42
#define KEY_N 49
#define KEY_RIGHTSHIFT 54
#define KEY_LEFTALT 56
#define KEY_SPACE 57
#define KEY_RIGHTCTRL 97
#define KEY_RIGHTALT 100
#define KEY_LEFTSUPER 125
#define KEY_RIGHTSUPER 126
// Linux input event codes for mouse buttons, which wl_pointer.button carries.
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#define BTN_MIDDLE 0x112
// wl_pointer.axis per wheel notch, as libinput.
#define AXIS_PER_NOTCH 15

// One bit per modifier key, so that releasing the left one while the right
// one is held leaves the modifier on.
#define MOD_LEFT_SHIFT (1u << 0)
#define MOD_RIGHT_SHIFT (1u << 1)
#define MOD_LEFT_CTRL (1u << 2)
#define MOD_RIGHT_CTRL (1u << 3)
#define MOD_LEFT_ALT (1u << 4)
#define MOD_RIGHT_ALT (1u << 5)
#define MOD_LEFT_SUPER (1u << 6)
#define MOD_RIGHT_SUPER (1u << 7)
#define MOD_SHIFT (MOD_LEFT_SHIFT | MOD_RIGHT_SHIFT)
#define MOD_CTRL (MOD_LEFT_CTRL | MOD_RIGHT_CTRL)
#define MOD_ALT (MOD_LEFT_ALT | MOD_RIGHT_ALT)
#define MOD_SUPER (MOD_LEFT_SUPER | MOD_RIGHT_SUPER)

// The modifiers of the keymap in keymap.c, as wl_keyboard.modifiers carries
// them.
#define XKB_SHIFT (1u << 0)
#define XKB_CONTROL (1u << 2)
#define XKB_MOD1 (1u << 3)
#define XKB_MOD4 (1u << 6)

struct surface {
  struct wl_resource *resource;
  // NULL until the client gives the surface that role. Their user data is
  // this surface, or NULL once the wl_surface was destroyed ahead of them.
  struct wl_resource *xdg_surface;
  struct wl_resource *toplevel;
  // A toplevel past its first commit. From then on it is a window: it has a
  // tile and can have the keyboard.
  bool configured;
  int32_t workspace; // the one it is on, once configured
  bool floating;
  struct wl_list floating_link;
  // From xdg_toplevel.set_min_size and set_max_size, inside the border. 0 is
  // no limit.
  int32_t min_width, min_height, max_width, max_height;
  // The tile or floating rectangle, border included. The size is 0 until
  // arrange() has run.
  int32_t x, y;
  int32_t frame_width, frame_height;

  bool pending_attach; // an attach since the last commit
  struct wl_resource *pending_buffer;
  struct wl_listener pending_buffer_destroy;
  // Buffer coordinates, since the last commit.
  struct rect pending_damage;
  // wl_callback resources: asked for since the last commit, and committed.
  struct wl_list pending_frames, frames;

  // Its wp_viewport, or NULL. The viewport's user data is this surface, or
  // NULL once the wl_surface was destroyed ahead of it.
  struct wl_resource *viewport;

  // Its kiwen_background_surface, or NULL. The role object's user data is
  // this surface, or NULL once the surface lost the role or was destroyed.
  struct wl_resource *background_role;
  // Its kiwen_bar_surface, or NULL, the same way.
  struct wl_resource *bar_role;

  // The committed buffer, read by composite() until a commit replaces it.
  // NULL while none is committed.
  struct wl_shm_buffer *shm;
  int32_t width, height;
  // Its wl_buffer, which is sent the release. NULL once the client destroyed
  // it; the pixels stay readable through `shm` until then.
  struct wl_resource *buffer;
  struct wl_listener buffer_destroy;

  struct wl_list link;
};

static struct wl_display *display;
// Tile order backwards: a new surface goes last, and the last window is the
// first tile.
static struct wl_list surfaces;
// The floating windows, topmost first. All of them are drawn above the tiles.
static struct wl_list floating_windows;
static struct surface *focus;     // the window that has the keyboard, or NULL
static int32_t workspace_current; // the workspace on the screen
static struct theme theme;
// Every window has a frame this many pixels thick, inside its tile or
// floating rectangle.
static int32_t border;

// How much of each pixel in the top left corner square of a rounded
// rectangle lies inside its outline (`outer`) and inside its border
// (`inner`), 0 to 255. The other three corners are its mirror images.
struct corner {
  int32_t radius;
  uint8_t *outer, *inner;
};
static struct corner window_corner;

// The surface drawn under every window, or NULL for theme.desktop.
static struct surface *background;
// The surface across the top of the screen, `bar_height` pixels tall and
// theme.bar_margin from the edges, or NULL. The surface reaches
// shadow_room(theme.window_shadow) pixels further on every side: room for
// the shadows the bar draws under its own shapes.
static struct surface *bar;
static int32_t bar_height;
static struct wl_event_source *frame_timer;
// The part of the screen composite() has to draw again.
static struct rect damage;
// What the last composite() drew. The frame output_begin() gives was drawn
// two composites ago, so it lacks this as well.
static struct rect damage_previous;
static bool layout_dirty;   // the tiles have to be worked out again
static int32_t nmaster = 1; // how many windows the master column holds
// The master column's share of the width in percent, while both columns
// are used.
static int32_t mfact = 55;
static uint32_t modifiers;    // MOD_* of the modifier keys held now
static char *binding_program; // what SUPER+N starts: argv[1], or NULL
// The keys whose press was a binding. Their release is not for a client
// either.
static bool swallowed[OUTPUT_KEY_CODES];

struct keyboard {
  struct wl_client *client;
  struct wl_resource *resource;
};
// Of struct keyboard, in no order.
static struct wl_array keyboards;
// keymap_xkb in a file every wl_keyboard is sent, and its size.
static int keymap_od = -1;
static uint32_t keymap_size;

// The wl_output resources, which hear about a change of the output's size.
static struct wl_list outputs;

struct pointer {
  struct wl_client *client;
  struct wl_resource *resource;
};
// Of struct pointer, in no order.
static struct wl_array pointers;
// The window the pointer's events go to: the one under it, or while a button
// is held the one it went down in. NULL for none.
static struct surface *pointer_focus;
static int32_t pointer_x, pointer_y;
static uint32_t pointer_buttons; // OUTPUT_BUTTON_* held now
// The host does not draw the pointer: composite() does.
static bool pointer_in_frame;

enum grab_kind { GRAB_NONE, GRAB_MOVE, GRAB_RESIZE };
static enum grab_kind grab;
static struct surface *grab_surface;
static uint32_t grab_button;
// GRAB_MOVE: the pointer minus the window's top left corner.
// GRAB_RESIZE: the window's bottom right corner minus the pointer.
static int32_t grab_dx, grab_dy;
static uint32_t buttons_swallowed;

static uint32_t time_ms(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (uint32_t)(now.tv_sec * 1000 + now.tv_nsec / 1000000);
}

static bool rect_empty(struct rect r) {
  return r.x0 >= r.x1 || r.y0 >= r.y1;
}

// The smallest rectangle holding both.
static struct rect rect_union(struct rect a, struct rect b) {
  if (rect_empty(a)) {
    return b;
  }
  if (rect_empty(b)) {
    return a;
  }
  struct rect r;
  r.x0 = a.x0 < b.x0 ? a.x0 : b.x0;
  r.y0 = a.y0 < b.y0 ? a.y0 : b.y0;
  r.x1 = a.x1 > b.x1 ? a.x1 : b.x1;
  r.y1 = a.y1 > b.y1 ? a.y1 : b.y1;
  return r;
}

static struct rect rect_intersect(struct rect a, struct rect b) {
  struct rect r;
  r.x0 = a.x0 > b.x0 ? a.x0 : b.x0;
  r.y0 = a.y0 > b.y0 ? a.y0 : b.y0;
  r.x1 = a.x1 < b.x1 ? a.x1 : b.x1;
  r.y1 = a.y1 < b.y1 ? a.y1 : b.y1;
  return r;
}

// Clients damage everything with sizes like INT32_MAX, so the far edge is
// worked out in 64 bits and capped.
static struct rect rect_at(int32_t x, int32_t y, int32_t width,
                           int32_t height) {
  int64_t x1 = (int64_t)x + width;
  int64_t y1 = (int64_t)y + height;
  struct rect r = {x, y, (int32_t)(x1 > INT32_MAX ? INT32_MAX : x1),
                   (int32_t)(y1 > INT32_MAX ? INT32_MAX : y1)};
  return r;
}

// A window on the workspace that is on the screen.
static bool window_shown(const struct surface *s) {
  if (!s->configured) {
    return false;
  }
  return s->workspace == workspace_current;
}

static void damage_add(struct rect r) {
  damage = rect_union(damage, r);
}

static void damage_screen(void) {
  int32_t width, height;
  output_size(&width, &height);
  damage_add(rect_at(0, 0, width, height));
}

static uint32_t xkb_modifiers(uint32_t held) {
  uint32_t mask = 0;
  if (held & MOD_SHIFT) {
    mask |= XKB_SHIFT;
  }
  if (held & MOD_CTRL) {
    mask |= XKB_CONTROL;
  }
  if (held & MOD_ALT) {
    mask |= XKB_MOD1;
  }
  if (held & MOD_SUPER) {
    mask |= XKB_MOD4;
  }
  return mask;
}

// The four below reach every wl_keyboard of the client that owns `s`.
// `held` is MOD_*.
static void keyboard_send_modifiers(struct surface *s, uint32_t held) {
  struct wl_client *client = wl_resource_get_client(s->resource);
  struct keyboard *k;
  wl_array_for_each(k, &keyboards) {
    if (k->client != client) {
      continue;
    }
    wl_keyboard_send_modifiers(k->resource, wl_display_next_serial(display),
                               xkb_modifiers(held), 0, 0, 0);
  }
}

static void keyboard_send_enter(struct surface *s) {
  struct wl_client *client = wl_resource_get_client(s->resource);
  // The keys already held when the window gets the keyboard: none are told.
  struct wl_array held;
  wl_array_init(&held);
  struct keyboard *k;
  wl_array_for_each(k, &keyboards) {
    if (k->client != client) {
      continue;
    }
    wl_keyboard_send_enter(k->resource, wl_display_next_serial(display),
                           s->resource, &held);
  }
  keyboard_send_modifiers(s, modifiers);
}

static void keyboard_send_leave(struct surface *s) {
  struct wl_client *client = wl_resource_get_client(s->resource);
  struct keyboard *k;
  wl_array_for_each(k, &keyboards) {
    if (k->client != client) {
      continue;
    }
    wl_keyboard_send_leave(k->resource, wl_display_next_serial(display),
                           s->resource);
  }
}

static void keyboard_send_key(struct surface *s, const struct output_key *key) {
  struct wl_client *client = wl_resource_get_client(s->resource);
  struct keyboard *k;
  wl_array_for_each(k, &keyboards) {
    if (k->client != client) {
      continue;
    }
    wl_keyboard_send_key(k->resource, wl_display_next_serial(display),
                         time_ms(), key->code,
                         key->pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
                                      : WL_KEYBOARD_KEY_STATE_RELEASED);
  }
}

// Gives the keyboard to `s`, or to no window when `s` is NULL.
static void focus_set(struct surface *s) {
  if (focus == s) {
    return;
  }
  if (focus) {
    keyboard_send_leave(focus);
  }
  focus = s;
  if (focus) {
    keyboard_send_enter(focus);
  }
  // The borders show which window has it.
  damage_screen();
}

// A client that bound wl_pointer version 5 or later takes the events up to a
// frame event as one change.
static void pointer_send_frame(struct wl_resource *resource) {
  if (wl_resource_get_version(resource) >= WL_POINTER_FRAME_SINCE_VERSION) {
    wl_pointer_send_frame(resource);
  }
}

// The part of the screen inside the border of `s`, where its pixels go.
static struct rect surface_inside(const struct surface *s) {
  return rect_at(s->x + border, s->y + border, s->frame_width - 2 * border,
                 s->frame_height - 2 * border);
}

static struct rect bar_rect(void) {
  int32_t width, height;
  output_size(&width, &height);
  int32_t margin = theme.bar_margin;
  return rect_at(margin, margin, width - 2 * margin, bar_height);
}

// Where the pixels of `s` go: the whole screen for the background, the top
// of it for the bar, inside the border for a window.
static struct rect surface_area(const struct surface *s) {
  int32_t width, height;
  output_size(&width, &height);
  if (background == s) {
    return rect_at(0, 0, width, height);
  }
  if (bar == s) {
    struct rect r = bar_rect();
    int32_t room = shadow_room(theme.window_shadow);
    return (struct rect){r.x0 - room, r.y0 - room, r.x1 + room, r.y1 + room};
  }
  return surface_inside(s);
}

// Where the pointer is, counted from the top left of the pixels of `s`.
static wl_fixed_t pointer_surface_x(struct surface *s) {
  return wl_fixed_from_int(pointer_x - surface_area(s).x0);
}

static wl_fixed_t pointer_surface_y(struct surface *s) {
  return wl_fixed_from_int(pointer_y - surface_area(s).y0);
}

// The five below reach every wl_pointer of the client that owns `s`.
static void pointer_send_enter(struct surface *s) {
  struct wl_client *client = wl_resource_get_client(s->resource);
  struct pointer *p;
  wl_array_for_each(p, &pointers) {
    if (p->client != client) {
      continue;
    }
    wl_pointer_send_enter(p->resource, wl_display_next_serial(display),
                          s->resource, pointer_surface_x(s),
                          pointer_surface_y(s));
    pointer_send_frame(p->resource);
  }
}

static void pointer_send_leave(struct surface *s) {
  struct wl_client *client = wl_resource_get_client(s->resource);
  struct pointer *p;
  wl_array_for_each(p, &pointers) {
    if (p->client != client) {
      continue;
    }
    wl_pointer_send_leave(p->resource, wl_display_next_serial(display),
                          s->resource);
    pointer_send_frame(p->resource);
  }
}

static void pointer_send_motion(struct surface *s) {
  struct wl_client *client = wl_resource_get_client(s->resource);
  struct pointer *p;
  wl_array_for_each(p, &pointers) {
    if (p->client != client) {
      continue;
    }
    wl_pointer_send_motion(p->resource, time_ms(), pointer_surface_x(s),
                           pointer_surface_y(s));
    pointer_send_frame(p->resource);
  }
}

static void pointer_send_button(struct surface *s, uint32_t button,
                                bool pressed) {
  struct wl_client *client = wl_resource_get_client(s->resource);
  struct pointer *p;
  wl_array_for_each(p, &pointers) {
    if (p->client != client) {
      continue;
    }
    wl_pointer_send_button(p->resource, wl_display_next_serial(display),
                           time_ms(), button,
                           pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                   : WL_POINTER_BUTTON_STATE_RELEASED);
    pointer_send_frame(p->resource);
  }
}

static void pointer_send_wheel(struct surface *s, int32_t notches) {
  struct wl_client *client = wl_resource_get_client(s->resource);
  struct pointer *p;
  wl_array_for_each(p, &pointers) {
    if (p->client != client) {
      continue;
    }
    int version = wl_resource_get_version(p->resource);
    if (version >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION) {
      wl_pointer_send_axis_source(p->resource, WL_POINTER_AXIS_SOURCE_WHEEL);
    }
    // Before the axis event of the same frame.
    if (version >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION) {
      wl_pointer_send_axis_discrete(p->resource,
                                    WL_POINTER_AXIS_VERTICAL_SCROLL, notches);
    }
    wl_pointer_send_axis(p->resource, time_ms(),
                         WL_POINTER_AXIS_VERTICAL_SCROLL,
                         wl_fixed_from_int(notches * AXIS_PER_NOTCH));
    pointer_send_frame(p->resource);
  }
}

static void region_destroy(struct wl_client *client,
                           struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void region_rectangle(struct wl_client *client,
                             struct wl_resource *resource, int32_t x, int32_t y,
                             int32_t width, int32_t height) {
  (void)client;
  (void)resource;
  (void)x;
  (void)y;
  (void)width;
  (void)height;
}

static const struct wl_region_interface region_impl = {
    .destroy = region_destroy,
    .add = region_rectangle,
    .subtract = region_rectangle,
};

static void callback_resource_destroy(struct wl_resource *resource) {
  wl_list_remove(wl_resource_get_link(resource));
}

static void surface_pending_buffer_destroyed(struct wl_listener *listener,
                                             void *data) {
  (void)data;
  struct surface *s = wl_container_of(listener, s, pending_buffer_destroy);
  wl_list_remove(&s->pending_buffer_destroy.link);
  s->pending_buffer = NULL;
}

static void surface_buffer_destroyed(struct wl_listener *listener, void *data) {
  (void)data;
  struct surface *s = wl_container_of(listener, s, buffer_destroy);
  wl_list_remove(&s->buffer_destroy.link);
  s->buffer = NULL;
}

static void floating_unset(struct surface *s) {
  if (!s->floating) {
    return;
  }
  s->floating = false;
  wl_list_remove(&s->floating_link);
}

// Gives the committed buffer back to the client.
static void surface_unmap(struct surface *s) {
  if (s->buffer) {
    wl_list_remove(&s->buffer_destroy.link);
    wl_buffer_send_release(s->buffer);
    s->buffer = NULL;
  }
  if (s->shm) {
    wl_shm_buffer_unref(s->shm);
    s->shm = NULL;
  }
  s->width = 0;
  s->height = 0;
}

static void surface_resource_destroy(struct wl_resource *resource) {
  struct surface *s = wl_resource_get_user_data(resource);
  // No leave: the client loses the surface the leave would name.
  if (focus == s) {
    focus = NULL;
  }
  if (pointer_focus == s) {
    pointer_focus = NULL;
  }
  if (grab_surface == s) {
    grab = GRAB_NONE;
    grab_surface = NULL;
  }
  floating_unset(s);
  struct wl_resource *callback, *next;
  wl_resource_for_each_safe(callback, next, &s->pending_frames) {
    wl_resource_destroy(callback);
  }
  wl_resource_for_each_safe(callback, next, &s->frames) {
    wl_resource_destroy(callback);
  }
  if (s->pending_buffer) {
    wl_list_remove(&s->pending_buffer_destroy.link);
  }
  if (s->xdg_surface) {
    wl_resource_set_user_data(s->xdg_surface, NULL);
  }
  if (s->toplevel) {
    wl_resource_set_user_data(s->toplevel, NULL);
  }
  if (s->viewport) {
    wl_resource_set_user_data(s->viewport, NULL);
  }
  if (s->background_role) {
    wl_resource_set_user_data(s->background_role, NULL);
  }
  if (background == s) {
    background = NULL;
  }
  if (s->bar_role) {
    wl_resource_set_user_data(s->bar_role, NULL);
  }
  if (bar == s) {
    bar = NULL;
  }
  wl_list_remove(&s->link);
  surface_unmap(s);
  free(s);
  damage_screen();
  layout_dirty = true;
}

static void surface_destroy(struct wl_client *client,
                            struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void surface_attach(struct wl_client *client,
                           struct wl_resource *resource,
                           struct wl_resource *buffer, int32_t x, int32_t y) {
  (void)client;
  (void)x;
  (void)y;
  struct surface *s = wl_resource_get_user_data(resource);
  if (s->pending_buffer) {
    wl_list_remove(&s->pending_buffer_destroy.link);
  }
  s->pending_attach = true;
  s->pending_buffer = buffer;
  if (buffer) {
    s->pending_buffer_destroy.notify = surface_pending_buffer_destroyed;
    wl_resource_add_destroy_listener(buffer, &s->pending_buffer_destroy);
  }
}

static void surface_damage(struct wl_client *client,
                           struct wl_resource *resource, int32_t x, int32_t y,
                           int32_t width, int32_t height) {
  (void)client;
  struct surface *s = wl_resource_get_user_data(resource);
  s->pending_damage =
      rect_union(s->pending_damage, rect_at(x, y, width, height));
}

static void surface_frame(struct wl_client *client,
                          struct wl_resource *resource, uint32_t id) {
  struct surface *s = wl_resource_get_user_data(resource);
  struct wl_resource *callback =
      wl_resource_create(client, &wl_callback_interface, 1, id);
  if (!callback) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(callback, NULL, NULL,
                                 callback_resource_destroy);
  wl_list_insert(s->pending_frames.prev, wl_resource_get_link(callback));
}

static void surface_set_region(struct wl_client *client,
                               struct wl_resource *resource,
                               struct wl_resource *region) {
  (void)client;
  (void)resource;
  (void)region;
}

// The previous buffer is released: `buffer` is what composite() reads now.
static void surface_hold_buffer(struct surface *s, struct wl_resource *buffer) {
  // The same buffer committed again stays held, without a release.
  if (buffer == s->buffer) {
    return;
  }
  // wl_shm is the only global that makes buffers.
  struct wl_shm_buffer *shm = wl_shm_buffer_get(buffer);
  assert(shm);
  surface_unmap(s);
  s->shm = wl_shm_buffer_ref(shm);
  s->width = wl_shm_buffer_get_width(shm);
  s->height = wl_shm_buffer_get_height(shm);
  s->buffer = buffer;
  s->buffer_destroy.notify = surface_buffer_destroyed;
  wl_resource_add_destroy_listener(buffer, &s->buffer_destroy);
}

static void fixed_float(struct surface *s);

static void surface_commit(struct wl_client *client,
                           struct wl_resource *resource) {
  (void)client;
  struct surface *s = wl_resource_get_user_data(resource);
  struct rect changed = s->pending_damage;
  memset(&s->pending_damage, 0, sizeof(s->pending_damage));
  if (s->pending_attach) {
    s->pending_attach = false;
    int32_t width = s->width;
    int32_t height = s->height;
    struct wl_resource *buffer = s->pending_buffer;
    if (buffer) {
      wl_list_remove(&s->pending_buffer_destroy.link);
      s->pending_buffer = NULL;
      surface_hold_buffer(s, buffer);
    } else {
      surface_unmap(s);
    }
    // Where the old and new sizes differ, the background shows.
    if (width != s->width || height != s->height) {
      changed = rect_at(0, 0, INT32_MAX, INT32_MAX);
    }
  }
  // Cut to the window in buffer coordinates, so moving it onto the screen
  // cannot overflow.
  struct rect inside = surface_area(s);
  changed = rect_intersect(
      changed, rect_at(0, 0, inside.x1 - inside.x0, inside.y1 - inside.y0));
  if (!rect_empty(changed)) {
    changed.x0 += inside.x0;
    changed.x1 += inside.x0;
    changed.y0 += inside.y0;
    changed.y1 += inside.y0;
    damage_add(changed);
  }
  wl_list_insert_list(s->frames.prev, &s->pending_frames);
  wl_list_init(&s->pending_frames);

  if (s->toplevel) {
    if (!s->configured) {
      // The first commit asks for a size, which arrange() sends.
      s->configured = true;
      s->workspace = workspace_current;
      layout_dirty = true;
      focus_set(s);
    }
    fixed_float(s);
  }
}

static void surface_set_buffer_transform(struct wl_client *client,
                                         struct wl_resource *resource,
                                         int32_t transform) {
  (void)client;
  (void)resource;
  (void)transform;
}

static void surface_set_buffer_scale(struct wl_client *client,
                                     struct wl_resource *resource,
                                     int32_t scale) {
  (void)client;
  (void)resource;
  (void)scale;
}

static const struct wl_surface_interface surface_impl = {
    .destroy = surface_destroy,
    .attach = surface_attach,
    .damage = surface_damage,
    .frame = surface_frame,
    .set_opaque_region = surface_set_region,
    .set_input_region = surface_set_region,
    .commit = surface_commit,
    .set_buffer_transform = surface_set_buffer_transform,
    .set_buffer_scale = surface_set_buffer_scale,
    .damage_buffer = surface_damage,
};

static void compositor_create_surface(struct wl_client *client,
                                      struct wl_resource *resource,
                                      uint32_t id) {
  struct surface *s = calloc(1, sizeof(*s));
  if (!s) {
    wl_client_post_no_memory(client);
    return;
  }
  s->resource = wl_resource_create(client, &wl_surface_interface,
                                   wl_resource_get_version(resource), id);
  if (!s->resource) {
    free(s);
    wl_client_post_no_memory(client);
    return;
  }
  wl_list_init(&s->pending_frames);
  wl_list_init(&s->frames);
  wl_list_insert(surfaces.prev, &s->link);
  wl_resource_set_implementation(s->resource, &surface_impl, s,
                                 surface_resource_destroy);
}

static void compositor_create_region(struct wl_client *client,
                                     struct wl_resource *resource,
                                     uint32_t id) {
  (void)resource;
  struct wl_resource *region =
      wl_resource_create(client, &wl_region_interface, 1, id);
  if (!region) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(region, &region_impl, NULL, NULL);
}

static const struct wl_compositor_interface compositor_impl = {
    .create_surface = compositor_create_surface,
    .create_region = compositor_create_region,
};

static void compositor_bind(struct wl_client *client, void *data,
                            uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *resource =
      wl_resource_create(client, &wl_compositor_interface, (int)version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &compositor_impl, NULL, NULL);
}

static void toplevel_resource_destroy(struct wl_resource *resource) {
  struct surface *s = wl_resource_get_user_data(resource);
  if (!s) {
    return;
  }
  if (focus == s) {
    keyboard_send_leave(s);
    focus = NULL;
  }
  if (pointer_focus == s) {
    pointer_send_leave(s);
    pointer_focus = NULL;
  }
  if (grab_surface == s) {
    grab = GRAB_NONE;
    grab_surface = NULL;
  }
  floating_unset(s);
  s->toplevel = NULL;
  s->configured = false;
  s->frame_width = 0;
  s->frame_height = 0;
  s->min_width = 0;
  s->min_height = 0;
  s->max_width = 0;
  s->max_height = 0;
  damage_screen();
  layout_dirty = true;
}

static void toplevel_destroy(struct wl_client *client,
                             struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void toplevel_set_parent(struct wl_client *client,
                                struct wl_resource *resource,
                                struct wl_resource *parent) {
  (void)client;
  (void)resource;
  (void)parent;
}

static void toplevel_set_string(struct wl_client *client,
                                struct wl_resource *resource,
                                const char *string) {
  (void)client;
  (void)resource;
  (void)string;
}

static void toplevel_show_window_menu(struct wl_client *client,
                                      struct wl_resource *resource,
                                      struct wl_resource *seat, uint32_t serial,
                                      int32_t x, int32_t y) {
  (void)client;
  (void)resource;
  (void)seat;
  (void)serial;
  (void)x;
  (void)y;
}

static void toplevel_move(struct wl_client *client,
                          struct wl_resource *resource,
                          struct wl_resource *seat, uint32_t serial) {
  (void)client;
  (void)resource;
  (void)seat;
  (void)serial;
}

static void toplevel_resize(struct wl_client *client,
                            struct wl_resource *resource,
                            struct wl_resource *seat, uint32_t serial,
                            uint32_t edges) {
  (void)client;
  (void)resource;
  (void)seat;
  (void)serial;
  (void)edges;
}

static bool size_limit_valid(struct wl_resource *resource, int32_t width,
                             int32_t height) {
  if (width < 0 || height < 0) {
    wl_resource_post_error(resource, XDG_TOPLEVEL_ERROR_INVALID_SIZE,
                           "a size limit of %dx%d", width, height);
    return false;
  }
  return true;
}

static void toplevel_set_max_size(struct wl_client *client,
                                  struct wl_resource *resource, int32_t width,
                                  int32_t height) {
  (void)client;
  struct surface *s = wl_resource_get_user_data(resource);
  if (!s) {
    return;
  }
  if (!size_limit_valid(resource, width, height)) {
    return;
  }
  s->max_width = width;
  s->max_height = height;
}

static void toplevel_set_min_size(struct wl_client *client,
                                  struct wl_resource *resource, int32_t width,
                                  int32_t height) {
  (void)client;
  struct surface *s = wl_resource_get_user_data(resource);
  if (!s) {
    return;
  }
  if (!size_limit_valid(resource, width, height)) {
    return;
  }
  s->min_width = width;
  s->min_height = height;
}

static void toplevel_set_state(struct wl_client *client,
                               struct wl_resource *resource) {
  (void)client;
  (void)resource;
}

static void toplevel_set_fullscreen(struct wl_client *client,
                                    struct wl_resource *resource,
                                    struct wl_resource *output) {
  (void)client;
  (void)resource;
  (void)output;
}

static const struct xdg_toplevel_interface toplevel_impl = {
    .destroy = toplevel_destroy,
    .set_parent = toplevel_set_parent,
    .set_title = toplevel_set_string,
    .set_app_id = toplevel_set_string,
    .show_window_menu = toplevel_show_window_menu,
    .move = toplevel_move,
    .resize = toplevel_resize,
    .set_max_size = toplevel_set_max_size,
    .set_min_size = toplevel_set_min_size,
    .set_maximized = toplevel_set_state,
    .unset_maximized = toplevel_set_state,
    .set_fullscreen = toplevel_set_fullscreen,
    .unset_fullscreen = toplevel_set_state,
    .set_minimized = toplevel_set_state,
};

static void xdg_surface_resource_destroy(struct wl_resource *resource) {
  struct surface *s = wl_resource_get_user_data(resource);
  if (!s) {
    return;
  }
  s->xdg_surface = NULL;
}

static void xdg_surface_destroy(struct wl_client *client,
                                struct wl_resource *resource) {
  (void)client;
  struct surface *s = wl_resource_get_user_data(resource);
  if (s) {
    if (s->toplevel) {
      wl_resource_post_error(resource, XDG_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT,
                             "the xdg_toplevel has to be destroyed first");
      return;
    }
  }
  wl_resource_destroy(resource);
}

static void xdg_surface_get_toplevel(struct wl_client *client,
                                     struct wl_resource *resource,
                                     uint32_t id) {
  struct surface *s = wl_resource_get_user_data(resource);
  if (!s) {
    wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_OBJECT,
                           "the wl_surface was destroyed");
    return;
  }
  if (s->toplevel) {
    wl_resource_post_error(resource, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                           "the xdg_surface already has a role");
    return;
  }
  s->toplevel = wl_resource_create(client, &xdg_toplevel_interface,
                                   wl_resource_get_version(resource), id);
  if (!s->toplevel) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(s->toplevel, &toplevel_impl, s,
                                 toplevel_resource_destroy);
}

static void xdg_surface_get_popup(struct wl_client *client,
                                  struct wl_resource *resource, uint32_t id,
                                  struct wl_resource *parent,
                                  struct wl_resource *positioner) {
  (void)client;
  (void)id;
  (void)parent;
  (void)positioner;
  wl_resource_post_error(resource, WL_DISPLAY_ERROR_IMPLEMENTATION,
                         "xdg_popup is not implemented");
}

static void xdg_surface_set_window_geometry(struct wl_client *client,
                                            struct wl_resource *resource,
                                            int32_t x, int32_t y, int32_t width,
                                            int32_t height) {
  (void)client;
  (void)resource;
  (void)x;
  (void)y;
  (void)width;
  (void)height;
}

static void xdg_surface_ack_configure(struct wl_client *client,
                                      struct wl_resource *resource,
                                      uint32_t serial) {
  (void)client;
  (void)resource;
  (void)serial;
}

static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = xdg_surface_destroy,
    .get_toplevel = xdg_surface_get_toplevel,
    .get_popup = xdg_surface_get_popup,
    .set_window_geometry = xdg_surface_set_window_geometry,
    .ack_configure = xdg_surface_ack_configure,
};

static void wm_base_destroy(struct wl_client *client,
                            struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void wm_base_create_positioner(struct wl_client *client,
                                      struct wl_resource *resource,
                                      uint32_t id) {
  (void)client;
  (void)id;
  wl_resource_post_error(resource, WL_DISPLAY_ERROR_IMPLEMENTATION,
                         "xdg_positioner is not implemented");
}

static void wm_base_get_xdg_surface(struct wl_client *client,
                                    struct wl_resource *resource, uint32_t id,
                                    struct wl_resource *surface) {
  struct surface *s = wl_resource_get_user_data(surface);
  if (s->xdg_surface) {
    wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE,
                           "the wl_surface already has an xdg_surface");
    return;
  }
  if (s->background_role) {
    wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE,
                           "the wl_surface is the background");
    return;
  }
  if (s->bar_role) {
    wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE,
                           "the wl_surface is the bar");
    return;
  }
  s->xdg_surface = wl_resource_create(client, &xdg_surface_interface,
                                      wl_resource_get_version(resource), id);
  if (!s->xdg_surface) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(s->xdg_surface, &xdg_surface_impl, s,
                                 xdg_surface_resource_destroy);
}

// Never pinged.
static void wm_base_pong(struct wl_client *client, struct wl_resource *resource,
                         uint32_t serial) {
  (void)client;
  (void)resource;
  (void)serial;
}

static const struct xdg_wm_base_interface wm_base_impl = {
    .destroy = wm_base_destroy,
    .create_positioner = wm_base_create_positioner,
    .get_xdg_surface = wm_base_get_xdg_surface,
    .pong = wm_base_pong,
};

static void wm_base_bind(struct wl_client *client, void *data, uint32_t version,
                         uint32_t id) {
  (void)data;
  struct wl_resource *resource =
      wl_resource_create(client, &xdg_wm_base_interface, (int)version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &wm_base_impl, NULL, NULL);
}

static void keyboard_release(struct wl_client *client,
                             struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wl_keyboard_interface wl_keyboard_impl = {
    .release = keyboard_release,
};

// The last entry takes the place of the one that goes.
static void keyboard_resource_destroy(struct wl_resource *resource) {
  struct keyboard *last =
      (struct keyboard *)((char *)keyboards.data + keyboards.size) - 1;
  struct keyboard *e;
  wl_array_for_each(e, &keyboards) {
    if (e->resource != resource) {
      continue;
    }
    *e = *last;
    keyboards.size -= sizeof(struct keyboard);
    return;
  }
}

static void wl_get_keyboard(struct wl_client *client,
                            struct wl_resource *resource, uint32_t id) {
  (void)client;
  (void)resource;
  (void)id;
  resource = wl_resource_create(client, &wl_keyboard_interface,
                                wl_resource_get_version(resource), id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &wl_keyboard_impl, NULL,
                                 keyboard_resource_destroy);
  // The event carries its own copy of the od.
  wl_keyboard_send_keymap(resource, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, keymap_od,
                          keymap_size);
  // Repeating a held key is the client's job; this tells it how.
  if (wl_resource_get_version(resource) >=
      WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION) {
    wl_keyboard_send_repeat_info(resource, REPEAT_RATE, REPEAT_DELAY_MS);
  }

  struct keyboard *e = wl_array_add(&keyboards, sizeof(struct keyboard));
  e->client = client;
  e->resource = resource;

  // The window had the keyboard before its client asked for this object.
  if (focus) {
    if (wl_resource_get_client(focus->resource) == client) {
      struct wl_array held;
      wl_array_init(&held);
      wl_keyboard_send_enter(resource, wl_display_next_serial(display),
                             focus->resource, &held);
      wl_keyboard_send_modifiers(resource, wl_display_next_serial(display),
                                 xkb_modifiers(modifiers), 0, 0, 0);
    }
  }
}

// The pointer is the same square over every window.
static void pointer_set_cursor(struct wl_client *client,
                               struct wl_resource *resource, uint32_t serial,
                               struct wl_resource *surface, int32_t hotspot_x,
                               int32_t hotspot_y) {
  (void)client;
  (void)resource;
  (void)serial;
  (void)surface;
  (void)hotspot_x;
  (void)hotspot_y;
}

static void pointer_release(struct wl_client *client,
                            struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wl_pointer_interface wl_pointer_impl = {
    .set_cursor = pointer_set_cursor,
    .release = pointer_release,
};

// The last entry takes the place of the one that goes.
static void pointer_resource_destroy(struct wl_resource *resource) {
  struct pointer *last =
      (struct pointer *)((char *)pointers.data + pointers.size) - 1;
  struct pointer *p;
  wl_array_for_each(p, &pointers) {
    if (p->resource != resource) {
      continue;
    }
    *p = *last;
    pointers.size -= sizeof(struct pointer);
    return;
  }
}

static void seat_get_pointer(struct wl_client *client,
                             struct wl_resource *resource, uint32_t id) {
  struct wl_resource *pointer = wl_resource_create(
      client, &wl_pointer_interface, wl_resource_get_version(resource), id);
  if (!pointer) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(pointer, &wl_pointer_impl, NULL,
                                 pointer_resource_destroy);
  struct pointer *p = wl_array_add(&pointers, sizeof(struct pointer));
  p->client = client;
  p->resource = pointer;

  // The pointer was over the window before its client asked for this object.
  if (pointer_focus) {
    if (wl_resource_get_client(pointer_focus->resource) == client) {
      wl_pointer_send_enter(
          pointer, wl_display_next_serial(display), pointer_focus->resource,
          pointer_surface_x(pointer_focus), pointer_surface_y(pointer_focus));
      pointer_send_frame(pointer);
    }
  }
}

// get_touch: the seat has not announced a touch screen.
static void seat_get_absent(struct wl_client *client,
                            struct wl_resource *resource, uint32_t id) {
  (void)client;
  (void)id;
  wl_resource_post_error(resource, WL_SEAT_ERROR_MISSING_CAPABILITY,
                         "the seat has no such device");
}

static void seat_release(struct wl_client *client,
                         struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct wl_seat_interface wl_seat_impl = {
    .get_pointer = seat_get_pointer,
    .get_keyboard = wl_get_keyboard,
    .get_touch = seat_get_absent,
    .release = seat_release,
};

static void wl_seat_bind(struct wl_client *client, void *data, uint32_t version,
                         uint32_t id) {
  (void)data;
  struct wl_resource *resource =
      wl_resource_create(client, &wl_seat_interface, (int)version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_seat_send_capabilities(resource, WL_SEAT_CAPABILITY_KEYBOARD |
                                          WL_SEAT_CAPABILITY_POINTER);
  if (version >= WL_SEAT_NAME_SINCE_VERSION) {
    wl_seat_send_name(resource, "seat0");
  }
  wl_resource_set_implementation(resource, &wl_seat_impl, NULL, NULL);
}

// The output's size and how often frame_tick() runs, as a mode.
static void output_send_mode(struct wl_resource *resource) {
  int32_t width, height;
  output_size(&width, &height);
  wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT, width, height,
                      1000000 / FRAME_MS);
}

static void output_resource_destroy(struct wl_resource *resource) {
  wl_list_remove(wl_resource_get_link(resource));
}

// wl_output version 2 has no requests.
static void output_bind(struct wl_client *client, void *data, uint32_t version,
                        uint32_t id) {
  (void)data;
  struct wl_resource *resource =
      wl_resource_create(client, &wl_output_interface, (int)version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, NULL, NULL, output_resource_destroy);
  wl_list_insert(&outputs, wl_resource_get_link(resource));
  // The physical size is unknown, which is 0 by 0 millimetres.
  wl_output_send_geometry(resource, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                          "unknown", "unknown", WL_OUTPUT_TRANSFORM_NORMAL);
  output_send_mode(resource);
  wl_output_send_scale(resource, 1);
  wl_output_send_done(resource);
}

static void viewport_resource_destroy(struct wl_resource *resource) {
  struct surface *s = wl_resource_get_user_data(resource);
  if (!s) {
    return;
  }
  s->viewport = NULL;
}

static void viewport_destroy(struct wl_client *client,
                             struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

// The source and destination are checked and then not used: a buffer is shown
// at its own size, which is what a client that draws at the size of its window
// asks for.
static void viewport_set_source(struct wl_client *client,
                                struct wl_resource *resource, wl_fixed_t x,
                                wl_fixed_t y, wl_fixed_t width,
                                wl_fixed_t height) {
  (void)client;
  if (!wl_resource_get_user_data(resource)) {
    wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE,
                           "the wl_surface was destroyed");
    return;
  }
  // All four at -1 takes the source rectangle away again.
  wl_fixed_t none = wl_fixed_from_int(-1);
  if (none == x && none == y && none == width && none == height) {
    return;
  }
  if (x < 0 || y < 0 || width <= 0 || height <= 0) {
    wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE,
                           "invalid source rectangle");
  }
}

static void viewport_set_destination(struct wl_client *client,
                                     struct wl_resource *resource,
                                     int32_t width, int32_t height) {
  (void)client;
  if (!wl_resource_get_user_data(resource)) {
    wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE,
                           "the wl_surface was destroyed");
    return;
  }
  if (-1 == width && -1 == height) {
    return;
  }
  if (width <= 0 || height <= 0) {
    wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE,
                           "invalid destination size");
  }
}

static const struct wp_viewport_interface viewport_impl = {
    .destroy = viewport_destroy,
    .set_source = viewport_set_source,
    .set_destination = viewport_set_destination,
};

static void viewporter_destroy(struct wl_client *client,
                               struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void viewporter_get_viewport(struct wl_client *client,
                                    struct wl_resource *resource, uint32_t id,
                                    struct wl_resource *surface) {
  struct surface *s = wl_resource_get_user_data(surface);
  if (s->viewport) {
    wl_resource_post_error(resource, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
                           "the wl_surface already has a wp_viewport");
    return;
  }
  s->viewport = wl_resource_create(client, &wp_viewport_interface,
                                   wl_resource_get_version(resource), id);
  if (!s->viewport) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(s->viewport, &viewport_impl, s,
                                 viewport_resource_destroy);
}

static const struct wp_viewporter_interface viewporter_impl = {
    .destroy = viewporter_destroy,
    .get_viewport = viewporter_get_viewport,
};

static void viewporter_bind(struct wl_client *client, void *data,
                            uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *resource =
      wl_resource_create(client, &wp_viewporter_interface, (int)version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &viewporter_impl, NULL, NULL);
}

// Tells the background the output's size, which its buffer should have.
static void background_send_configure(void) {
  int32_t width, height;
  output_size(&width, &height);
  kiwen_background_surface_send_configure(background->background_role, width,
                                          height);
}

// The background stops being drawn and its client is told so. Its role
// object stays until the client destroys it.
static void background_drop(void) {
  struct surface *s = background;
  kiwen_background_surface_send_closed(s->background_role);
  wl_resource_set_user_data(s->background_role, NULL);
  s->background_role = NULL;
  background = NULL;
  damage_screen();
}

// Only the background's role object has a surface as its user data.
static void background_role_resource_destroy(struct wl_resource *resource) {
  struct surface *s = wl_resource_get_user_data(resource);
  if (!s) {
    return;
  }
  assert(background == s);
  s->background_role = NULL;
  background = NULL;
  damage_screen();
}

static void background_role_destroy(struct wl_client *client,
                                    struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static const struct kiwen_background_surface_interface background_role_impl = {
    .destroy = background_role_destroy,
};

static void background_destroy(struct wl_client *client,
                               struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void background_get_surface(struct wl_client *client,
                                   struct wl_resource *resource, uint32_t id,
                                   struct wl_resource *surface) {
  struct surface *s = wl_resource_get_user_data(surface);
  if (s->xdg_surface) {
    wl_resource_post_error(resource, KIWEN_BACKGROUND_ERROR_ROLE,
                           "the wl_surface has an xdg_surface");
    return;
  }
  if (s->background_role) {
    wl_resource_post_error(resource, KIWEN_BACKGROUND_ERROR_ROLE,
                           "the wl_surface is already the background");
    return;
  }
  if (s->bar_role) {
    wl_resource_post_error(resource, KIWEN_BACKGROUND_ERROR_ROLE,
                           "the wl_surface is the bar");
    return;
  }
  struct wl_resource *role =
      wl_resource_create(client, &kiwen_background_surface_interface,
                         wl_resource_get_version(resource), id);
  if (!role) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(role, &background_role_impl, s,
                                 background_role_resource_destroy);
  if (background) {
    background_drop();
  }
  s->background_role = role;
  background = s;
  background_send_configure();
  damage_screen();
}

static void background_clear(struct wl_client *client,
                             struct wl_resource *resource) {
  (void)client;
  (void)resource;
  if (background) {
    background_drop();
  }
}

static const struct kiwen_background_interface background_impl = {
    .destroy = background_destroy,
    .get_background_surface = background_get_surface,
    .clear = background_clear,
};

static void background_bind(struct wl_client *client, void *data,
                            uint32_t version, uint32_t id) {
  (void)data;
  struct wl_resource *resource =
      wl_resource_create(client, &kiwen_background_interface, (int)version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &background_impl, NULL, NULL);
}

// The three below draw only inside `clip`, which lies inside the frame.

// A rectangle of one color.
static void fill(const struct frame *f, struct rect clip, int32_t x, int32_t y,
                 int32_t width, int32_t height, uint32_t color) {
  struct rect r = rect_intersect(rect_at(x, y, width, height), clip);
  if (rect_empty(r)) {
    return;
  }
  for (int32_t row = r.y0; row < r.y1; row++) {
    uint32_t *out = f->pixels + (size_t)row * (size_t)f->stride;
    for (int32_t column = r.x0; column < r.x1; column++) {
      out[column] = color;
    }
  }
}

// The surface's pixels in its area, cut off where the area ends.
// `p` made `percent` darker.
static uint32_t fade(uint32_t p, int32_t percent) {
  uint32_t keep = (uint32_t)(100 - percent);
  uint32_t out = 0xff000000u;
  for (int shift = 0; shift < 24; shift += 8) {
    out |= (((p >> shift) & 0xff) * keep / 100) << shift;
  }
  return out;
}

// `count` pixels at `in` made `percent` darker into `out`, each as fade()
// makes it, four at a time with SSE2. `percent` is from 1 to 100. Each
// channel is widened to 16 bits and multiplied by k = ceil(keep * 65536 /
// 100), keeping the top 16 bits: that is channel * keep / 100 exactly for
// every channel and every keep below 100.
static void fade_row(uint32_t *out, const uint8_t *in, int32_t count,
                     int32_t percent) {
  uint32_t keep = (uint32_t)(100 - percent);
  __m128i k = _mm_set1_epi16((short)((keep * 65536 + 99) / 100));
  __m128i opaque = _mm_set1_epi32((int)0xff000000u);
  __m128i zero = _mm_setzero_si128();
  int32_t x = 0;
  for (; x + 4 <= count; x += 4) {
    __m128i v = _mm_loadu_si128((const __m128i *)(in + (size_t)x * 4));
    __m128i lo = _mm_mulhi_epu16(_mm_unpacklo_epi8(v, zero), k);
    __m128i hi = _mm_mulhi_epu16(_mm_unpackhi_epi8(v, zero), k);
    _mm_storeu_si128((__m128i *)(out + x),
                     _mm_or_si128(_mm_packus_epi16(lo, hi), opaque));
  }
  for (; x < count; x++) {
    uint32_t p;
    memcpy(&p, in + (size_t)x * 4, sizeof(p));
    out[x] = fade(p, percent);
  }
}

// Premultiplied `p` over `below`.
static uint32_t over(uint32_t below, uint32_t p) {
  uint32_t keep = 255 - (p >> 24);
  uint32_t out = 0xff000000u;
  for (int shift = 0; shift < 24; shift += 8) {
    uint32_t v =
        ((p >> shift) & 0xff) + (((below >> shift) & 0xff) * keep + 127) / 255;
    out |= (v > 255 ? 255 : v) << shift;
  }
  return out;
}

// The surface's pixels in its area, cut off where the area ends, faded
// `dim` percent darker. A buffer with alpha is laid over what is drawn
// below.
static void blit(const struct frame *f, struct rect clip,
                 const struct surface *s, int32_t dim) {
  struct rect inside = surface_area(s);
  struct rect r =
      rect_intersect(rect_intersect(inside, rect_at(inside.x0, inside.y0,
                                                    s->width, s->height)),
                     clip);
  if (rect_empty(r)) {
    return;
  }
  bool alpha = WL_SHM_FORMAT_ARGB8888 == wl_shm_buffer_get_format(s->shm);
  size_t stride = (size_t)wl_shm_buffer_get_stride(s->shm);
  size_t width = (size_t)(r.x1 - r.x0) * sizeof(uint32_t);
  wl_shm_buffer_begin_access(s->shm);
  const uint8_t *data = wl_shm_buffer_get_data(s->shm);
  data += (size_t)(r.y0 - inside.y0) * stride +
          (size_t)(r.x0 - inside.x0) * sizeof(uint32_t);
  for (int32_t y = r.y0; y < r.y1; y++) {
    uint32_t *out = f->pixels + (size_t)y * (size_t)f->stride + r.x0;
    if (!alpha && 0 == dim) {
      memcpy(out, data, width);
      data += stride;
      continue;
    }
    if (!alpha) {
      fade_row(out, data, r.x1 - r.x0, dim);
      data += stride;
      continue;
    }
    for (int32_t x = 0; x < r.x1 - r.x0; x++) {
      uint32_t p;
      memcpy(&p, data + (size_t)x * sizeof(uint32_t), sizeof(p));
      p = over(out[x], p);
      if (0 != dim) {
        p = fade(p, dim);
      }
      out[x] = p;
    }
    data += stride;
  }
  wl_shm_buffer_end_access(s->shm);
}

// The pointer as an arrow with its tip at the top left: X is the white
// outline, a dot the black inside.
// clang-format off
static const char *const pointer_rows[] = {
    "X",
    "XX",
    "X.X",
    "X..X",
    "X...X",
    "X....X",
    "X.....X",
    "X......X",
    "X.......X",
    "X........X",
    "X.........X",
    "X..........X",
    "X......XXXXX",
    "X...X..X",
    "X..X X..X",
    "X.X  X..X",
    "XX    X..X",
    "X     X..X",
    "       XX",
};
// clang-format on
// The longest row above.
#define POINTER_WIDTH 12
#define POINTER_HEIGHT ((int32_t)(sizeof(pointer_rows) / sizeof(*pointer_rows)))

static void pointer_draw(const struct frame *f, struct rect clip) {
  for (int32_t row = 0; row < POINTER_HEIGHT; row++) {
    int32_t y = pointer_y + row;
    if (y < clip.y0 || y >= clip.y1) {
      continue;
    }
    uint32_t *out = f->pixels + (size_t)y * (size_t)f->stride;
    for (int32_t column = 0; '\0' != pointer_rows[row][column]; column++) {
      int32_t x = pointer_x + column;
      if (x < clip.x0 || x >= clip.x1) {
        continue;
      }
      switch (pointer_rows[row][column]) {
      case 'X':
        out[x] = 0xffffffffu;
        break;
      case '.':
        out[x] = 0xff000000u;
        break;
      }
    }
  }
}

// The border strips `thickness` thick inside `outer`, and the pixels of `s`.
static void frame_draw(const struct frame *f, struct rect clip,
                       const struct surface *s, struct rect outer,
                       int32_t thickness, uint32_t color, int32_t dim) {
  int32_t width = outer.x1 - outer.x0;
  int32_t height = outer.y1 - outer.y0;
  fill(f, clip, outer.x0, outer.y0, width, thickness, color);
  fill(f, clip, outer.x0, outer.y1 - thickness, width, thickness, color);
  fill(f, clip, outer.x0, outer.y0, thickness, height, color);
  fill(f, clip, outer.x1 - thickness, outer.y0, thickness, height, color);
  if (s->shm) {
    blit(f, clip, s, dim);
  }
}

static void corner_build(struct corner *c, int32_t radius, int32_t thickness) {
  free(c->outer);
  free(c->inner);
  c->outer = NULL;
  c->inner = NULL;
  c->radius = radius;
  if (0 == radius) {
    return;
  }
  size_t size = (size_t)radius * (size_t)radius;
  c->outer = malloc(size);
  c->inner = malloc(size);
  assert(c->outer);
  assert(c->inner);
  float inner_radius = (float)(radius - thickness);
  for (int32_t j = 0; j < radius; j++) {
    for (int32_t i = 0; i < radius; i++) {
      float dx = (float)radius - ((float)i + 0.5f);
      float dy = (float)radius - ((float)j + 0.5f);
      float d = sqrtf(dx * dx + dy * dy);
      float outer = fminf(fmaxf((float)radius - d + 0.5f, 0.0f), 1.0f);
      float inner = 0.0f;
      if (inner_radius > 0.0f) {
        inner = fminf(fmaxf(inner_radius - d + 0.5f, 0.0f), 1.0f);
      }
      c->outer[j * radius + i] = (uint8_t)(outer * 255.0f + 0.5f);
      c->inner[j * radius + i] = (uint8_t)(inner * 255.0f + 0.5f);
    }
  }
}

static uint32_t mix(uint32_t below, uint32_t border_color, uint32_t pixel,
                    uint32_t outer, uint32_t inner) {
  uint32_t out = 0xff000000u;
  for (int shift = 0; shift < 24; shift += 8) {
    uint32_t sum =
        linear_from_srgb[(below >> shift) & 0xff] * (255 - outer) +
        linear_from_srgb[(border_color >> shift) & 0xff] * (outer - inner) +
        linear_from_srgb[(pixel >> shift) & 0xff] * inner;
    out |= (uint32_t)linear_to_srgb[(sum + 127) / 255] << shift;
  }
  return out;
}

// The four corner squares of `outer`, blended over what is drawn below.
static void corners_draw(const struct frame *f, struct rect clip,
                         const struct surface *s, struct rect outer,
                         const struct corner *c, uint32_t color, int32_t dim) {
  int32_t r = c->radius;
  struct rect inside = surface_area(s);
  const uint8_t *data = NULL;
  size_t stride = 0;
  if (s->shm) {
    wl_shm_buffer_begin_access(s->shm);
    data = wl_shm_buffer_get_data(s->shm);
    stride = (size_t)wl_shm_buffer_get_stride(s->shm);
  }
  for (int k = 0; k < 4; k++) {
    bool right = k & 1;
    bool bottom = k & 2;
    int32_t x0 = right ? outer.x1 - r : outer.x0;
    int32_t y0 = bottom ? outer.y1 - r : outer.y0;
    struct rect square = rect_intersect(rect_at(x0, y0, r, r), clip);
    for (int32_t y = square.y0; y < square.y1; y++) {
      int32_t j = bottom ? outer.y1 - 1 - y : y - outer.y0;
      uint32_t *row = f->pixels + (size_t)y * (size_t)f->stride;
      for (int32_t x = square.x0; x < square.x1; x++) {
        int32_t i = right ? outer.x1 - 1 - x : x - outer.x0;
        uint32_t co = c->outer[j * r + i];
        uint32_t ci = c->inner[j * r + i];
        uint32_t pixel = row[x];
        int32_t bx = x - inside.x0;
        int32_t by = y - inside.y0;
        if (data && bx >= 0 && by >= 0 && bx < s->width && by < s->height) {
          memcpy(&pixel, data + (size_t)by * stride + (size_t)bx * 4, 4);
          if (0 != dim) {
            pixel = fade(pixel, dim);
          }
        }
        row[x] = mix(row[x], color, pixel, co, ci);
      }
    }
  }
  if (s->shm) {
    wl_shm_buffer_end_access(s->shm);
  }
}

// `s` in `outer` with its corners rounded by `c`, or square where `outer` is
// too small for them.
static void rounded_draw(const struct frame *f, struct rect clip,
                         const struct surface *s, struct rect outer,
                         int32_t thickness, uint32_t color,
                         const struct corner *c, int32_t dim) {
  int32_t r = c->radius;
  if (0 == r || 2 * r > outer.x1 - outer.x0 || 2 * r > outer.y1 - outer.y0) {
    frame_draw(f, clip, s, outer, thickness, color, dim);
    return;
  }
  struct rect top = {outer.x0 + r, outer.y0, outer.x1 - r, outer.y0 + r};
  struct rect middle = {outer.x0, outer.y0 + r, outer.x1, outer.y1 - r};
  struct rect bottom = {outer.x0 + r, outer.y1 - r, outer.x1 - r, outer.y1};
  frame_draw(f, rect_intersect(clip, top), s, outer, thickness, color, dim);
  frame_draw(f, rect_intersect(clip, middle), s, outer, thickness, color, dim);
  frame_draw(f, rect_intersect(clip, bottom), s, outer, thickness, color, dim);
  corners_draw(f, clip, s, outer, c, color, dim);
}

// Darkens what is drawn around each of `outers`. Where shadows overlap the
// strongest counts, so two tiles do not darken the gap between them twice.
static void shadows_draw(const struct frame *f, struct rect clip,
                         const struct rect *outers, int count, int32_t radius) {
  int32_t size = theme.window_shadow;
  if (0 == size) {
    return;
  }
  // Where each shadow_alpha() can be above 0: `size` past the outline after
  // it falls a third of `size` down.
  struct rect reach[count];
  struct rect area = {0, 0, 0, 0};
  for (int i = 0; i < count; i++) {
    struct rect o = outers[i];
    int32_t fall = size / 3;
    reach[i] = (struct rect){o.x0 - size, o.y0 + fall - size, o.x1 + size,
                             o.y1 + fall + size};
    area = rect_union(area, reach[i]);
  }
  area = rect_intersect(area, clip);
  float strength = (float)theme.window_shadow_opacity / 100.0f;
  for (int32_t y = area.y0; y < area.y1; y++) {
    uint32_t *row = f->pixels + (size_t)y * (size_t)f->stride;
    for (int32_t x = area.x0; x < area.x1; x++) {
      // Inside a window away from its rounded corners the window covers
      // the shadow.
      bool covered = false;
      float t = 0.0f;
      for (int i = 0; i < count; i++) {
        struct rect o = outers[i];
        if (x >= o.x0 && x < o.x1 && y >= o.y0 + radius && y < o.y1 - radius) {
          covered = true;
          // So is the rest of the row inside it.
          x = o.x1 - 1;
          break;
        }
        if (x < reach[i].x0 || x >= reach[i].x1) {
          continue;
        }
        if (y < reach[i].y0 || y >= reach[i].y1) {
          continue;
        }
        float here =
            shadow_alpha(o.x0, o.y0, o.x1, o.y1, radius, size, strength, x, y);
        if (here > t) {
          t = here;
        }
      }
      if (covered) {
        continue;
      }
      if (0.0f == t) {
        continue;
      }
      uint32_t keep = (uint32_t)(256.0f - 256.0f * t);
      uint32_t p = row[x];
      uint32_t r = ((p >> 16) & 0xff) * keep >> 8;
      uint32_t g = ((p >> 8) & 0xff) * keep >> 8;
      uint32_t b = (p & 0xff) * keep >> 8;
      row[x] = 0xff000000u | r << 16 | g << 8 | b;
    }
  }
}

static void window_draw(const struct frame *f, struct rect clip,
                        const struct surface *s) {
  uint32_t color = theme.window_border_normal;
  int32_t dim = theme.window_dim;
  if (s == focus) {
    color = theme.window_border_focus;
    dim = 0;
  }
  struct rect outer = rect_at(s->x, s->y, s->frame_width, s->frame_height);
  rounded_draw(f, clip, s, outer, border, color, &window_corner, dim);
}

static struct rect window_outer(const struct surface *s) {
  return rect_at(s->x, s->y, s->frame_width, s->frame_height);
}

// The background's buffer can be smaller than the screen until it answers
// the configure of a resize.
static bool background_covers(int32_t width, int32_t height) {
  if (!background) {
    return false;
  }
  if (!background->shm) {
    return false;
  }
  if (background->width < width) {
    return false;
  }
  return background->height >= height;
}

static void composite(void) {
  struct frame f;
  output_begin(&f);
  struct rect screen = rect_at(0, 0, f.width, f.height);
  struct rect changed = rect_intersect(damage, screen);
  struct rect clip =
      rect_intersect(rect_union(damage, damage_previous), screen);
  damage_previous = damage;
  memset(&damage, 0, sizeof(damage));
  if (!background_covers(f.width, f.height)) {
    fill(&f, clip, 0, 0, f.width, f.height, theme.desktop);
  }
  if (background) {
    if (background->shm) {
      blit(&f, clip, background, 0);
    }
  }
  // The tiles' shadows fall only on the background, so they all go down
  // before any tile.
  int tiles = 0;
  struct surface *s;
  wl_list_for_each(s, &surfaces, link) {
    if (!window_shown(s)) {
      continue;
    }
    if (s->floating) {
      continue;
    }
    tiles++;
  }
  if (tiles > 0) {
    struct rect outers[tiles];
    int i = 0;
    wl_list_for_each(s, &surfaces, link) {
      if (!window_shown(s)) {
        continue;
      }
      if (s->floating) {
        continue;
      }
      outers[i] = window_outer(s);
      i++;
    }
    shadows_draw(&f, clip, outers, tiles, theme.window_radius);
  }
  wl_list_for_each(s, &surfaces, link) {
    if (!window_shown(s)) {
      continue;
    }
    if (s->floating) {
      continue;
    }
    window_draw(&f, clip, s);
  }
  // Bottom first, so the topmost ends up above the rest.
  wl_list_for_each_reverse(s, &floating_windows, floating_link) {
    if (!window_shown(s)) {
      continue;
    }
    struct rect outer = window_outer(s);
    shadows_draw(&f, clip, &outer, 1, theme.window_radius);
    window_draw(&f, clip, s);
  }
  if (bar) {
    if (bar->shm) {
      // The bar draws its own shapes, with see-through pixels around them.
      blit(&f, clip, bar, 0);
    }
  }
  if (pointer_in_frame) {
    pointer_draw(&f, clip);
  }
  output_end(changed);
}

static bool spawn_argv(char *const argv[]) {
  pid_t pid = fork();
  if (-1 == pid) {
    LOG("fork() failed: %s (errno %d)\n", strerror(errno), errno);
    return false;
  }
  if (0 != pid) {
    return true;
  }
  execv(argv[0], argv);
  LOG("execv(%s) failed: %s (errno %d)\n", argv[0], strerror(errno), errno);
  exit(1);
}

static bool spawn(char *path) {
  char *args[] = {path, NULL};
  return spawn_argv(args);
}

// The shell runs the script: exec does not read a #! line.
static bool spawn_script(char *path) {
  char *args[] = {"/bin/sh", path, NULL};
  return spawn_argv(args);
}

// The MOD_* bit of a modifier key, 0 for every other key.
static uint32_t modifier_of(uint32_t code) {
  switch (code) {
  case KEY_LEFTSHIFT:
    return MOD_LEFT_SHIFT;
  case KEY_RIGHTSHIFT:
    return MOD_RIGHT_SHIFT;
  case KEY_LEFTCTRL:
    return MOD_LEFT_CTRL;
  case KEY_RIGHTCTRL:
    return MOD_RIGHT_CTRL;
  case KEY_LEFTALT:
    return MOD_LEFT_ALT;
  case KEY_RIGHTALT:
    return MOD_RIGHT_ALT;
  case KEY_LEFTSUPER:
    return MOD_LEFT_SUPER;
  case KEY_RIGHTSUPER:
    return MOD_RIGHT_SUPER;
  }
  return 0;
}

static struct surface *tile_from(struct wl_list *link) {
  for (; link != &surfaces; link = link->prev) {
    struct surface *s = wl_container_of(link, s, link);
    if (!window_shown(s)) {
      continue;
    }
    if (!s->floating) {
      return s;
    }
  }
  return NULL;
}

static struct surface *tile_first(void) {
  return tile_from(surfaces.prev);
}

static struct surface *focus_fallback(void) {
  struct surface *s;
  wl_list_for_each(s, &floating_windows, floating_link) {
    if (window_shown(s)) {
      return s;
    }
  }
  return tile_first();
}

// The window whose tile comes after that of `s`, or before it if not
// `forward`, going around at the ends. `s` itself when it is the only window.
static struct surface *tile_step(struct surface *s, bool forward) {
  struct wl_list *link = &s->link;
  for (;;) {
    link = forward ? link->prev : link->next;
    // The head of the list is not a surface.
    if (link == &surfaces) {
      continue;
    }
    struct surface *other = wl_container_of(link, other, link);
    if (window_shown(other)) {
      return other;
    }
  }
}

// The focused tiled window becomes the first tile. If it already is, the
// second one does.
static void zoom(void) {
  if (!focus || focus->floating) {
    return;
  }
  struct surface *s = focus;
  if (s == tile_first()) {
    s = tile_from(s->link.prev);
    if (!s) {
      return;
    }
  }
  wl_list_remove(&s->link);
  wl_list_insert(surfaces.prev, &s->link);
  focus_set(s);
  layout_dirty = true;
}

// Not during a grab: the grabbed window would follow the pointer unseen.
static void workspace_view(int32_t workspace) {
  if (GRAB_NONE != grab) {
    return;
  }
  if (workspace == workspace_current) {
    return;
  }
  workspace_current = workspace;
  focus_set(focus_fallback());
  layout_dirty = true;
  damage_screen();
}

// The focused window goes to `workspace`. Not during a grab, as above.
static void focus_to_workspace(int32_t workspace) {
  if (GRAB_NONE != grab) {
    return;
  }
  if (!focus) {
    return;
  }
  if (workspace == focus->workspace) {
    return;
  }
  focus->workspace = workspace;
  focus_set(focus_fallback());
  layout_dirty = true;
  damage_screen();
}

// Tells the bar the output's width, which its buffer should have.
static void bar_send_configure(void) {
  int32_t width, height;
  output_size(&width, &height);
  int32_t room = shadow_room(theme.window_shadow);
  kiwen_bar_surface_send_configure(bar->bar_role,
                                   width - 2 * theme.bar_margin + 2 * room,
                                   bar_height + 2 * room);
}

static void bar_send_workspaces(void) {
  uint32_t occupied = 0;
  struct surface *s;
  wl_list_for_each(s, &surfaces, link) {
    if (!s->configured) {
      continue;
    }
    occupied |= 1u << s->workspace;
  }
  kiwen_bar_surface_send_workspaces(bar->bar_role, (uint32_t)workspace_current,
                                    occupied);
}

// The bar stops being drawn and its client is told so. Its role object stays
// until the client destroys it.
static void bar_drop(void) {
  struct surface *s = bar;
  kiwen_bar_surface_send_closed(s->bar_role);
  wl_resource_set_user_data(s->bar_role, NULL);
  s->bar_role = NULL;
  bar = NULL;
  layout_dirty = true;
  damage_screen();
}

// Only the bar's role object has a surface as its user data.
static void bar_role_resource_destroy(struct wl_resource *resource) {
  struct surface *s = wl_resource_get_user_data(resource);
  if (!s) {
    return;
  }
  assert(bar == s);
  s->bar_role = NULL;
  bar = NULL;
  layout_dirty = true;
  damage_screen();
}

static void bar_role_destroy(struct wl_client *client,
                             struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void bar_role_view(struct wl_client *client,
                          struct wl_resource *resource, uint32_t workspace) {
  (void)client;
  if (!wl_resource_get_user_data(resource)) {
    return;
  }
  if (workspace >= WORKSPACES) {
    wl_resource_post_error(resource, KIWEN_BAR_SURFACE_ERROR_WORKSPACE,
                           "no workspace %u", workspace);
    return;
  }
  workspace_view((int32_t)workspace);
}

static void bar_role_set_height(struct wl_client *client,
                                struct wl_resource *resource, int32_t height) {
  (void)client;
  if (!wl_resource_get_user_data(resource)) {
    return;
  }
  if (height <= 0) {
    wl_resource_post_error(resource, KIWEN_BAR_SURFACE_ERROR_HEIGHT,
                           "a bar %d pixels tall", height);
    return;
  }
  bar_height = height;
  bar_send_configure();
  layout_dirty = true;
  damage_screen();
}

static const struct kiwen_bar_surface_interface bar_role_impl = {
    .destroy = bar_role_destroy,
    .set_height = bar_role_set_height,
    .view = bar_role_view,
};

static void bar_destroy(struct wl_client *client,
                        struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void bar_get_surface(struct wl_client *client,
                            struct wl_resource *resource, uint32_t id,
                            struct wl_resource *surface, int32_t height) {
  struct surface *s = wl_resource_get_user_data(surface);
  if (s->xdg_surface) {
    wl_resource_post_error(resource, KIWEN_BAR_ERROR_ROLE,
                           "the wl_surface has an xdg_surface");
    return;
  }
  if (s->background_role) {
    wl_resource_post_error(resource, KIWEN_BAR_ERROR_ROLE,
                           "the wl_surface is the background");
    return;
  }
  if (s->bar_role) {
    wl_resource_post_error(resource, KIWEN_BAR_ERROR_ROLE,
                           "the wl_surface is already the bar");
    return;
  }
  if (height <= 0) {
    wl_resource_post_error(resource, KIWEN_BAR_ERROR_HEIGHT,
                           "a bar %d pixels tall", height);
    return;
  }
  struct wl_resource *role =
      wl_resource_create(client, &kiwen_bar_surface_interface,
                         wl_resource_get_version(resource), id);
  if (!role) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(role, &bar_role_impl, s,
                                 bar_role_resource_destroy);
  if (bar) {
    bar_drop();
  }
  s->bar_role = role;
  bar = s;
  bar_height = height;
  bar_send_configure();
  bar_send_workspaces();
  layout_dirty = true;
  damage_screen();
}

static const struct kiwen_bar_interface bar_impl = {
    .destroy = bar_destroy,
    .get_bar_surface = bar_get_surface,
};

static void bar_bind(struct wl_client *client, void *data, uint32_t version,
                     uint32_t id) {
  (void)data;
  struct wl_resource *resource =
      wl_resource_create(client, &kiwen_bar_interface, (int)version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &bar_impl, NULL, NULL);
}

// True if the pressed key was a binding: it is acted on here and no client
// sees it.
static bool binding(const struct output_key *key) {
  if (!(modifiers & MOD_SUPER)) {
    return false;
  }
  if (key->code >= KEY_1 && key->code <= KEY_9) {
    int32_t workspace = (int32_t)(key->code - KEY_1);
    if (modifiers & MOD_SHIFT) {
      focus_to_workspace(workspace);
    } else {
      workspace_view(workspace);
    }
    return true;
  }
  switch (key->code) {
  case KEY_Q:
    if (focus) {
      xdg_toplevel_send_close(focus->toplevel);
    }
    return true;
  case KEY_N:
    if (!binding_program) {
      LOG("SUPER+N: no program was given on the command line\n");
      return true;
    }
    spawn(binding_program);
    return true;
  case KEY_P:
    spawn_script("/bin/launch");
    return true;
  case KEY_I:
    nmaster++;
    layout_dirty = true;
    return true;
  case KEY_D:
    if (nmaster > 0) {
      nmaster--;
    }
    layout_dirty = true;
    return true;
  case KEY_H:
    if (mfact > 5) {
      mfact -= 5;
    }
    layout_dirty = true;
    return true;
  case KEY_L:
    if (mfact < 95) {
      mfact += 5;
    }
    layout_dirty = true;
    return true;
  case KEY_J:
    if (focus) {
      focus_set(tile_step(focus, true));
    }
    return true;
  case KEY_K:
    if (focus) {
      focus_set(tile_step(focus, false));
    }
    return true;
  case KEY_ENTER:
    zoom();
    return true;
  case KEY_SPACE:
    if (!(modifiers & MOD_SHIFT)) {
      return false;
    }
    if (focus) {
      if (focus->floating) {
        floating_unset(focus);
        layout_dirty = true;
      }
    }
    return true;
  }
  return false;
}

static bool surface_contains(const struct surface *s, int32_t x, int32_t y) {
  if (x < s->x || x >= s->x + s->frame_width) {
    return false;
  }
  if (y < s->y || y >= s->y + s->frame_height) {
    return false;
  }
  return true;
}

static struct surface *surface_at(int32_t x, int32_t y) {
  if (bar) {
    struct rect r = bar_rect();
    if (x >= r.x0 && x < r.x1 && y >= r.y0 && y < r.y1) {
      return bar;
    }
  }
  struct surface *s;
  wl_list_for_each(s, &floating_windows, floating_link) {
    if (!window_shown(s)) {
      continue;
    }
    if (surface_contains(s, x, y)) {
      return s;
    }
  }
  wl_list_for_each(s, &surfaces, link) {
    if (!window_shown(s)) {
      continue;
    }
    if (s->floating) {
      continue;
    }
    if (surface_contains(s, x, y)) {
      return s;
    }
  }
  return NULL;
}

// Gives the pointer to the window under it. `moved` says that the mouse went
// there, as opposed to the window: the keyboard follows the mouse into a
// window, but not a window that is put under a resting mouse.
static void pointer_refocus(bool moved) {
  // A drag stays with the window it started in.
  if (0 != pointer_buttons) {
    return;
  }
  struct surface *under = surface_at(pointer_x, pointer_y);
  if (under == pointer_focus) {
    return;
  }
  if (pointer_focus) {
    pointer_send_leave(pointer_focus);
  }
  pointer_focus = under;
  if (!under) {
    return;
  }
  pointer_send_enter(under);
  // The bar never has the keyboard.
  if (under == bar) {
    return;
  }
  if (moved) {
    focus_set(under);
  }
}

// Moves a window to its tile or floating rectangle and, if the size changed,
// tells the client how much of it is left inside the border. The client answers
// with a buffer of that size.
static void surface_place(struct surface *s, int32_t x, int32_t y,
                          int32_t width, int32_t height) {
  s->x = x;
  s->y = y;
  if (width == s->frame_width && height == s->frame_height) {
    return;
  }
  s->frame_width = width;
  s->frame_height = height;
  struct wl_array states;
  wl_array_init(&states);
  xdg_toplevel_send_configure(s->toplevel, width - 2 * border,
                              height - 2 * border, &states);
  xdg_surface_send_configure(s->xdg_surface, wl_display_next_serial(display));
}

static void pointer_warp(int32_t x, int32_t y) {
  int32_t out_width, out_height;
  output_size(&out_width, &out_height);
  if (x >= out_width) {
    x = out_width - 1;
  }
  if (y >= out_height) {
    y = out_height - 1;
  }
  if (x < 0) {
    x = 0;
  }
  if (y < 0) {
    y = 0;
  }
  if (pointer_in_frame) {
    damage_add(rect_at(pointer_x, pointer_y, POINTER_WIDTH, POINTER_HEIGHT));
  }
  pointer_x = x;
  pointer_y = y;
  output_warp_pointer(x, y);
  pointer_in_frame = !output_draws_pointer();
  if (pointer_in_frame) {
    damage_add(rect_at(pointer_x, pointer_y, POINTER_WIDTH, POINTER_HEIGHT));
  }
}

// A toplevel whose smallest and largest sizes are the same floats at that
// size in the middle of the screen, above the other windows.
static void fixed_float(struct surface *s) {
  if (0 == s->max_width || 0 == s->max_height) {
    return;
  }
  if (s->min_width != s->max_width || s->min_height != s->max_height) {
    return;
  }
  int32_t width = s->max_width + 2 * border;
  int32_t height = s->max_height + 2 * border;
  if (s->floating) {
    if (width == s->frame_width && height == s->frame_height) {
      return;
    }
    wl_list_remove(&s->floating_link);
  } else {
    s->floating = true;
    layout_dirty = true;
  }
  wl_list_insert(&floating_windows, &s->floating_link);
  int32_t out_width, out_height;
  output_size(&out_width, &out_height);
  surface_place(s, (out_width - width) / 2, (out_height - height) / 2, width,
                height);
  focus_set(s);
  damage_screen();
}

static bool grab_start(enum grab_kind kind, uint32_t button) {
  struct surface *s = surface_at(pointer_x, pointer_y);
  if (!s) {
    return false;
  }
  if (s == bar) {
    return false;
  }
  if (s->floating) {
    wl_list_remove(&s->floating_link);
  } else {
    // It keeps its tile as its rectangle. The other tiles take its space.
    s->floating = true;
    layout_dirty = true;
  }
  wl_list_insert(&floating_windows, &s->floating_link);
  focus_set(s);
  grab = kind;
  grab_surface = s;
  grab_button = button;
  if (GRAB_MOVE == kind) {
    grab_dx = pointer_x - s->x;
    grab_dy = pointer_y - s->y;
  } else {
    pointer_warp(s->x + s->frame_width - 1, s->y + s->frame_height - 1);
    grab_dx = s->x + s->frame_width - pointer_x;
    grab_dy = s->y + s->frame_height - pointer_y;
  }
  damage_screen();
  return true;
}

static void grab_follow(void) {
  struct surface *s = grab_surface;
  int32_t x = s->x;
  int32_t y = s->y;
  int32_t width = s->frame_width;
  int32_t height = s->frame_height;
  if (GRAB_MOVE == grab) {
    x = pointer_x - grab_dx;
    y = pointer_y - grab_dy;
  } else {
    // At least one pixel inside the border.
    width = pointer_x + grab_dx - x;
    if (width < 2 * border + 1) {
      width = 2 * border + 1;
    }
    height = pointer_y + grab_dy - y;
    if (height < 2 * border + 1) {
      height = 2 * border + 1;
    }
  }
  if (x == s->x && y == s->y && width == s->frame_width &&
      height == s->frame_height) {
    return;
  }
  surface_place(s, x, y, width, height);
  damage_screen();
}

static bool button_binding(uint32_t button) {
  if (GRAB_NONE != grab) {
    return true;
  }
  if (!(modifiers & MOD_SUPER)) {
    return false;
  }
  switch (button) {
  case OUTPUT_BUTTON_LEFT:
    return grab_start(GRAB_MOVE, button);
  case OUTPUT_BUTTON_RIGHT:
    return grab_start(GRAB_RESIZE, button);
  }
  return false;
}

// One state of the pointer from the output: sends what changed since the
// last one.
static void pointer_update(const struct output_pointer *to) {
  static const struct {
    uint32_t held;
    uint32_t button;
  } buttons[] = {
      {OUTPUT_BUTTON_LEFT, BTN_LEFT},
      {OUTPUT_BUTTON_RIGHT, BTN_RIGHT},
      {OUTPUT_BUTTON_MIDDLE, BTN_MIDDLE},
  };
  bool moved = to->x != pointer_x || to->y != pointer_y;
  if (moved) {
    if (pointer_in_frame) {
      damage_add(rect_at(pointer_x, pointer_y, POINTER_WIDTH, POINTER_HEIGHT));
    }
    pointer_x = to->x;
    pointer_y = to->y;
    // A grab follows the pointer once per frame, in frame_tick().
    if (GRAB_NONE == grab) {
      pointer_refocus(true);
      if (pointer_focus) {
        pointer_send_motion(pointer_focus);
      }
    }
    pointer_in_frame = !output_draws_pointer();
    if (pointer_in_frame) {
      damage_add(rect_at(pointer_x, pointer_y, POINTER_WIDTH, POINTER_HEIGHT));
    }
  }
  uint32_t changed = to->buttons ^ pointer_buttons;
  pointer_buttons = to->buttons;
  bool grab_ended = false;
  for (size_t i = 0; i < sizeof(buttons) / sizeof(*buttons); i++) {
    uint32_t held = buttons[i].held;
    if (!(changed & held)) {
      continue;
    }
    bool pressed = 0 != (to->buttons & held);
    if (pressed) {
      if (button_binding(held)) {
        buttons_swallowed |= held;
        continue;
      }
    } else if (buttons_swallowed & held) {
      buttons_swallowed &= ~held;
      if (GRAB_NONE != grab && grab_button == held) {
        grab_follow();
        grab = GRAB_NONE;
        grab_surface = NULL;
        grab_ended = true;
      }
      continue;
    }
    if (pointer_focus) {
      pointer_send_button(pointer_focus, buttons[i].button, pressed);
    }
  }
  // The end of a drag can leave the pointer over another window.
  if (0 != changed) {
    pointer_refocus(true);
  }
  // The client was sent no motion during the grab.
  if (grab_ended) {
    if (pointer_focus) {
      pointer_send_motion(pointer_focus);
    }
  }
  if (0 != to->wheel && GRAB_NONE == grab) {
    if (pointer_focus) {
      pointer_send_wheel(pointer_focus, to->wheel);
    }
  }
}

// Tile layout over the windows that are not floating. The first `nmaster` of
// them share the master column on the left, the rest share the stack column on
// the right, and a column's windows split its height evenly.
static void arrange(void) {
  int32_t width, height;
  output_size(&width, &height);
  int32_t n = 0;
  struct surface *s;
  wl_list_for_each(s, &surfaces, link) {
    if (!window_shown(s)) {
      continue;
    }
    if (s->floating) {
      continue;
    }
    n++;
  }
  if (0 == n) {
    return;
  }
  int32_t gap = theme.window_gap_inner;
  int32_t outer = theme.window_gap_outer;
  // The tiles start below the bar.
  int32_t top = outer;
  if (bar) {
    top += bar_rect().y1;
  }
  int32_t left = outer;
  int32_t right = width - outer;
  int32_t bottom = height - outer;
  int32_t in_master = n < nmaster ? n : nmaster;
  // A column that holds no window gives its width to the other one.
  int32_t master_width = right - left;
  int32_t stack_x = left;
  if (0 == nmaster) {
    master_width = 0;
  } else if (n > nmaster) {
    master_width = (right - left - gap) * mfact / 100;
    stack_x = left + master_width + gap;
  }
  int32_t i = 0;
  int32_t master_y = top;
  int32_t stack_y = top;
  wl_list_for_each_reverse(s, &surfaces, link) {
    if (!window_shown(s)) {
      continue;
    }
    if (s->floating) {
      continue;
    }
    if (i < nmaster) {
      int32_t left_in_column = in_master - i;
      int32_t tile_height =
          (bottom - master_y - gap * (left_in_column - 1)) / left_in_column;
      surface_place(s, left, master_y, master_width, tile_height);
      master_y += tile_height + gap;
    } else {
      int32_t left_in_column = n - i;
      int32_t tile_height =
          (bottom - stack_y - gap * (left_in_column - 1)) / left_in_column;
      surface_place(s, stack_x, stack_y, right - stack_x, tile_height);
      stack_y += tile_height + gap;
    }
    i++;
  }
  damage_screen();
}

static void floating_clamp(void) {
  int32_t out_width, out_height;
  output_size(&out_width, &out_height);
  if (out_width < 2 * border + 1 || out_height < 2 * border + 1) {
    return;
  }
  struct surface *s;
  wl_list_for_each(s, &floating_windows, floating_link) {
    int32_t width = s->frame_width;
    int32_t height = s->frame_height;
    if (width > out_width) {
      width = out_width;
    }
    if (height > out_height) {
      height = out_height;
    }
    int32_t x = s->x;
    int32_t y = s->y;
    if (x > out_width - width) {
      x = out_width - width;
    }
    if (y > out_height - height) {
      y = out_height - height;
    }
    if (x < 0) {
      x = 0;
    }
    if (y < 0) {
      y = 0;
    }
    surface_place(s, x, y, width, height);
  }
}

static void theme_reload(void);

static int frame_tick(void *data) {
  (void)data;
  // Reaps the programs spawn() started that have exited since.
  for (; waitpid(-1, NULL, WNOHANG) > 0;)
    ;

  struct output_events events;
  if (!output_poll(&events)) {
    wl_display_terminate(display);
    return 0;
  }
  if (platform_theme_changed()) {
    theme_reload();
  }
  if (events.resized) {
    floating_clamp();
    damage_screen();
    layout_dirty = true;
    struct wl_resource *output;
    wl_resource_for_each(output, &outputs) {
      output_send_mode(output);
      wl_output_send_done(output);
    }
    if (background) {
      background_send_configure();
    }
    if (bar) {
      bar_send_configure();
    }
  }

  // Keeps in `events` only the keys that go on to the focused client.
  uint32_t held = modifiers;
  size_t kept = 0;
  for (size_t i = 0; i < events.num_keys; i++) {
    struct output_key key = events.keys[i];
    if (key.pressed) {
      modifiers |= modifier_of(key.code);
    } else {
      modifiers &= ~modifier_of(key.code);
    }
    if (key.pressed) {
      if (binding(&key)) {
        swallowed[key.code] = true;
        continue;
      }
    } else if (swallowed[key.code]) {
      swallowed[key.code] = false;
      continue;
    }
    events.keys[kept] = key;
    kept++;
  }
  events.num_keys = kept;

  // The window that had the keyboard went away.
  if (!focus) {
    focus_set(focus_fallback());
  }
  // A binding is never a modifier key, so the kept keys change the modifiers
  // from `held` the way all of them did.
  if (focus) {
    for (size_t i = 0; i < events.num_keys; i++) {
      keyboard_send_key(focus, &events.keys[i]);
      uint32_t modifier = modifier_of(events.keys[i].code);
      if (0 == modifier) {
        continue;
      }
      if (events.keys[i].pressed) {
        held |= modifier;
      } else {
        held &= ~modifier;
      }
      keyboard_send_modifiers(focus, held);
    }
  }

  for (size_t i = 0; i < events.num_pointer; i++) {
    bool was_resize = GRAB_RESIZE == grab;
    pointer_update(&events.pointer[i]);
    // Remaining events in this batch hold pre-warp coordinates.
    if (!was_resize && GRAB_RESIZE == grab) {
      for (size_t j = i + 1; j < events.num_pointer; j++) {
        events.pointer[j].x = pointer_x;
        events.pointer[j].y = pointer_y;
      }
    }
  }
  // At most one configure per frame while a resize follows the pointer.
  if (GRAB_NONE != grab) {
    grab_follow();
  }

  if (layout_dirty) {
    arrange();
    if (bar) {
      bar_send_workspaces();
    }
    layout_dirty = false;
  }
  // The window under the pointer may have moved away or gone.
  pointer_refocus(false);
  if (!rect_empty(damage)) {
    if (output_can_draw()) {
      composite();
    }
  }

  struct surface *s;
  uint32_t now = time_ms();
  wl_list_for_each(s, &surfaces, link) {
    // A window on another workspace is told to draw once it is shown.
    if (s->configured) {
      if (s->workspace != workspace_current) {
        continue;
      }
    }
    struct wl_resource *callback, *next;
    wl_resource_for_each_safe(callback, next, &s->frames) {
      wl_callback_send_done(callback, now);
      wl_resource_destroy(callback);
    }
  }
  wl_event_source_timer_update(frame_timer, FRAME_MS);
  return 0;
}

static bool theme_read(struct theme *out) {
  struct theme_msgs msgs;
  bool read = theme_load(THEME_PATH, out, &msgs);
  for (int i = 0; i < msgs.count; i++) {
    LOG("theme: %s\n", msgs.line[i]);
  }
  if (msgs.dropped > 0) {
    LOG("theme: %d more problems in %s\n", msgs.dropped, THEME_PATH);
  }
  return read;
}

static void theme_apply(void) {
  border = theme.window_border;
  corner_build(&window_corner, theme.window_radius, border);
}

// Every window is told the size inside its border again: a thicker or
// thinner border changes it even where the frame stays.
static void frames_reconfigure(void) {
  struct surface *s;
  wl_list_for_each(s, &surfaces, link) {
    if (!s->toplevel) {
      continue;
    }
    if (0 == s->frame_width) {
      continue;
    }
    int32_t width = s->frame_width;
    int32_t height = s->frame_height;
    s->frame_width = 0;
    s->frame_height = 0;
    surface_place(s, s->x, s->y, width, height);
  }
}

// A file missing in the middle of a save keeps the theme there was.
static void theme_reload(void) {
  struct theme next;
  if (!theme_read(&next)) {
    return;
  }
  theme = next;
  int32_t border_was = border;
  theme_apply();
  if (border != border_was) {
    frames_reconfigure();
  }
  if (bar) {
    bar_send_configure();
  }
  layout_dirty = true;
  damage_screen();
}

// wlcomp [program...]: each program is started as a client, with no arguments.
int main(int argc, char **argv) {
  linear_init();
  platform_theme_watch();
  theme_read(&theme);
  theme_apply();
  wl_list_init(&surfaces);
  wl_list_init(&floating_windows);
  wl_list_init(&outputs);
  wl_array_init(&keyboards);
  wl_array_init(&pointers);
  display = wl_display_create();
  if (!display) {
    LOG("wl_display_create() failed: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  if (!wl_global_create(display, &wl_compositor_interface,
                        WL_COMPOSITOR_VERSION, NULL, compositor_bind)) {
    LOG("no wl_compositor global: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  if (-1 == wl_display_init_shm(display)) {
    LOG("no wl_shm global: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  if (!wl_global_create(display, &xdg_wm_base_interface, XDG_WM_BASE_VERSION,
                        NULL, wm_base_bind)) {
    LOG("no xdg_wm_base global: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  if (!wl_global_create(display, &wl_seat_interface, WL_SEAT_VERSION, NULL,
                        wl_seat_bind)) {
    LOG("no wl_seat global: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  if (!wl_global_create(display, &wp_viewporter_interface,
                        WP_VIEWPORTER_VERSION, NULL, viewporter_bind)) {
    LOG("no wp_viewporter global: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  if (!wl_global_create(display, &kiwen_background_interface,
                        KIWEN_BACKGROUND_VERSION, NULL, background_bind)) {
    LOG("no kiwen_background global: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  if (!wl_global_create(display, &kiwen_bar_interface, KIWEN_BAR_VERSION, NULL,
                        bar_bind)) {
    LOG("no kiwen_bar global: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  keymap_size = (uint32_t)strlen(keymap_xkb) + 1;
  keymap_od = platform_shared_file(keymap_xkb, keymap_size);
  if (-1 == keymap_od) {
    return 1;
  }
  if (!output_open()) {
    return 1;
  }
  damage_screen();
  // After output_open(): a client that binds it is sent the output's size.
  if (!wl_global_create(display, &wl_output_interface, WL_OUTPUT_VERSION, NULL,
                        output_bind)) {
    LOG("no wl_output global: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  if (!platform_listen(display)) {
    return 1;
  }
  frame_timer = wl_event_loop_add_timer(wl_display_get_event_loop(display),
                                        frame_tick, NULL);
  if (!frame_timer) {
    LOG("no frame timer: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  wl_event_source_timer_update(frame_timer, FRAME_MS);

  // The programs started from here inherit it. A HOME already set, as on
  // Linux, is kept.
  if (-1 == setenv("HOME", "/home/user", 0)) {
    LOG("setenv(HOME) failed: %s (errno %d)\n", strerror(errno), errno);
    return 1;
  }
  char *home = getenv("HOME");
  if (-1 == chdir(home)) {
    LOG("chdir(%s) failed: %s (errno %d)\n", home, strerror(errno), errno);
    return 1;
  }
  if (argc > 1) {
    binding_program = argv[1];
  }
  for (int i = 1; i < argc; i++) {
    if (!spawn(argv[i])) {
      return 1;
    }
  }

  wl_display_run(display);
  wl_display_destroy_clients(display);
  wl_display_destroy(display);
  return 0;
}
