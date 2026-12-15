// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "../libtheme/theme.h"
#include "../libtheme/theme_watch.h"
#include "../libui/shadow.h"
#include "../libui/ui.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/kpoll.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <syscalls.h>
#include <time.h>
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
  // Committed and not yet released: the compositor may read it at any time.
  bool busy;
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
// The watch on THEME_PATH, -1 for none, and whether it reported a change.
static int theme_od = -1;
static bool theme_changed;
static int32_t pointer_x;
// The width of one workspace's pill, and its height.
static int32_t cell_width, cell_height;
// Where text starts below the top of the bar, so that digits sit centred.
static int32_t text_y;
// The workspaces the last paint showed, left to right, and where each pill
// starts.
static uint32_t shown[WORKSPACES];
static int32_t shown_x[WORKSPACES];
static int shown_count;
// What the clock shows, in its smallest unit (a second or a minute) since
// the epoch.
static time_t clock_shown;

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
  for (int i = 0; i < shown_count; i++) {
    if (pointer_x < shown_x[i]) {
      continue;
    }
    if (pointer_x >= shown_x[i] + cell_width) {
      continue;
    }
    kiwen_bar_surface_view(role, shown[i]);
    return;
  }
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

static void buffer_release(void *data, struct wl_buffer *from) {
  (void)from;
  struct buffer *b = data;
  b->busy = false;
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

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
                                          WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  sa_close(od);
  wl_buffer_add_listener(out->buffer, &buffer_listener, out);
  out->map = map;
  out->bytes = bytes;
  out->width = width;
  out->height = height;
  out->busy = false;
  return true;
}

static void buffer_destroy(struct buffer *b) {
  if (!b->buffer) {
    return;
  }
  wl_buffer_destroy(b->buffer);
  sa_munmap(b->map, b->bytes);
  b->buffer = NULL;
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

// UTC: clockd has no timezone.
static struct timespec now(void) {
  struct timespec ts;
  if (0 != clock_gettime(CLOCK_REALTIME, &ts)) {
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
  }
  return ts;
}

// The seconds or minutes since the epoch, whichever the clock counts.
static time_t clock_unit(time_t t) {
  if (theme.bar_clock_seconds) {
    return t;
  }
  return t / 60;
}

// The compositor gives the surface this much room on every side of the
// bar, for the shadows drawn under the islands.
static int room(void) {
  return shadow_room(theme.window_shadow);
}

// One part of the bar: a rounded rectangle in bar.bg with a bar.border
// outline, the whole height of the bar.
static void island(struct ui_ctx *ui, struct buffer *b, int x, int w) {
  int edge = theme.bar_border;
  int radius = theme.bar_radius;
  int y = room();
  int h = b->height - 2 * room();
  if (edge > 0) {
    ui_fill_round(ui, x, y, w, h, radius, theme.bar_border_color);
  }
  ui_fill_round(ui, x + edge, y + edge, w - 2 * edge, h - 2 * edge,
                radius - edge, theme.bar_bg);
}

// Fills the buffer with see-through pixels, darkened under `count` islands,
// each `x[i]` from the left and `w[i]` wide, with the shadow windows get.
static void shadows_draw(struct buffer *b, const int *x, const int *w,
                         int count) {
  int size = theme.window_shadow;
  if (0 == size) {
    memset(b->map, 0, b->bytes);
    return;
  }
  float strength = (float)theme.window_shadow_opacity / 100.0f;
  int y0 = room();
  int y1 = b->height - room();
  u32 *pixels = b->map;
  for (int y = 0; y < b->height; y++) {
    for (int px = 0; px < b->width; px++) {
      float a = 0.0f;
      for (int i = 0; i < count; i++) {
        float here = shadow_alpha(x[i], y0, x[i] + w[i], y1, theme.bar_radius,
                                  size, strength, px, y);
        if (here > a) {
          a = here;
        }
      }
      // Black, so the premultiplied colour is 0 at any alpha.
      pixels[(size_t)y * (size_t)b->width + (size_t)px] =
          (u32)(a * 255.0f + 0.5f) << 24;
    }
  }
}

#define DOT_SIZE 5

// A dot DOT_SIZE across, centred on the pixel (x, y).
static void dot(struct ui_ctx *ui, int x, int y, ui_color c) {
  ui_fill_circle(ui, (float)x + 0.5f, (float)y + 0.5f, (float)DOT_SIZE / 2.0f,
                 c);
}
#define DOT_SPACE 8

// The width of the workspaces' island, and where each shown pill starts.
static int workspaces_layout(void) {
  int inset = theme.bar_border + theme.bar_spacing;
  shown_count = 0;
  for (uint32_t i = 0; i < WORKSPACES; i++) {
    bool occupied = workspaces_occupied & (1u << i);
    if (i != workspace_current && !occupied && !theme.bar_workspaces_empty) {
      continue;
    }
    shown[shown_count] = i;
    shown_x[shown_count] =
        room() + inset + shown_count * (cell_width + theme.bar_spacing);
    shown_count++;
  }
  return 2 * inset + shown_count * cell_width +
         (shown_count - 1) * theme.bar_spacing;
}

static void workspaces_draw(struct ui_ctx *ui, struct buffer *b) {
  int inset = room() + theme.bar_border + theme.bar_spacing;
  for (int k = 0; k < shown_count; k++) {
    uint32_t i = shown[k];
    int x = shown_x[k];
    char label[2] = {(char)('1' + i), '\0'};
    int label_x = x + (cell_width - ui_text_width(ui, label)) / 2;
    if (i == workspace_current) {
      ui_fill_round(ui, x, inset, cell_width, cell_height,
                    theme.bar_pill_radius, theme.bar_current_bg);
      ui_text(ui, label_x, text_y, label, theme.bar_current_fg);
      continue;
    }
    if (workspaces_occupied & (1u << i)) {
      ui_fill_round(ui, x, inset, cell_width, cell_height,
                    theme.bar_pill_radius, theme.bar_occupied_bg);
      ui_text(ui, label_x, text_y, label, theme.bar_occupied_fg);
      continue;
    }
    // An empty workspace keeps its place as a dot.
    dot(ui, x + cell_width / 2, b->height / 2, theme.bar_empty_fg);
  }
}

// What the time and date islands show.
struct clock_text {
  char hm[8], sec[8], zone[8];
  char date[32], week[8];
};

static void clock_text_fill(struct clock_text *c, const struct tm *tm) {
  strftime(c->hm, sizeof(c->hm), "%H:%M", tm);
  strftime(c->sec, sizeof(c->sec), ":%S", tm);
  strftime(c->zone, sizeof(c->zone), " %Z", tm);
  if (!theme.bar_clock_seconds) {
    c->sec[0] = '\0';
  }
  char day[8], month[8];
  strftime(day, sizeof(day), "%a", tm);
  strftime(month, sizeof(month), "%b", tm);
  snprintf(c->date, sizeof(c->date), "%s %d %s", day, tm->tm_mday, month);
  strftime(c->week, sizeof(c->week), "W%V", tm);
}

// The padding between an island's edge and its text.
static int text_pad(void) {
  return theme.bar_border + theme.bar_spacing + theme.bar_padding_x;
}

static int time_width(struct ui_ctx *ui, const struct clock_text *c) {
  return 2 * text_pad() + ui_text_width(ui, c->hm) + ui_text_width(ui, c->sec) +
         ui_text_width(ui, c->zone);
}

// Hours and minutes brightest, then the seconds, then the zone dimmest.
static void time_draw(struct ui_ctx *ui, int x, const struct clock_text *c) {
  x += text_pad();
  ui_text(ui, x, text_y, c->hm, theme.bar_time_fg);
  x += ui_text_width(ui, c->hm);
  ui_text(ui, x, text_y, c->sec, theme.bar_fg);
  x += ui_text_width(ui, c->sec);
  ui_text(ui, x, text_y, c->zone, theme.bar_empty_fg);
}

static int date_width(struct ui_ctx *ui, const struct clock_text *c) {
  return 2 * text_pad() + ui_text_width(ui, c->date) + 2 * DOT_SPACE +
         DOT_SIZE + ui_text_width(ui, c->week);
}

// The date, a dot, and the week number in the accent colour.
static void date_draw(struct ui_ctx *ui, struct buffer *b, int x,
                      const struct clock_text *c) {
  x += text_pad();
  ui_text(ui, x, text_y, c->date, theme.bar_fg);
  x += ui_text_width(ui, c->date) + DOT_SPACE;
  dot(ui, x + DOT_SIZE / 2, b->height / 2, theme.bar_empty_fg);
  x += DOT_SIZE + DOT_SPACE;
  ui_text(ui, x, text_y, c->week, theme.color_accent);
}

// Three islands on a see-through bar: the workspaces at the left, the time
// in the middle and the date and week at the right.
static void paint(struct ui_ctx *ui, struct buffer *b) {
  ui->backend.ctx = b;
  ui_begin(ui);
  time_t t = now().tv_sec;
  clock_shown = clock_unit(t);
  struct tm tm;
  gmtime_r(&t, &tm);
  struct clock_text c;
  clock_text_fill(&c, &tm);

  int w[3] = {workspaces_layout(), time_width(ui, &c), date_width(ui, &c)};
  int x[3] = {room(), (b->width - w[1]) / 2, b->width - room() - w[2]};
  shadows_draw(b, x, w, 3);
  for (int i = 0; i < 3; i++) {
    island(ui, b, x[i], w[i]);
  }
  workspaces_draw(ui, b);
  time_draw(ui, x[1], &c);
  date_draw(ui, b, x[2], &c);
  ui_end(ui);
}

// kevent identifiers.
enum { WAIT_COMPOSITOR, WAIT_THEME };

static void theme_take(int kpoll_od) {
  bool changed;
  err_t e;
  if (ERROR_SUCCESS != (e = theme_watch_take(theme_od, &changed))) {
    fprintf(stderr, "bar: stopped following %s: %s (%d)\n", THEME_PATH,
            error_name(e), e);
    struct kevent ev;
    memset(&ev, 0, sizeof(ev));
    ev.od = theme_od;
    ev.mod = KEVENT_DEL_OD;
    ev.identifier = WAIT_THEME;
    UNUSED(kpoll(kpoll_od, &ev, 1, NULL, 0));
    sa_close(theme_od);
    theme_od = -1;
  }
  if (changed) {
    theme_changed = true;
  }
}

// Handles what the compositor sent and the theme's changes, waiting at most
// until the clock shows the wrong second or minute.
static bool dispatch(int kpoll_od) {
  for (; 0 != wl_display_prepare_read(display);) {
    if (-1 == wl_display_dispatch_pending(display)) {
      return false;
    }
  }
  // EAGAIN leaves the rest queued for the next flush.
  if (-1 == wl_display_flush(display) && EAGAIN != errno) {
    wl_display_cancel_read(display);
    return false;
  }
  struct timespec t = now();
  i32 timeout_ms = (i32)((1000000000 - t.tv_nsec) / 1000000 + 1);
  if (!theme.bar_clock_seconds) {
    timeout_ms += (i32)(59 - t.tv_sec % 60) * 1000;
  }
  // Before the first configure nothing paints, so the clock can't catch up.
  // 1, not 0: kpoll() that does not wait reports no events, and the release
  // of a buffer to paint into would never be read.
  if (configured && clock_unit(t.tv_sec) != clock_shown) {
    timeout_ms = 1;
  }
  struct kevent ev[2];
  memset(ev, 0, sizeof(ev));
  size_t n = 0;
  err_t e;
  if (ERROR_SUCCESS != (e = kpoll(kpoll_od, ev, 2, &n, timeout_ms))) {
    wl_display_cancel_read(display);
    fprintf(stderr, "bar: kpoll failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  bool compositor = false;
  for (size_t i = 0; i < n; i++) {
    if (WAIT_THEME == ev[i].identifier) {
      theme_take(kpoll_od);
      continue;
    }
    compositor = true;
  }
  if (!compositor) {
    wl_display_cancel_read(display);
    if (clock_unit(now().tv_sec) != clock_shown) {
      dirty = true;
    }
    return true;
  }
  if (-1 == wl_display_read_events(display)) {
    return false;
  }
  if (-1 == wl_display_dispatch_pending(display)) {
    return false;
  }
  return true;
}

// Draws the workspaces until another surface becomes the bar. Each redraw
// goes into whichever of two buffers the compositor has released; a buffer
// is made again only when a configure changes the size.
static bool theme_read(struct theme *out);
static int32_t layout(struct ui_ctx *ui);

// The font is opened again only when the theme names another face or size,
// and a face fontd lacks keeps the one there was.
static void theme_reload(struct ui_ctx *ui) {
  struct theme next;
  // A file missing in the middle of a save keeps the theme there was.
  if (!theme_read(&next)) {
    return;
  }
  char font_was[THEME_FONT_MAX];
  int32_t size_was = theme.bar_font_size;
  strcpy(font_was, theme.font);
  theme = next;
  dirty = true;
  if (0 == strcmp(font_was, theme.font)) {
    if (size_was == theme.bar_font_size) {
      return;
    }
  }
  struct ui_font opened;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = ui_font_open_fontd(&opened, theme.font, theme.bar_font_size))) {
    fprintf(stderr,
            "bar: could not open %s at %dpx, keeping the old font: "
            "%s (%d)\n",
            theme.font, theme.bar_font_size, error_name(e), e);
    return;
  }
  ui_font_close(ui->font);
  *ui->font = opened;
}

static bool show(struct ui_ctx *ui, int32_t height, int kpoll_od) {
  struct wl_surface *surface = wl_compositor_create_surface(compositor);
  role = kiwen_bar_get_bar_surface(bar, surface, height);
  kiwen_bar_surface_add_listener(role, &role_listener, NULL);
  struct wl_pointer *pointer = wl_seat_get_pointer(seat);
  wl_pointer_add_listener(pointer, &pointer_listener, NULL);
  struct buffer buffers[2];
  memset(buffers, 0, sizeof(buffers));
  for (;;) {
    if (!dispatch(kpoll_od)) {
      fprintf(stderr, "bar: lost the compositor: %s (errno %d)\n",
              strerror(errno), errno);
      goto err_show;
    }
    if (closed) {
      break;
    }
    if (theme_changed) {
      theme_changed = false;
      theme_reload(ui);
      int32_t next = layout(ui);
      if (next != height) {
        height = next;
        kiwen_bar_surface_set_height(role, height);
      }
    }
    if (!configured) {
      continue;
    }
    if (!dirty) {
      continue;
    }
    if (configured_width <= 0 || configured_height <= 0) {
      fprintf(stderr, "bar: the compositor asked for %dx%d\n", configured_width,
              configured_height);
      goto err_show;
    }
    struct buffer *b = &buffers[0];
    if (b->busy) {
      b = &buffers[1];
    }
    // Both held: the redraw waits for a release.
    if (b->busy) {
      continue;
    }
    dirty = false;
    if (b->width != configured_width || b->height != configured_height) {
      buffer_destroy(b);
    }
    if (!b->buffer) {
      if (!buffer_create(configured_width, configured_height, b)) {
        goto err_show;
      }
    }
    paint(ui, b);
    wl_surface_attach(surface, b->buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_commit(surface);
    b->busy = true;
  }
  buffer_destroy(&buffers[0]);
  buffer_destroy(&buffers[1]);
  wl_pointer_destroy(pointer);
  kiwen_bar_surface_destroy(role);
  wl_surface_destroy(surface);
  return true;
err_show:
  buffer_destroy(&buffers[0]);
  buffer_destroy(&buffers[1]);
  wl_pointer_destroy(pointer);
  kiwen_bar_surface_destroy(role);
  wl_surface_destroy(surface);
  return false;
}

static bool theme_read(struct theme *out) {
  struct theme_msgs msgs;
  bool read = theme_load(THEME_PATH, out, &msgs);
  for (int i = 0; i < msgs.count; i++) {
    fprintf(stderr, "bar: theme: %s\n", msgs.line[i]);
  }
  if (msgs.dropped > 0) {
    fprintf(stderr, "bar: theme: %d more problems in %s\n", msgs.dropped,
            THEME_PATH);
  }
  return read;
}

// The pills and the text's baseline from the theme and the font, and the
// bar's height without the shadow room.
static int32_t layout(struct ui_ctx *ui) {
  // A pill is the digits' height plus padding, and no narrower than tall.
  int ink_top, ink_bottom;
  ui_text_ink(ui, "0123456789", &ink_top, &ink_bottom);
  cell_height = ink_bottom - ink_top + 2 * theme.bar_padding_y;
  cell_width = ui_text_width(ui, "1") + 2 * theme.bar_padding_x;
  if (cell_width < cell_height) {
    cell_width = cell_height;
  }
  int inset = theme.bar_border + theme.bar_spacing;
  text_y = room() + inset + theme.bar_padding_y - ink_top;
  return cell_height + 2 * inset;
}

int main(void) {
  err_t e;
  if (ERROR_SUCCESS != (e = theme_watch(&theme_od))) {
    fprintf(stderr, "bar: not following %s: %s (%d)\n", THEME_PATH,
            error_name(e), e);
  }
  theme_read(&theme);
  struct ui_font font;
  if (ERROR_SUCCESS !=
      (e = ui_font_open_fontd(&font, theme.font, theme.bar_font_size))) {
    fprintf(stderr, "bar: could not open %s at %dpx: %s (%d)\n", theme.font,
            theme.bar_font_size, error_name(e), e);
    return 1;
  }
  struct ui_backend backend = {canvas_begin, canvas_end, canvas_next_event,
                               NULL};
  struct ui_ctx ui;
  ui_init(&ui, backend, &font);
  int32_t height = layout(&ui);

  int kpoll_od;
  if (ERROR_SUCCESS != (e = sa_kpoll_create(&kpoll_od))) {
    fprintf(stderr, "bar: kpoll_create failed: %s (%d)\n", error_name(e), e);
    ui_font_close(&font);
    return 1;
  }
  clock_shown = clock_unit(now().tv_sec);
  if (!connect_compositor()) {
    goto err_main;
  }
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = wl_display_get_fd(display);
  ev.mod = KEVENT_ADD_OD;
  ev.flags = KEVENT_CAN_READ;
  ev.identifier = WAIT_COMPOSITOR;
  if (ERROR_SUCCESS != (e = kpoll(kpoll_od, &ev, 1, NULL, 0))) {
    fprintf(stderr, "bar: watching the compositor failed: %s (%d)\n",
            error_name(e), e);
    wl_display_disconnect(display);
    goto err_main;
  }
  if (-1 != theme_od) {
    memset(&ev, 0, sizeof(ev));
    ev.od = theme_od;
    ev.mod = KEVENT_ADD_OD;
    ev.flags = KEVENT_CAN_READ;
    ev.identifier = WAIT_THEME;
    if (ERROR_SUCCESS != (e = kpoll(kpoll_od, &ev, 1, NULL, 0))) {
      fprintf(stderr, "bar: not following %s: %s (%d)\n", THEME_PATH,
              error_name(e), e);
    }
  }
  if (!show(&ui, height, kpoll_od)) {
    wl_display_disconnect(display);
    goto err_main;
  }
  wl_display_disconnect(display);
  sa_close(kpoll_od);
  ui_font_close(&font);
  return 0;
err_main:
  sa_close(kpoll_od);
  ui_font_close(&font);
  return 1;
}
