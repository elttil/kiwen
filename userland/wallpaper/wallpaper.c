// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "../libimage/image_decoder.h"
#include "../libtheme/theme.h"
#include "../libtheme/theme_watch.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/kpoll.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <syscalls.h>
#include <unistd.h>
#include <wayland-client.h>

#include "kiwen-background-client-protocol.h"

// wlcomp's colour where there is no wallpaper. It also shows around a
// centred or maximized image and under its transparent pixels.
#define DESKTOP_COLOUR 0xff303840u
// imagedec shrinks a larger image until it fits this square.
#define MAX_SIDE 8192
#define STDIN_PATH_MAX 1024

#define DECODER_RESIDENT_FRAMES (((u64)256 << 20) / 4096)

#define WL_COMPOSITOR_VERSION 1
#define WL_SHM_VERSION 1
#define KIWEN_BACKGROUND_VERSION 1

enum mode {
  MODE_CENTER,
  MODE_MAXIMIZE,
  MODE_STRETCH,
  MODE_TILE,
  MODE_ZOOM,
};

// The decoded image, 0xAARRGGBB, `stride` bytes from one row to the next.
// NULL pixels: none, and --theme fills the screen with theme.desktop.
struct image {
  const u8 *pixels;
  u32 width, height, stride;
};

// The screen-sized picture that is shown, one u32 per pixel and no padding.
struct canvas {
  u32 *pixels;
  u32 width, height;
};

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
static struct kiwen_background *background;

// The size of the last configure, once there was one.
static bool configured;
static int32_t configured_width, configured_height;
// Another surface became the background, or it was cleared.
static bool closed;

// --theme: the watch on THEME_PATH, -1 for none, and the last image tried.
static int theme_od = -1;
static struct theme theme;
static char tried_path[THEME_WALLPAPER_MAX];

// kevent identifiers.
enum { WAIT_COMPOSITOR, WAIT_THEME };

static void usage(void) {
  fprintf(stderr,
          "usage: wallpaper [--center|--maximize|--stretch|--tile|--zoom] "
          "file|-i|--theme\n"
          "       wallpaper --clear\n"
          "  -i, --stdin  read the file's path from the first line of stdin\n"
          "  --theme      the theme's wallpaper, again whenever it changes\n"
          "  --clear      go back to the plain colour\n"
          "The default is --zoom. The program stays running while its "
          "wallpaper is shown.\n");
}

static bool read_stdin_path(char *buf, size_t len) {
  if (!fgets(buf, (int)len, stdin)) {
    fprintf(stderr, "wallpaper: no path on stdin\n");
    return false;
  }
  buf[strcspn(buf, "\r\n")] = '\0';
  if ('\0' == buf[0]) {
    fprintf(stderr, "wallpaper: empty path on stdin\n");
    return false;
  }
  return true;
}

// Decodes `path` into a new shm, of which the first info->height rows of
// info->stride bytes are the image.
static bool decode(const char *path, int *out_shm, struct image_info *info) {
  int allocator;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_alloc_mint(sa_default_allocator(), ALLOC_TIER_BEST_EFFORT,
                         DECODER_RESIDENT_FRAMES, &allocator))) {
    fprintf(stderr, "wallpaper: no allocator for the decoder: %s (%d)\n",
            error_name(e), e);
    return false;
  }
  struct image_decoder decoder;
  e = image_decoder_spawn(&decoder, allocator, 0);
  sa_close(allocator);
  if (ERROR_SUCCESS != e) {
    fprintf(stderr, "wallpaper: could not start imagedec: %s (%d)\n",
            error_name(e), e);
    return false;
  }

  int file_shm = -1;
  u64 file_length;
  u64 out_length = (u64)MAX_SIDE * MAX_SIDE * sizeof(u32);
  if (ERROR_SUCCESS != (e = image_file_read(path, &file_shm, &file_length))) {
    fprintf(stderr, "wallpaper: %s: %s (%d)\n", path, error_name(e), e);
    goto err_decode;
  }
  if (ERROR_SUCCESS != (e = sa_shm_create(out_length, out_shm))) {
    fprintf(stderr, "wallpaper: no shm for the pixels: %s (%d)\n",
            error_name(e), e);
    goto err_decode;
  }
  if (ERROR_SUCCESS !=
      (e = image_decoder_decode(&decoder, file_shm, file_length, MAX_SIDE,
                                MAX_SIDE, *out_shm, out_length, info))) {
    fprintf(stderr, "wallpaper: %s: could not decode: %s (%d)\n", path,
            error_name(e), e);
    sa_close(*out_shm);
    goto err_decode;
  }
  sa_close(file_shm);
  image_decoder_close(&decoder);
  return true;
err_decode:
  sa_close(file_shm);
  image_decoder_close(&decoder);
  return false;
}

static void image_unload(struct image *im) {
  if (!im->pixels) {
    return;
  }
  UNUSED(sa_munmap((void *)im->pixels, (u64)im->height * im->stride));
  im->pixels = NULL;
}

// Decodes `path` and keeps it mapped: every configure draws from it again.
static bool image_load(const char *path, struct image *out) {
  int pixels;
  struct image_info info;
  if (!decode(path, &pixels, &info)) {
    return false;
  }
  void *map;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, (u64)info.height * info.stride,
                                    PROT_READ, MAP_SHARED, pixels, 0, &map))) {
    fprintf(stderr, "wallpaper: could not map the pixels: %s (%d)\n",
            error_name(e), e);
    sa_close(pixels);
    return false;
  }
  sa_close(pixels);
  out->pixels = map;
  out->width = info.width;
  out->height = info.height;
  out->stride = info.stride;
  return true;
}

static u32 blend_over(u32 px, u32 under) {
  u32 a = px >> 24;
  if (255 == a) {
    return px;
  }
  u32 r = (((px >> 16) & 0xFF) * a + ((under >> 16) & 0xFF) * (255 - a)) / 255;
  u32 g = (((px >> 8) & 0xFF) * a + ((under >> 8) & 0xFF) * (255 - a)) / 255;
  u32 b = ((px & 0xFF) * a + (under & 0xFF) * (255 - a)) / 255;
  return 0xFF000000 | r << 16 | g << 8 | b;
}

static const u32 *image_row(const struct image *im, u32 y) {
  return (const u32 *)(im->pixels + (size_t)y * im->stride);
}

static u32 lerp_px(u32 p, u32 q, u32 f) {
  u32 out = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    u32 a = (p >> shift) & 0xFF;
    u32 b = (q >> shift) & 0xFF;
    out |= ((a * (65536 - f) + b * f) >> 16) << shift;
  }
  return out;
}

// 16.16 position of output index i's centre, in [0, src - 1].
static u32 sample_at(u32 i, u32 src, u32 dst) {
  i64 s = (i64)((2 * (u64)i + 1) * src * 65536 / (2 * (u64)dst)) - 32768;
  i64 max = (i64)(src - 1) << 16;
  return (u32)(s < 0 ? 0 : s > max ? max : s);
}

// The image's rectangle (cx, cy, cw, ch) onto the canvas at (dx, dy, dw, dh):
// a box average when shrinking, bilinear when enlarging.
static void scale(const struct image *im, const struct canvas *c, u32 cx,
                  u32 cy, u32 cw, u32 ch, u32 dx, u32 dy, u32 dw, u32 dh) {
  bool enlarge = cw <= dw && ch <= dh && (cw < dw || ch < dh);
  for (u32 r = 0; r < dh; r++) {
    u32 *out = &c->pixels[(size_t)(dy + r) * c->width + dx];
    if (enlarge) {
      u32 sy = sample_at(r, ch, dh);
      u32 y0 = cy + (sy >> 16);
      u32 y1 = y0 + 1 < cy + ch ? y0 + 1 : y0;
      const u32 *top = image_row(im, y0);
      const u32 *bottom = image_row(im, y1);
      for (u32 col = 0; col < dw; col++) {
        u32 sx = sample_at(col, cw, dw);
        u32 x0 = cx + (sx >> 16);
        u32 x1 = x0 + 1 < cx + cw ? x0 + 1 : x0;
        u32 upper = lerp_px(top[x0], top[x1], sx & 0xFFFF);
        u32 lower = lerp_px(bottom[x0], bottom[x1], sx & 0xFFFF);
        out[col] =
            blend_over(lerp_px(upper, lower, sy & 0xFFFF), DESKTOP_COLOUR);
      }
      continue;
    }
    u32 y0 = cy + (u32)((u64)r * ch / dh);
    u32 y1 = cy + (u32)((u64)(r + 1) * ch / dh);
    y1 = y1 > y0 ? y1 : y0 + 1;
    for (u32 col = 0; col < dw; col++) {
      u32 x0 = cx + (u32)((u64)col * cw / dw);
      u32 x1 = cx + (u32)((u64)(col + 1) * cw / dw);
      x1 = x1 > x0 ? x1 : x0 + 1;
      u64 sum[4] = {0, 0, 0, 0};
      for (u32 y = y0; y < y1; y++) {
        const u32 *row = image_row(im, y);
        for (u32 x = x0; x < x1; x++) {
          u32 p = row[x];
          sum[0] += p & 0xFF;
          sum[1] += (p >> 8) & 0xFF;
          sum[2] += (p >> 16) & 0xFF;
          sum[3] += p >> 24;
        }
      }
      u64 n = (u64)(y1 - y0) * (x1 - x0);
      u32 p = (u32)(sum[0] / n) | (u32)(sum[1] / n) << 8 |
              (u32)(sum[2] / n) << 16 | (u32)(sum[3] / n) << 24;
      out[col] = blend_over(p, DESKTOP_COLOUR);
    }
  }
}

// One axis of --center: crop what overflows, centre what does not.
static void center_span(u32 src, u32 dst, u32 *crop_at, u32 *len,
                        u32 *place_at) {
  *len = src < dst ? src : dst;
  *crop_at = src > dst ? (src - dst) / 2 : 0;
  *place_at = dst > src ? (dst - src) / 2 : 0;
}

static void paint(const struct image *im, enum mode mode,
                  const struct canvas *c) {
  u32 fw = c->width, fh = c->height;
  u32 sw = im->width, sh = im->height;
  for (size_t i = 0; i < (size_t)fw * fh; i++) {
    c->pixels[i] = DESKTOP_COLOUR;
  }
  switch (mode) {
  case MODE_CENTER: {
    u32 cx, cw, dx, cy, ch, dy;
    center_span(sw, fw, &cx, &cw, &dx);
    center_span(sh, fh, &cy, &ch, &dy);
    scale(im, c, cx, cy, cw, ch, dx, dy, cw, ch);
    return;
  }
  case MODE_MAXIMIZE: {
    u32 dw = fw, dh = fh;
    if ((u64)sw * fh > (u64)sh * fw) {
      dh = (u32)((u64)sh * fw / sw);
    } else {
      dw = (u32)((u64)sw * fh / sh);
    }
    dw = dw ? dw : 1;
    dh = dh ? dh : 1;
    scale(im, c, 0, 0, sw, sh, (fw - dw) / 2, (fh - dh) / 2, dw, dh);
    return;
  }
  case MODE_STRETCH:
    scale(im, c, 0, 0, sw, sh, 0, 0, fw, fh);
    return;
  case MODE_TILE:
    for (u32 y = 0; y < fh; y++) {
      const u32 *row = image_row(im, y % sh);
      u32 *out = &c->pixels[(size_t)y * fw];
      for (u32 x = 0; x < fw; x++) {
        out[x] = blend_over(row[x % sw], DESKTOP_COLOUR);
      }
    }
    return;
  case MODE_ZOOM: {
    u32 cw = sw, ch = sh;
    if ((u64)sw * fh > (u64)sh * fw) {
      cw = (u32)((u64)sh * fw / fh);
    } else {
      ch = (u32)((u64)sw * fh / fw);
    }
    cw = cw ? cw : 1;
    ch = ch ? ch : 1;
    scale(im, c, (sw - cw) / 2, (sh - ch) / 2, cw, ch, 0, 0, fw, fh);
    return;
  }
  }
  abort();
}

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
  } else if (0 == strcmp(interface, kiwen_background_interface.name)) {
    background = wl_registry_bind(registry, name, &kiwen_background_interface,
                                  KIWEN_BACKGROUND_VERSION);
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

static void role_configure(void *data, struct kiwen_background_surface *role,
                           int32_t width, int32_t height) {
  (void)data;
  (void)role;
  configured = true;
  configured_width = width;
  configured_height = height;
}

static void role_closed(void *data, struct kiwen_background_surface *role) {
  (void)data;
  (void)role;
  closed = true;
}

static const struct kiwen_background_surface_listener role_listener = {
    .configure = role_configure,
    .closed = role_closed,
};

// Connects to the compositor at /wayland and binds what this program uses.
static bool connect_compositor(void) {
  display = wl_display_connect(NULL);
  if (!display) {
    fprintf(stderr, "wallpaper: wl_display_connect() failed: %s (errno %d)\n",
            strerror(errno), errno);
    return false;
  }
  struct wl_registry *registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &registry_listener, NULL);
  if (-1 == wl_display_roundtrip(display)) {
    fprintf(stderr, "wallpaper: no reply from the compositor: %s (errno %d)\n",
            strerror(errno), errno);
    goto err_connect_compositor;
  }
  if (!compositor) {
    fprintf(stderr, "wallpaper: the compositor has no wl_compositor\n");
    goto err_connect_compositor;
  }
  if (!shm) {
    fprintf(stderr, "wallpaper: the compositor has no wl_shm\n");
    goto err_connect_compositor;
  }
  if (!background) {
    fprintf(stderr, "wallpaper: the compositor has no kiwen_background\n");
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
    fprintf(stderr, "wallpaper: shm of %llu bytes failed: %s (%d)\n",
            (unsigned long long)bytes, error_name(e), e);
    return false;
  }
  void *map;
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, od, 0, &map))) {
    fprintf(stderr, "wallpaper: mmap of %llu bytes failed: %s (%d)\n",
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

static bool theme_read(struct theme *out) {
  struct theme_msgs msgs;
  bool read = theme_load(THEME_PATH, out, &msgs);
  for (int i = 0; i < msgs.count; i++) {
    fprintf(stderr, "wallpaper: theme: %s\n", msgs.line[i]);
  }
  if (msgs.dropped > 0) {
    fprintf(stderr, "wallpaper: theme: %d more problems in %s\n", msgs.dropped,
            THEME_PATH);
  }
  return read;
}

static bool theme_take(int kpoll_od) {
  bool changed;
  err_t e;
  if (ERROR_SUCCESS != (e = theme_watch_take(theme_od, &changed))) {
    fprintf(stderr, "wallpaper: stopped following %s: %s (%d)\n", THEME_PATH,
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
  return changed;
}

// True when what is drawn changed. Until an image decodes it is tried again
// on every change, with theme.desktop shown meanwhile.
static bool theme_reload(struct image *im) {
  struct theme next;
  // A file missing in the middle of a save keeps what is drawn.
  if (!theme_read(&next)) {
    return false;
  }
  theme = next;
  if (im->pixels) {
    if (0 == strcmp(theme.wallpaper, tried_path)) {
      return false;
    }
  }
  strcpy(tried_path, theme.wallpaper);
  image_unload(im);
  UNUSED(image_load(theme.wallpaper, im));
  return true;
}

// wl_display_dispatch() that also wakes for a change to the theme.
static bool dispatch(int kpoll_od, bool *out_theme_changed) {
  *out_theme_changed = false;
  for (; 0 != wl_display_prepare_read(display);) {
    if (-1 == wl_display_dispatch_pending(display)) {
      return false;
    }
  }
  if (-1 == wl_display_flush(display)) {
    // EAGAIN leaves the rest queued for the next flush.
    if (EAGAIN != errno) {
      wl_display_cancel_read(display);
      return false;
    }
  }
  struct kevent ev[2];
  memset(ev, 0, sizeof(ev));
  size_t n = 0;
  err_t e;
  if (ERROR_SUCCESS != (e = kpoll(kpoll_od, ev, 2, &n, -1))) {
    wl_display_cancel_read(display);
    fprintf(stderr, "wallpaper: kpoll failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  bool compositor = false;
  for (size_t i = 0; i < n; i++) {
    if (WAIT_THEME == ev[i].identifier) {
      if (theme_take(kpoll_od)) {
        *out_theme_changed = true;
      }
      continue;
    }
    compositor = true;
  }
  if (!compositor) {
    wl_display_cancel_read(display);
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

// Shows `im` as the background until another surface takes over. Every
// configure is answered with a new buffer of its size; the old one goes once
// the new one is committed.
static bool show(struct image *im, enum mode mode, int kpoll_od) {
  struct wl_surface *surface = wl_compositor_create_surface(compositor);
  struct kiwen_background_surface *role =
      kiwen_background_get_background_surface(background, surface);
  kiwen_background_surface_add_listener(role, &role_listener, NULL);
  struct buffer shown = {NULL, NULL, 0, 0, 0};
  bool repaint = false;
  for (;;) {
    bool theme_changed;
    if (!dispatch(kpoll_od, &theme_changed)) {
      fprintf(stderr, "wallpaper: lost the compositor: %s (errno %d)\n",
              strerror(errno), errno);
      goto err_show;
    }
    if (closed) {
      break;
    }
    if (theme_changed) {
      if (theme_reload(im)) {
        repaint = true;
      }
    }
    if (!configured) {
      continue;
    }
    if (!repaint) {
      if (configured_width == shown.width) {
        if (configured_height == shown.height) {
          continue;
        }
      }
    }
    repaint = false;
    if (configured_width <= 0 || configured_height <= 0) {
      fprintf(stderr, "wallpaper: the compositor asked for %dx%d\n",
              configured_width, configured_height);
      goto err_show;
    }
    struct buffer next;
    if (!buffer_create(configured_width, configured_height, &next)) {
      goto err_show;
    }
    struct canvas c = {next.map, (u32)next.width, (u32)next.height};
    if (im->pixels) {
      paint(im, mode, &c);
    } else {
      for (size_t i = 0; i < (size_t)c.width * c.height; i++) {
        c.pixels[i] = theme.desktop;
      }
    }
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
  kiwen_background_surface_destroy(role);
  wl_surface_destroy(surface);
  return true;
err_show:
  if (shown.buffer) {
    buffer_destroy(&shown);
  }
  kiwen_background_surface_destroy(role);
  wl_surface_destroy(surface);
  return false;
}

static bool clear(void) {
  kiwen_background_clear(background);
  if (-1 == wl_display_roundtrip(display)) {
    fprintf(stderr, "wallpaper: lost the compositor: %s (errno %d)\n",
            strerror(errno), errno);
    return false;
  }
  return true;
}

int main(int argc, char **argv) {
  static const struct {
    const char *flag;
    enum mode mode;
  } modes[] = {
      {"--center", MODE_CENTER},   {"--maximize", MODE_MAXIMIZE},
      {"--stretch", MODE_STRETCH}, {"--tile", MODE_TILE},
      {"--zoom", MODE_ZOOM},
  };
  enum mode mode = MODE_ZOOM;
  const char *path = NULL;
  bool to_clear = false;
  bool from_stdin = false;
  bool from_theme = false;
  for (int i = 1; i < argc; i++) {
    if (0 == strcmp(argv[i], "--theme")) {
      from_theme = true;
      continue;
    }
    if (0 == strcmp(argv[i], "-i") || 0 == strcmp(argv[i], "--stdin")) {
      from_stdin = true;
      continue;
    }
    if (0 == strcmp(argv[i], "--clear")) {
      to_clear = true;
      continue;
    }
    bool matched = false;
    for (size_t m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
      if (0 == strcmp(argv[i], modes[m].flag)) {
        mode = modes[m].mode;
        matched = true;
      }
    }
    if (matched) {
      continue;
    }
    if ('-' == argv[i][0] || path) {
      usage();
      return 1;
    }
    path = argv[i];
  }

  if (to_clear) {
    if (path || from_stdin) {
      usage();
      return 1;
    }
    if (!connect_compositor()) {
      return 1;
    }
    if (!clear()) {
      wl_display_disconnect(display);
      return 1;
    }
    wl_display_disconnect(display);
    return 0;
  }

  char stdin_path[STDIN_PATH_MAX];
  if (from_stdin) {
    if (path) {
      usage();
      return 1;
    }
    if (!read_stdin_path(stdin_path, sizeof(stdin_path))) {
      return 1;
    }
    path = stdin_path;
  }
  if (from_theme) {
    if (path) {
      usage();
      return 1;
    }
    err_t e;
    if (ERROR_SUCCESS != (e = theme_watch(&theme_od))) {
      fprintf(stderr, "wallpaper: not following %s: %s (%d)\n", THEME_PATH,
              error_name(e), e);
    }
    theme_read(&theme);
    strcpy(tried_path, theme.wallpaper);
    path = tried_path;
  }
  if (!path) {
    usage();
    return 1;
  }

  // Before connecting: a file that does not decode leaves the background as
  // it was. --theme takes the background anyway, so that it still hears of
  // another client taking it over.
  struct image im = {NULL, 0, 0, 0};
  if (!image_load(path, &im)) {
    if (!from_theme) {
      return 1;
    }
  }
  if (!connect_compositor()) {
    return 1;
  }
  int kpoll_od;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_kpoll_create(&kpoll_od))) {
    fprintf(stderr, "wallpaper: kpoll_create failed: %s (%d)\n", error_name(e),
            e);
    wl_display_disconnect(display);
    return 1;
  }
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = wl_display_get_fd(display);
  ev.mod = KEVENT_ADD_OD;
  ev.flags = KEVENT_CAN_READ;
  ev.identifier = WAIT_COMPOSITOR;
  if (ERROR_SUCCESS != (e = kpoll(kpoll_od, &ev, 1, NULL, 0))) {
    fprintf(stderr, "wallpaper: watching the compositor failed: %s (%d)\n",
            error_name(e), e);
    goto err_main;
  }
  if (-1 != theme_od) {
    memset(&ev, 0, sizeof(ev));
    ev.od = theme_od;
    ev.mod = KEVENT_ADD_OD;
    ev.flags = KEVENT_CAN_READ;
    ev.identifier = WAIT_THEME;
    if (ERROR_SUCCESS != (e = kpoll(kpoll_od, &ev, 1, NULL, 0))) {
      fprintf(stderr, "wallpaper: not following %s: %s (%d)\n", THEME_PATH,
              error_name(e), e);
    }
  }
  if (!show(&im, mode, kpoll_od)) {
    goto err_main;
  }
  sa_close(kpoll_od);
  wl_display_disconnect(display);
  return 0;
err_main:
  sa_close(kpoll_od);
  wl_display_disconnect(display);
  return 1;
}
