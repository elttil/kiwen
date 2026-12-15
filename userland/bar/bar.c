// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "../libtheme/theme.h"
#include "../libui/ui.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <syscalls.h>
#include <unistd.h>
#include <wayland-client.h>

#include "kiwen-bar-client-protocol.h"

#define WORKSPACES 9
// Linux input event code of the left mouse button.
#define BTN_LEFT 0x110

#define WL_COMPOSITOR_VERSION 1
#define WL_SHM_VERSION 1
#define WL_SEAT_VERSION 1
#define KIWEN_BAR_VERSION 1

// A wl_buffer with its pixels mapped here.
struct buffer {
  struct wl_buffer *buffer;
  void *map;
  u64 bytes;
  int32_t width, height;
};

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct kiwen_bar *bar;
static struct kiwen_bar_surface *role;

// The size of the last configure, once there was one.
static bool configured;
static int32_t configured_width, configured_height;
static uint32_t workspace_current;
static uint32_t workspaces_occupied;
// Another surface became the bar.
static bool closed;
// What is shown no longer matches the last configure or workspaces.
static bool dirty;

static struct theme theme;
static int32_t pointer_x;
// The width of one workspace's pill, and its height.
static int32_t cell_width, cell_height;

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *interface,
                            uint32_t version) {
  (void)data;
  (void)version;
  if (0 == strcmp(interface, wl_compositor_interface.name)) {
    compositor = wl_registry_bind(registry, name, &wl_compositor_interface,
                                  WL_COMPOSITOR_VERSION);
  } else if (0 == strcmp(interface, wl_shm_interface.name)) {
    shm = wl_registry_bind(registry, name, &wl_shm_interface, WL_SHM_VERSION);
  } else if (0 == strcmp(interface, wl_seat_interface.name)) {
    seat =
        wl_registry_bind(registry, name, &wl_seat_interface, WL_SEAT_VERSION);
  } else if (0 == strcmp(interface, kiwen_bar_interface.name)) {
    bar = wl_registry_bind(registry, name, &kiwen_bar_interface,
                           KIWEN_BAR_VERSION);
  }
}

static void registry_global_remove(void *data, struct wl_registry *registry,
                                   uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static void role_configure(void *data, struct kiwen_bar_surface *from,
                           int32_t width, int32_t height) {
  (void)data;
  (void)from;
  configured = true;
  configured_width = width;
  configured_height = height;
  dirty = true;
}

static void role_workspaces(void *data, struct kiwen_bar_surface *from,
                            uint32_t current, uint32_t occupied) {
  (void)data;
  (void)from;
  workspace_current = current;
  workspaces_occupied = occupied;
  dirty = true;
}

static void role_closed(void *data, struct kiwen_bar_surface *from) {
  (void)data;
  (void)from;
  closed = true;
}

static const struct kiwen_bar_surface_listener role_listener = {
    .configure = role_configure,
    .workspaces = role_workspaces,
    .closed = role_closed,
};

static void pointer_enter(void *data, struct wl_pointer *from, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t x,
                          wl_fixed_t y) {
  (void)data;
  (void)from;
  (void)serial;
  (void)surface;
  (void)y;
  pointer_x = wl_fixed_to_int(x);
}

static void pointer_leave(void *data, struct wl_pointer *from, uint32_t serial,
                          struct wl_surface *surface) {
  (void)data;
  (void)from;
  (void)serial;
  (void)surface;
}

static void pointer_motion(void *data, struct wl_pointer *from, uint32_t time,
                           wl_fixed_t x, wl_fixed_t y) {
  (void)data;
  (void)from;
  (void)time;
  (void)y;
  pointer_x = wl_fixed_to_int(x);
}

// A left click on a workspace's number shows that workspace.
static void pointer_button(void *data, struct wl_pointer *from, uint32_t serial,
                           uint32_t time, uint32_t button, uint32_t state) {
  (void)data;
  (void)from;
  (void)serial;
  (void)time;
  if (BTN_LEFT != button) {
    return;
  }
  if (WL_POINTER_BUTTON_STATE_PRESSED != state) {
    return;
  }
  if (pointer_x < theme.bar_spacing) {
    return;
  }
  int32_t cell =
      (pointer_x - theme.bar_spacing) / (cell_width + theme.bar_spacing);
  if (cell >= WORKSPACES) {
    return;
  }
  kiwen_bar_surface_view(role, (uint32_t)cell);
}

static void pointer_axis(void *data, struct wl_pointer *from, uint32_t time,
                         uint32_t axis, wl_fixed_t value) {
  (void)data;
  (void)from;
  (void)time;
  (void)axis;
  (void)value;
}

// wl_pointer version 1 has no other events.
static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
};

// Connects to the compositor at /wayland and binds what this program uses.
static bool connect_compositor(void) {
  display = wl_display_connect(NULL);
  if (!display) {
    fprintf(stderr, "bar: wl_display_connect() failed: %s (errno %d)\n",
            strerror(errno), errno);
    return false;
  }
  struct wl_registry *registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &registry_listener, NULL);
  if (-1 == wl_display_roundtrip(display)) {
    fprintf(stderr, "bar: no reply from the compositor: %s (errno %d)\n",
            strerror(errno), errno);
    goto err_connect_compositor;
  }
  if (!compositor) {
    fprintf(stderr, "bar: the compositor has no wl_compositor\n");
    goto err_connect_compositor;
  }
  if (!shm) {
    fprintf(stderr, "bar: the compositor has no wl_shm\n");
    goto err_connect_compositor;
  }
  if (!seat) {
    fprintf(stderr, "bar: the compositor has no wl_seat\n");
    goto err_connect_compositor;
  }
  if (!bar) {
    fprintf(stderr, "bar: the compositor has no kiwen_bar\n");
    goto err_connect_compositor;
  }
  wl_registry_destroy(registry);
  return true;
err_connect_compositor:
  wl_registry_destroy(registry);
  wl_display_disconnect(display);
  return false;
}

static bool buffer_create(int32_t width, int32_t height, struct buffer *out) {
  int32_t stride = width * (int32_t)sizeof(u32);
  u64 bytes = (u64)stride * (u64)height;
  int od;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_shm_create(bytes, &od))) {
    fprintf(stderr, "bar: shm of %llu bytes failed: %s (%d)\n",
            (unsigned long long)bytes, error_name(e), e);
    return false;
  }
  void *map;
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, od, 0, &map))) {
    fprintf(stderr, "bar: mmap of %llu bytes failed: %s (%d)\n",
            (unsigned long long)bytes, error_name(e), e);
    sa_close(od);
    return false;
  }
  struct wl_shm_pool *pool = wl_shm_create_pool(shm, od, (int32_t)bytes);
  out->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride,
                                          WL_SHM_FORMAT_XRGB8888);
  wl_shm_pool_destroy(pool);
  sa_close(od);
  out->map = map;
  out->bytes = bytes;
  out->width = width;
  out->height = height;
  return true;
}

static void buffer_destroy(struct buffer *b) {
  wl_buffer_destroy(b->buffer);
  sa_munmap(b->map, b->bytes);
}

// The ui_backend draws into the buffer its ctx points at. The bar takes its
// input from wl_pointer, not from libui.
static ui_color *canvas_begin(void *ctx, int *out_w, int *out_h) {
  struct buffer *b = ctx;
  *out_w = b->width;
  *out_h = b->height;
  return b->map;
}

static void canvas_end(void *ctx) {
  (void)ctx;
}

static bool canvas_next_event(void *ctx, struct ui_event *out) {
  (void)ctx;
  (void)out;
  return false;
}

static void paint(struct ui_ctx *ui, struct buffer *b) {
  ui->backend.ctx = b;
  ui_begin(ui);
  ui_fill(ui, 0, 0, b->width, b->height, theme.bar_bg);
  int spacing = theme.bar_spacing;
  for (uint32_t i = 0; i < WORKSPACES; i++) {
    int x = spacing + (int)i * (cell_width + spacing);
    ui_color text = theme.bar_fg;
    if (i == workspace_current) {
      ui_fill_round(ui, x, spacing, cell_width, cell_height,
                    theme.bar_pill_radius, theme.bar_current_bg);
      text = theme.bar_current_fg;
    } else if (workspaces_occupied & (1u << i)) {
      ui_fill_round(ui, x, spacing, cell_width, cell_height,
                    theme.bar_pill_radius, theme.bar_occupied_bg);
      text = theme.bar_occupied_fg;
    }
    char label[2] = {(char)('1' + i), '\0'};
    ui_text(ui, x + theme.bar_padding_x, spacing + theme.bar_padding_y, label,
            text);
  }
  ui_end(ui);
}

// Draws the workspaces until another surface becomes the bar. Every
// configure or workspaces is answered with a new buffer; the old one goes
// once the new one is committed.
static bool show(struct ui_ctx *ui, int32_t height) {
  struct wl_surface *surface = wl_compositor_create_surface(compositor);
  role = kiwen_bar_get_bar_surface(bar, surface, height);
  kiwen_bar_surface_add_listener(role, &role_listener, NULL);
  struct wl_pointer *pointer = wl_seat_get_pointer(seat);
  wl_pointer_add_listener(pointer, &pointer_listener, NULL);
  struct buffer shown = {NULL, NULL, 0, 0, 0};
  for (;;) {
    if (-1 == wl_display_dispatch(display)) {
      fprintf(stderr, "bar: lost the compositor: %s (errno %d)\n",
              strerror(errno), errno);
      goto err_show;
    }
    if (closed) {
      break;
    }
    if (!configured) {
      continue;
    }
    if (!dirty) {
      continue;
    }
    dirty = false;
    if (configured_width <= 0 || configured_height <= 0) {
      fprintf(stderr, "bar: the compositor asked for %dx%d\n", configured_width,
              configured_height);
      goto err_show;
    }
    struct buffer next;
    if (!buffer_create(configured_width, configured_height, &next)) {
      goto err_show;
    }
    paint(ui, &next);
    wl_surface_attach(surface, next.buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(surface);
    if (shown.buffer) {
      buffer_destroy(&shown);
    }
    shown = next;
  }
  if (shown.buffer) {
    buffer_destroy(&shown);
  }
  wl_pointer_destroy(pointer);
  kiwen_bar_surface_destroy(role);
  wl_surface_destroy(surface);
  return true;
err_show:
  if (shown.buffer) {
    buffer_destroy(&shown);
  }
  wl_pointer_destroy(pointer);
  kiwen_bar_surface_destroy(role);
  wl_surface_destroy(surface);
  return false;
}

int main(void) {
  struct theme_msgs msgs;
  theme_load(THEME_PATH, &theme, &msgs);
  for (int i = 0; i < msgs.count; i++) {
    fprintf(stderr, "bar: theme: %s\n", msgs.line[i]);
  }
  if (msgs.dropped > 0) {
    fprintf(stderr, "bar: theme: %d more problems in %s\n", msgs.dropped,
            THEME_PATH);
  }
  struct ui_font font;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = ui_font_open_fontd(&font, theme.font, theme.font_size))) {
    fprintf(stderr, "bar: could not open %s at %dpx: %s (%d)\n", theme.font,
            theme.font_size, error_name(e), e);
    return 1;
  }
  struct ui_backend backend = {canvas_begin, canvas_end, canvas_next_event,
                               NULL};
  struct ui_ctx ui;
  ui_init(&ui, backend, &font);
  cell_width = ui_text_width(&ui, "1") + 2 * theme.bar_padding_x;
  cell_height = ui_font_height(&font) + 2 * theme.bar_padding_y;
  int32_t height = cell_height + 2 * theme.bar_spacing;

  if (!connect_compositor()) {
    ui_font_close(&font);
    return 1;
  }
  if (!show(&ui, height)) {
    wl_display_disconnect(display);
    ui_font_close(&font);
    return 1;
  }
  wl_display_disconnect(display);
  ui_font_close(&font);
  return 0;
}
