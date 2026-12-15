// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "../libimage/image_decoder.h"
#include "../libtheme/theme.h"
#include "../libtheme/theme_watch.h"
#include "../libui/ui_window.h"

#include <dirent.h>
#include <log.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/tsc.h>
#include <syscalls.h>
#include <unistd.h>

#define LOG(fmt, ...) logmsg("siv", fmt, ##__VA_ARGS__)

// One line per request: file read, and submit to reply as seen by a frame.
#define SIV_TIMING_LOG 1

#define SIV_DEFAULT_W 800
#define SIV_DEFAULT_H 600
#define SIV_FPS 30

#define SIV_THUMB 128
#define SIV_CELL (SIV_THUMB + 16)
// The most one shm mapping may be (ALLOC_MAX_RESERVATION) at 4 bytes a pixel.
#define SIV_FULL_MAX 8192
// Each request in flight is a decoder child. Prefetch leaves one for the
// image being looked at.
#define SIV_MAX_IN_FLIGHT 4
#define SIV_STARTS_PER_FRAME 2
#define SIV_ATTEMPTS 2
#define SIV_DOUBLE_CLICK_US 400000
#define SIV_SETTLE_US 150000

#define SIV_THUMB_BUDGET ((u64)32 << 20)
#define SIV_FULL_BUDGET ((u64)256 << 20)

#define SIV_DECODER_RESIDENT_FRAMES (((u64)512 << 20) / 4096)

#define SIV_BG 0xFF101010
#define SIV_BAR 0xFF242424
#define SIV_TEXT 0xFFDDDDDD
#define SIV_DIM 0xFF8A8A8A
#define SIV_CELL_BG 0xFF1A1A1A
#define SIV_HOVER 0xFF343434
#define SIV_SELECT 0xFF5294E2
#define SIV_MARK 0xFFE5A50A

#define NONE SIZE_MAX

enum load_state { LOAD_EMPTY, LOAD_PENDING, LOAD_READY, LOAD_FAILED };

struct pixels {
  enum load_state state;
  bool thumb;
  struct image_job job;
  int out_shm;
  const u32 *px;
  u64 map_length;
  struct image_info info;
  int attempts;
  err_t error;
  u64 used; // frame it was last wanted; the LRU key
  u64 start_us;
  u64 read_us;
  size_t queued;
};

struct picture {
  char *path;
  const char *name;
  bool marked;
  struct pixels thumb;
  struct pixels full;
};

static struct picture *pictures;
static size_t picture_count;
static size_t picture_cap;

static size_t current;
static bool grid_mode;
static size_t grid_top_row;
static u64 frame_no;
static int starts_this_frame;

static u64 thumb_bytes;
static u64 full_bytes;

static struct image_decoder decoder;
static int decoder_allocator = -1;
static bool decoder_up;
static size_t jobs_in_flight;
static u32 decoder_flags;
// Hover follows the pointer only once it has moved since the last key.
static bool pointer_live;
static int pointer_x = -1, pointer_y = -1;
static size_t last_click = NONE;
static u64 last_click_us;

static u64 now_us(void) {
  u64 mhz = tsc_mhz_cached();
  return mhz ? rdtsc_cycles() / mhz : 0;
}

static void pixels_init(struct pixels *p, bool thumb) {
  memset(p, 0, sizeof(*p));
  p->state = LOAD_EMPTY;
  p->thumb = thumb;
  p->job.reply = -1;
  p->out_shm = -1;
}

static void display_forget(const u32 *px);

static void pixels_free(struct pixels *p) {
  if (LOAD_PENDING == p->state) {
    jobs_in_flight--;
  }
  image_decoder_cancel(&p->job);
  close(p->out_shm);
  if (p->px) {
    display_forget(p->px);
    UNUSED(sa_munmap((void *)p->px, p->map_length));
    *(p->thumb ? &thumb_bytes : &full_bytes) -= p->map_length;
  }
  int attempts = p->attempts;
  pixels_init(p, p->thumb);
  p->attempts = attempts;
}

static bool decoder_start(void) {
  if (decoder_up) {
    return true;
  }
  image_decoder_close(&decoder);
  err_t e;
  if (ERROR_SUCCESS !=
      (e = image_decoder_spawn(&decoder, decoder_allocator, decoder_flags))) {
    LOG("could not spawn imagedec: %s (%d)\n", error_name(e), e);
    return false;
  }
  decoder_up = true;
  return true;
}

// A retry goes alone, so its failure is its own. `reserve` slots are left
// for someone else.
static bool may_start(const struct pixels *p, size_t reserve) {
  return LOAD_EMPTY == p->state && starts_this_frame < SIV_STARTS_PER_FRAME &&
         jobs_in_flight + reserve < SIV_MAX_IN_FLIGHT &&
         (0 == p->attempts || 0 == jobs_in_flight);
}

static void load_start(struct pixels *p, const char *path) {
  pixels_free(p);
  starts_this_frame++;
  if (!decoder_start()) {
    p->state = LOAD_FAILED;
    p->error = ERROR_GENERIC_TODO;
    return;
  }
  u32 max = p->thumb ? SIV_THUMB : SIV_FULL_MAX;

  err_t e;
  int file_shm;
  u64 file_length;
  p->start_us = now_us();
  if (ERROR_SUCCESS != (e = image_file_read(path, &file_shm, &file_length))) {
    LOG("%s: could not read: %s (%d)\n", path, error_name(e), e);
    p->state = LOAD_FAILED;
    p->error = e;
    return;
  }
  p->read_us = now_us();
  u64 out_length = (u64)max * max * 4;
  if (ERROR_SUCCESS != (e = sa_shm_create(out_length, &p->out_shm))) {
    LOG("%s: no memory for %ux%u: %s (%d)\n", path, max, max, error_name(e), e);
    close(file_shm);
    p->out_shm = -1;
    p->state = LOAD_FAILED;
    p->error = e;
    return;
  }
  e = image_decoder_submit(&decoder, file_shm, file_length, max, max,
                           p->out_shm, out_length, &p->job);
  close(file_shm);
  if (ERROR_SUCCESS != e) {
    LOG("%s: submit failed: %s (%d)\n", path, error_name(e), e);
    pixels_free(p);
    // The decoder died on an earlier job; this one is retried after a respawn.
    if (ERROR_IPC_CHANNEL_CLOSED == e) {
      decoder_up = false;
      return;
    }
    p->state = LOAD_FAILED;
    p->error = e;
    return;
  }
  p->state = LOAD_PENDING;
  p->queued = jobs_in_flight++;
}

static void log_timing(const struct pixels *p, const char *path, err_t e) {
  if (!SIV_TIMING_LOG) {
    return;
  }
  u64 now = now_us();
  u64 read = p->read_us - p->start_us;
  u64 wait = now - p->read_us;
  LOG("%s: %ux%u -> %ux%u, %s, read %lu.%lu ms, decode %lu.%lu ms, "
      "%zu queued ahead\n",
      path, p->info.source_width, p->info.source_height, p->info.width,
      p->info.height, error_name(e), (unsigned long)(read / 1000),
      (unsigned long)(read % 1000 / 100), (unsigned long)(wait / 1000),
      (unsigned long)(wait % 1000 / 100), p->queued);
}

static void load_poll(struct pixels *p, const char *path) {
  if (LOAD_PENDING != p->state) {
    return;
  }
  err_t e = image_decoder_result(&p->job, false, &p->info);
  if (ERROR_READ_WOULD_BLOCK == e) {
    return;
  }
  log_timing(p, path, e);
  jobs_in_flight--;
  p->state = LOAD_EMPTY;
  if (ERROR_SUCCESS == e) {
    u64 length = (u64)p->info.stride * p->info.height;
    void *map;
    if (ERROR_SUCCESS != (e = sa_mmap(NULL, length, PROT_READ, MAP_SHARED,
                                      p->out_shm, 0, &map))) {
      LOG("%s: could not map the pixels: %s (%d)\n", path, error_name(e), e);
      pixels_free(p);
      p->state = LOAD_FAILED;
      p->error = e;
      return;
    }
    close(p->out_shm);
    p->out_shm = -1;
    p->px = map;
    p->map_length = length;
    *(p->thumb ? &thumb_bytes : &full_bytes) += length;
    p->state = LOAD_READY;
    return;
  }

  pixels_free(p);
  // Parallel decodes share one budget, so either may be another job's fault.
  bool contended = p->queued > 0 || jobs_in_flight > 0;
  if ((ERROR_IPC_CHANNEL_CLOSED == e || (ERROR_NO_MEMORY == e && contended)) &&
      ++p->attempts < SIV_ATTEMPTS) {
    return;
  }
  if (ERROR_IPC_CHANNEL_CLOSED == e) {
    LOG("%s: imagedec died decoding it\n", path);
  } else {
    LOG("%s: could not decode: %s (%d)\n", path, error_name(e), e);
  }
  p->state = LOAD_FAILED;
  p->error = e;
}

// Every frame in either mode, so a finished job frees its slot. Nothing is
// cancelled: a decoder child runs to the end regardless, so its result is
// kept.
static void collect(void) {
  for (size_t i = 0; i < picture_count; i++) {
    load_poll(&pictures[i].thumb, pictures[i].path);
    load_poll(&pictures[i].full, pictures[i].path);
  }
}

// Least recently wanted first; anything wanted this frame stays.
static void evict(bool thumbs) {
  u64 *bytes = thumbs ? &thumb_bytes : &full_bytes;
  u64 budget = thumbs ? SIV_THUMB_BUDGET : SIV_FULL_BUDGET;
  while (*bytes > budget) {
    struct pixels *oldest = NULL;
    for (size_t i = 0; i < picture_count; i++) {
      struct pixels *p = thumbs ? &pictures[i].thumb : &pictures[i].full;
      if (LOAD_READY == p->state && p->used != frame_no &&
          (!oldest || p->used < oldest->used)) {
        oldest = p;
      }
    }
    if (!oldest) {
      return;
    }
    pixels_free(oldest);
  }
}

// --- the file list ---

static bool is_image_name(const char *name) {
  static const char *const exts[] = {"jpg", "jpeg", "png", "bmp", "gif",
                                     "ppm", "pgm",  "pnm", "tga"};
  const char *dot = strrchr(name, '.');
  if (!dot) {
    return false;
  }
  for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
    if (0 == strcasecmp(dot + 1, exts[i])) {
      return true;
    }
  }
  return false;
}

static bool add_picture(char *path) {
  if (picture_count == picture_cap) {
    size_t cap = picture_cap ? picture_cap * 2 : 64;
    struct picture *grown = realloc(pictures, cap * sizeof(*grown));
    if (!grown) {
      return false;
    }
    pictures = grown;
    picture_cap = cap;
  }
  struct picture *p = &pictures[picture_count++];
  p->path = path;
  const char *slash = strrchr(path, '/');
  p->name = slash ? slash + 1 : path;
  p->marked = false;
  pixels_init(&p->thumb, true);
  pixels_init(&p->full, false);
  return true;
}

static int compare_names(const void *a, const void *b) {
  return strcmp(*(char *const *)a, *(char *const *)b);
}

static void add_directory(const char *dir) {
  DIR *d = opendir(dir);
  if (!d) {
    LOG("%s: could not open\n", dir);
    return;
  }
  char **names = NULL;
  size_t count = 0, cap = 0;
  struct dirent *ent;
  while ((ent = readdir(d))) {
    if ('.' == ent->d_name[0] || !is_image_name(ent->d_name)) {
      continue;
    }
    if (count == cap) {
      cap = cap ? cap * 2 : 64;
      char **grown = realloc(names, cap * sizeof(*grown));
      if (!grown) {
        break;
      }
      names = grown;
    }
    size_t dir_len = strlen(dir);
    bool slash = dir_len > 0 && '/' == dir[dir_len - 1];
    size_t len = dir_len + 1 + strlen(ent->d_name) + 1;
    char *path = malloc(len);
    if (!path) {
      break;
    }
    snprintf(path, len, "%s%s%s", dir, slash ? "" : "/", ent->d_name);
    names[count++] = path;
  }
  closedir(d);
  qsort(names, count, sizeof(*names), compare_names);
  for (size_t i = 0; i < count; i++) {
    if (!add_picture(names[i])) {
      free(names[i]);
    }
  }
  free(names);
}

static void add_argument(const char *arg) {
  struct stat st;
  if (0 == stat(arg, &st) && S_ISDIR(st.st_mode)) {
    add_directory(arg);
    return;
  }
  char *path = strdup(arg);
  if (path && !add_picture(path)) {
    free(path);
  }
}

// --- drawing ---

static void blit(struct ui_ctx *ui, const struct pixels *p, int x, int y,
                 int clip_h) {
  int w = (int)p->info.width;
  int h = (int)p->info.height;
  int x0 = x < 0 ? 0 : x;
  int x1 = x + w > ui->fb_w ? ui->fb_w : x + w;
  int y_end = clip_h < ui->fb_h ? clip_h : ui->fb_h;
  for (int row = 0; row < h; row++) {
    int dy = y + row;
    if (dy < 0 || dy >= y_end) {
      continue;
    }
    const u32 *src =
        (const u32 *)((const u8 *)p->px + (u64)row * p->info.stride);
    u32 *dst = ui->fb + (size_t)dy * ui->fb_w;
    for (int dx = x0; dx < x1; dx++) {
      u32 s = src[dx - x];
      u32 a = s >> 24;
      if (255 == a) {
        dst[dx] = s;
        continue;
      }
      u32 d = dst[dx];
      u32 r = (((s >> 16) & 0xFF) * a + ((d >> 16) & 0xFF) * (255 - a)) / 255;
      u32 g = (((s >> 8) & 0xFF) * a + ((d >> 8) & 0xFF) * (255 - a)) / 255;
      u32 b = ((s & 0xFF) * a + (d & 0xFF) * (255 - a)) / 255;
      dst[dx] = 0xFF000000 | r << 16 | g << 8 | b;
    }
  }
}

static int bar_height(struct ui_ctx *ui) {
  return ui_font_height(ui->font) + 8;
}

static void draw_bar(struct ui_ctx *ui, const char *left, const char *right) {
  int h = bar_height(ui);
  int y = ui->fb_h - h;
  ui_fill(ui, 0, y, ui->fb_w, h, SIV_BAR);
  ui_text(ui, 6, y + 4, left, SIV_TEXT);
  int rw = ui_text_width(ui, right);
  ui_fill(ui, ui->fb_w - rw - 12, y, rw + 12, h, SIV_BAR);
  ui_text(ui, ui->fb_w - rw - 6, y + 4, right, SIV_DIM);
}

static void draw_centered(struct ui_ctx *ui, int area_h, const char *s,
                          ui_color c) {
  int w = ui_text_width(ui, s);
  ui_text(ui, (ui->fb_w - w) / 2, (area_h - ui_font_height(ui->font)) / 2, s,
          c);
}

static size_t marked_count(void) {
  size_t n = 0;
  for (size_t i = 0; i < picture_count; i++) {
    n += pictures[i].marked;
  }
  return n;
}

static void status_right(char *buf, size_t len, const char *extra) {
  size_t marks = marked_count();
  if (marks) {
    snprintf(buf, len, "%s%s%zu marked  %zu/%zu", extra, *extra ? "  " : "",
             marks, current + 1, picture_count);
  } else {
    snprintf(buf, len, "%s%s%zu/%zu", extra, *extra ? "  " : "", current + 1,
             picture_count);
  }
}

// --- the single image's display buffer ---

// The viewport, rendered from whichever decode of the image is best. Rebuilt
// only when what it shows changes.
struct display {
  u32 *px;
  int w, h;
  int *cols; // w + 1 source column bounds
  int *rows; // h + 1 source row bounds
  bool valid;
  bool smooth;
  const u32 *src;
  double scale, cx, cy;
  u64 changed_us;
};

static struct display display;

static void display_forget(const u32 *px) {
  if (display.src == px) {
    display.valid = false;
  }
}

static bool display_size(int w, int h) {
  if (display.w == w && display.h == h && display.px) {
    return true;
  }
  free(display.px);
  free(display.cols);
  free(display.rows);
  display.px = malloc((size_t)w * h * sizeof(u32));
  display.cols = malloc(((size_t)w + 1) * sizeof(int));
  display.rows = malloc(((size_t)h + 1) * sizeof(int));
  display.valid = false;
  if (!display.px || !display.cols || !display.rows) {
    display.w = display.h = 0;
    return false;
  }
  display.w = w;
  display.h = h;
  return true;
}

// Source bounds of each destination column (or row) at `per_px` source
// pixels per destination pixel, starting from `origin`.
static void bounds(int *out, int n, double origin, double per_px) {
  for (int i = 0; i <= n; i++) {
    out[i] = (int)floor(origin + i * per_px);
  }
}

static u32 over_bg(u64 r, u64 g, u64 b, u64 a, u64 n) {
  u32 bg = SIV_BG;
  u64 bgr = (bg >> 16) & 0xFF, bgg = (bg >> 8) & 0xFF, bgb = bg & 0xFF;
  // Channels are straight alpha, so each is weighted by its own alpha first.
  u64 out_r = (r + bgr * (255 * n - a)) / (255 * n);
  u64 out_g = (g + bgg * (255 * n - a)) / (255 * n);
  u64 out_b = (b + bgb * (255 * n - a)) / (255 * n);
  return 0xFF000000 | (u32)out_r << 16 | (u32)out_g << 8 | (u32)out_b;
}

// `src` is the image at `k` of its full size; `scale` and the centre
// (cx, cy) are in full-size image pixels. Smooth averages every source
// pixel a destination pixel covers; otherwise it takes one.
static void render(const struct pixels *src, double k, double scale, double cx,
                   double cy, bool smooth) {
  int bw = (int)src->info.width, bh = (int)src->info.height;
  double per_px = k / scale;
  bounds(display.cols, display.w, (cx - display.w / 2.0 / scale) * k, per_px);
  bounds(display.rows, display.h, (cy - display.h / 2.0 / scale) * k, per_px);
  for (int y = 0; y < display.h; y++) {
    u32 *dst = display.px + (size_t)y * display.w;
    int y0 = display.rows[y], y1 = display.rows[y + 1];
    if (!smooth || y1 <= y0) {
      y0 = (int)floor(((cy - display.h / 2.0 / scale) + (y + 0.5) / scale) * k);
      y1 = y0 + 1;
    }
    for (int x = 0; x < display.w; x++) {
      int x0 = display.cols[x], x1 = display.cols[x + 1];
      if (!smooth || x1 <= x0) {
        x0 = (int)floor(((cx - display.w / 2.0 / scale) + (x + 0.5) / scale) *
                        k);
        x1 = x0 + 1;
      }
      int cx0 = x0 < 0 ? 0 : x0, cx1 = x1 > bw ? bw : x1;
      int cy0 = y0 < 0 ? 0 : y0, cy1 = y1 > bh ? bh : y1;
      if (cx0 >= cx1 || cy0 >= cy1) {
        dst[x] = SIV_BG;
        continue;
      }
      u64 r = 0, g = 0, b = 0, a = 0;
      for (int sy = cy0; sy < cy1; sy++) {
        const u32 *row =
            (const u32 *)((const u8 *)src->px + (u64)sy * src->info.stride);
        for (int sx = cx0; sx < cx1; sx++) {
          u32 p = row[sx];
          u64 pa = p >> 24;
          r += ((p >> 16) & 0xFF) * pa;
          g += ((p >> 8) & 0xFF) * pa;
          b += (p & 0xFF) * pa;
          a += pa;
        }
      }
      dst[x] = over_bg(r, g, b, a, (u64)(cx1 - cx0) * (cy1 - cy0));
    }
  }
}

// --- single image ---

static const double zoom_levels[] = {0.125, 0.25, 0.5, 0.75, 1.0,
                                     1.5,   2.0,  4.0, 8.0};
#define ZOOM_LEVELS (sizeof(zoom_levels) / sizeof(zoom_levels[0]))

// How the current image is being looked at; reset when it changes.
static struct {
  size_t index;
  bool fit;
  double zoom;
  double cx, cy;
  bool centred;
} look = {.index = NONE};
static int nav_dir = 1;
static void move_to(long target);

static double fit_scale(u32 sw, u32 sh, int vw, int vh) {
  double s = 1.0;
  if ((double)sw * s > vw) {
    s = (double)vw / sw;
  }
  if ((double)sh * s > vh) {
    s = (double)vh / sh;
  }
  return s;
}

static double look_scale(u32 sw, u32 sh, int vw, int vh) {
  return look.fit ? fit_scale(sw, sh, vw, vh) : look.zoom;
}

// An axis that fits is centred; one that does not keeps its edges outside.
static void clamp_axis(double *c, u32 size, double scale, int view) {
  double half = view / 2.0 / scale;
  if ((double)size * scale <= view) {
    *c = size / 2.0;
  } else if (*c < half) {
    *c = half;
  } else if (*c > size - half) {
    *c = size - half;
  }
}

static void zoom_step(int dir, u32 sw, u32 sh, int vw, int vh) {
  double s = look_scale(sw, sh, vw, vh);
  double z = s;
  if (dir > 0) {
    for (size_t i = 0; i < ZOOM_LEVELS; i++) {
      if (zoom_levels[i] > s * 1.001) {
        z = zoom_levels[i];
        break;
      }
    }
  } else {
    for (size_t i = ZOOM_LEVELS; i-- > 0;) {
      if (zoom_levels[i] < s * 0.999) {
        z = zoom_levels[i];
        break;
      }
    }
  }
  look.fit = false;
  look.zoom = z;
}

static void want_full(size_t i, size_t reserve) {
  struct pixels *f = &pictures[i].full;
  f->used = frame_no;
  if (may_start(f, reserve)) {
    load_start(f, pictures[i].path);
  }
}

static void prefetch(void) {
  want_full(current, 0);
  long order[] = {nav_dir, 2 * nav_dir, -nav_dir};
  for (size_t n = 0; n < sizeof(order) / sizeof(order[0]); n++) {
    long i = (long)current + order[n];
    if (i >= 0 && (size_t)i < picture_count) {
      want_full((size_t)i, 1);
    }
  }
}

// The best decode of picture `i` there is, and its size relative to full.
static const struct pixels *best_source(size_t i, double *k) {
  const struct pixels *full = &pictures[i].full;
  const struct pixels *thumb = &pictures[i].thumb;
  const struct pixels *src = LOAD_READY == full->state    ? full
                             : LOAD_READY == thumb->state ? thumb
                                                          : NULL;
  if (src) {
    *k = (double)src->info.width / src->info.source_width;
  }
  return src;
}

static void single_frame(struct ui_ctx *ui) {
  if (ui->right_pressed) {
    grid_mode = true;
  }
  int vw = ui->fb_w;
  int vh = ui->fb_h - bar_height(ui);
  if (vw < 1 || vh < 1) {
    return;
  }
  if (ui->mouse_pressed) {
    move_to((long)current + (ui->mouse_x < vw / 2 ? -1 : 1));
  }
  struct picture *pic = &pictures[current];
  if (look.index != current) {
    look.index = current;
    look.fit = true;
    look.centred = false;
  }
  prefetch();
  if (pic->thumb.state == LOAD_READY) {
    pic->thumb.used = frame_no;
  }

  double k = 1.0;
  const struct pixels *src = best_source(current, &k);
  char dims[64] = "";
  if (src) {
    u32 sw = src->info.source_width, sh = src->info.source_height;
    if (!look.centred) {
      look.cx = sw / 2.0;
      look.cy = sh / 2.0;
      look.centred = true;
    }
    double scale = look_scale(sw, sh, vw, vh);
    clamp_axis(&look.cx, sw, scale, vw);
    clamp_axis(&look.cy, sh, scale, vh);

    u64 now = now_us();
    bool same = display.valid && display.src == src->px &&
                display.scale == scale && display.cx == look.cx &&
                display.cy == look.cy;
    if (display_size(vw, vh)) {
      bool same_size = same && display.w == vw && display.h == vh;
      bool shrinking = k / scale > 1.0;
      if (!same_size) {
        render(src, k, scale, look.cx, look.cy, false);
        display.valid = true;
        display.smooth = false;
        display.src = src->px;
        display.scale = scale;
        display.cx = look.cx;
        display.cy = look.cy;
        display.changed_us = now;
      } else if (!display.smooth && shrinking &&
                 now - display.changed_us > SIV_SETTLE_US) {
        render(src, k, scale, look.cx, look.cy, true);
        display.smooth = true;
      }
      for (int y = 0; y < vh; y++) {
        memcpy(ui->fb + (size_t)y * ui->fb_w, display.px + (size_t)y * vw,
               (size_t)vw * sizeof(u32));
      }
    }
    snprintf(dims, sizeof(dims), "%ux%u %u%%%s", sw, sh,
             (unsigned)(scale * 100 + 0.5),
             LOAD_READY == pic->full.state    ? ""
             : LOAD_FAILED == pic->full.state ? " failed"
                                              : " loading");
  } else if (LOAD_FAILED == pic->full.state) {
    char msg[96];
    snprintf(msg, sizeof(msg), "could not show: %s",
             error_name(pic->full.error));
    draw_centered(ui, vh, msg, SIV_DIM);
  } else {
    draw_centered(ui, vh, "loading", SIV_DIM);
  }

  char right[128];
  status_right(right, sizeof(right), dims);
  char left[300];
  snprintf(left, sizeof(left), "%s%s", pic->marked ? "* " : "", pic->name);
  draw_bar(ui, left, right);
}

// --- grid ---

struct grid {
  int cols;
  int x0;
  int area_h;
  size_t visible_rows;
};

static struct grid grid_layout(struct ui_ctx *ui) {
  struct grid g;
  g.cols = ui->fb_w / SIV_CELL;
  if (g.cols < 1) {
    g.cols = 1;
  }
  g.x0 = (ui->fb_w - g.cols * SIV_CELL) / 2;
  g.area_h = ui->fb_h - bar_height(ui);
  g.visible_rows = g.area_h > SIV_CELL ? (size_t)(g.area_h / SIV_CELL) : 1;
  return g;
}

static size_t grid_hit(const struct grid *g, int mx, int my) {
  if (mx < g->x0 || my < 0 || my >= g->area_h) {
    return NONE;
  }
  int col = (mx - g->x0) / SIV_CELL;
  if (col >= g->cols) {
    return NONE;
  }
  size_t i =
      (grid_top_row + (size_t)(my / SIV_CELL)) * (size_t)g->cols + (size_t)col;
  return i < picture_count ? i : NONE;
}

static void grid_frame(struct ui_ctx *ui) {
  struct grid g = grid_layout(ui);
  size_t cols = (size_t)g.cols;

  size_t row = current / cols;
  if (row < grid_top_row) {
    grid_top_row = row;
  } else if (row >= grid_top_row + g.visible_rows) {
    grid_top_row = row - g.visible_rows + 1;
  }
  size_t first = grid_top_row * cols;
  size_t last = (grid_top_row + g.visible_rows + 1) * cols;
  if (last > picture_count) {
    last = picture_count;
  }

  // The visible cells first, then a row either side.
  size_t ahead_first = first > cols ? first - cols : 0;
  size_t ahead_last = last + cols < picture_count ? last + cols : picture_count;
  for (size_t i = ahead_first; i < ahead_last; i++) {
    pictures[i].thumb.used = frame_no;
  }
  for (size_t pass = 0; pass < 2; pass++) {
    size_t a = pass ? ahead_first : first, b = pass ? ahead_last : last;
    for (size_t i = a; i < b; i++) {
      if (may_start(&pictures[i].thumb, 0)) {
        load_start(&pictures[i].thumb, pictures[i].path);
      }
    }
  }

  size_t hovered = pointer_live ? grid_hit(&g, ui->mouse_x, ui->mouse_y) : NONE;
  size_t clicked = grid_hit(&g, ui->mouse_x, ui->mouse_y);
  if (ui->mouse_pressed && NONE != clicked) {
    u64 now = now_us();
    if (clicked == last_click && now - last_click_us < SIV_DOUBLE_CLICK_US) {
      grid_mode = false;
      last_click = NONE;
    } else {
      last_click = clicked;
      last_click_us = now;
    }
    current = clicked;
  }
  if (ui->right_pressed && NONE != clicked) {
    pictures[clicked].marked = !pictures[clicked].marked;
  }

  for (size_t i = first; i < last; i++) {
    int col = (int)((i - first) % cols);
    int r = (int)((i - first) / cols);
    int cx = g.x0 + col * SIV_CELL;
    int cy = r * SIV_CELL;
    if (cy >= g.area_h) {
      break;
    }
    ui_fill(ui, cx + 4, cy + 4, SIV_CELL - 8, SIV_CELL - 8,
            i == hovered ? SIV_HOVER : SIV_CELL_BG);
    struct pixels *t = &pictures[i].thumb;
    if (LOAD_READY == t->state) {
      blit(ui, t, cx + (SIV_CELL - (int)t->info.width) / 2,
           cy + (SIV_CELL - (int)t->info.height) / 2, g.area_h);
    } else if (LOAD_FAILED == t->state) {
      ui_text(ui, cx + SIV_CELL / 2 - ui_text_width(ui, "?") / 2,
              cy + SIV_CELL / 2 - ui_font_height(ui->font) / 2, "?", SIV_DIM);
    }
    if (i == current) {
      ui_frame(ui, cx + 2, cy + 2, SIV_CELL - 4, SIV_CELL - 4, SIV_SELECT);
      ui_frame(ui, cx + 3, cy + 3, SIV_CELL - 6, SIV_CELL - 6, SIV_SELECT);
    }
    if (pictures[i].marked) {
      ui_fill(ui, cx + SIV_CELL - 18, cy + 8, 10, 10, SIV_MARK);
    }
  }

  size_t named = NONE != hovered ? hovered : current;
  char left[300];
  snprintf(left, sizeof(left), "%s%s", pictures[named].marked ? "* " : "",
           pictures[named].name);
  char right[96];
  status_right(right, sizeof(right), "");
  draw_bar(ui, left, right);
}

// --- input ---

static void move_to(long target) {
  if (target < 0) {
    target = 0;
  }
  if ((size_t)target >= picture_count) {
    target = (long)picture_count - 1;
  }
  if ((size_t)target != current) {
    nav_dir = (size_t)target > current ? 1 : -1;
  }
  current = (size_t)target;
}

static void pan(struct ui_ctx *ui, int dx, int dy) {
  double k;
  const struct pixels *src = best_source(current, &k);
  if (!src) {
    return;
  }
  int vw = ui->fb_w, vh = ui->fb_h - bar_height(ui);
  double scale =
      look_scale(src->info.source_width, src->info.source_height, vw, vh);
  look.cx += dx * (vw / 8.0) / scale;
  look.cy += dy * (vh / 8.0) / scale;
}

static void zoom(struct ui_ctx *ui, char how) {
  double k;
  const struct pixels *src = best_source(current, &k);
  if (!src) {
    return;
  }
  u32 sw = src->info.source_width, sh = src->info.source_height;
  int vw = ui->fb_w, vh = ui->fb_h - bar_height(ui);
  if ('+' == how || '-' == how) {
    zoom_step('+' == how ? 1 : -1, sw, sh, vw, vh);
  } else if ('=' == how) {
    look.fit = false;
    look.zoom = 1.0;
  } else {
    look.fit = true;
  }
}

// False to quit.
static bool handle_key(struct ui_ctx *ui, const struct ui_event *ev) {
  long cur = (long)current;
  long step = grid_mode ? grid_layout(ui).cols : 1;
  long page = grid_mode ? step * (long)grid_layout(ui).visible_rows : 1;
  int key = UI_EVENT_KEY == ev->type ? ev->key : 0;
  char ch = UI_EVENT_TEXT == ev->type ? ev->ch : 0;

  if ('q' == ch) {
    return false;
  }
  if (UI_KEY_ENTER == key) {
    grid_mode = !grid_mode;
  } else if ('m' == ch) {
    pictures[current].marked = !pictures[current].marked;
  } else if (UI_KEY_HOME == key || 'g' == ch) {
    move_to(0);
  } else if (UI_KEY_END == key || 'G' == ch) {
    move_to((long)picture_count - 1);
  } else if (UI_KEY_PAGE_UP == key) {
    move_to(cur - page);
  } else if (UI_KEY_PAGE_DOWN == key) {
    move_to(cur + page);
  } else if (UI_KEY_LEFT == key || (grid_mode && 'h' == ch)) {
    move_to(cur - 1);
  } else if (UI_KEY_RIGHT == key || (grid_mode && 'l' == ch)) {
    move_to(cur + 1);
  } else if (grid_mode && (UI_KEY_UP == key || 'k' == ch)) {
    move_to(cur - step);
  } else if (grid_mode && (UI_KEY_DOWN == key || 'j' == ch)) {
    move_to(cur + step);
  } else if (grid_mode) {
    return true;
  } else if ('n' == ch || ' ' == ch) {
    move_to(cur + 1);
  } else if ('p' == ch || UI_KEY_BACKSPACE == key) {
    move_to(cur - 1);
  } else if ('h' == ch) {
    pan(ui, -1, 0);
  } else if ('l' == ch) {
    pan(ui, 1, 0);
  } else if ('k' == ch || UI_KEY_UP == key) {
    pan(ui, 0, -1);
  } else if ('j' == ch || UI_KEY_DOWN == key) {
    pan(ui, 0, 1);
  } else if ('+' == ch || '-' == ch || '=' == ch || 'w' == ch) {
    zoom(ui, ch);
  }
  return true;
}

static void usage(void) {
  fprintf(stderr, "usage: siv [-t] [-o] [-N] [--width N] [--height N] "
                  "file|directory...\n"
                  "  -t  start in the thumbnail grid\n"
                  "  -o  print the marked files (or the current one) on quit\n"
                  "  -N  decode in the decoder itself, no child per image "
                  "(testing)\n");
}

// The watch on THEME_PATH, -1 for none.
static int theme_od = -1;

static bool theme_read(struct theme *theme) {
  struct theme_msgs msgs;
  bool read = theme_load(THEME_PATH, theme, &msgs);
  for (int i = 0; i < msgs.count; i++) {
    LOG("theme: %s\n", msgs.line[i]);
  }
  if (msgs.dropped > 0) {
    LOG("theme: %d more problems in %s\n", msgs.dropped, THEME_PATH);
  }
  return read;
}

// THEME_PATH changed since the last call.
static bool theme_poll(void) {
  if (-1 == theme_od) {
    return false;
  }
  bool changed;
  err_t e;
  if (ERROR_SUCCESS != (e = theme_watch_take(theme_od, &changed))) {
    LOG("stopped following %s: %s (%d)\n", THEME_PATH, error_name(e), e);
    sa_close(theme_od);
    theme_od = -1;
  }
  return changed;
}

// A face that does not open keeps the one there was.
static void theme_reload(struct theme *theme, struct ui_font *font) {
  struct theme next;
  // A file missing in the middle of a save keeps the theme there was.
  if (!theme_read(&next)) {
    return;
  }
  char font_was[THEME_FONT_MAX];
  int32_t size_was = theme->font_size;
  strcpy(font_was, theme->font);
  *theme = next;
  ui_style_from_theme(theme);
  if (0 == strcmp(font_was, theme->font)) {
    if (size_was == theme->font_size) {
      return;
    }
  }
  struct ui_font opened;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = ui_font_open(&opened, theme->font, theme->font_size))) {
    LOG("could not open %s at %dpx, keeping the old font: %s (%d)\n",
        theme->font, theme->font_size, error_name(e), e);
    return;
  }
  ui_font_close(font);
  *font = opened;
}

int main(int argc, char **argv) {
  struct ui_window_opts opts = {
      .width = SIV_DEFAULT_W, .height = SIV_DEFAULT_H, .title = "siv"};
  if (!ui_window_parse_args(&opts, &argc, argv)) {
    usage();
    return 1;
  }
  bool print_on_quit = false;
  int i = 1;
  for (; i < argc && '-' == argv[i][0]; i++) {
    if (0 == strcmp(argv[i], "--")) {
      i++;
      break;
    } else if (0 == strcmp(argv[i], "-t")) {
      grid_mode = true;
    } else if (0 == strcmp(argv[i], "-o")) {
      print_on_quit = true;
    } else if (0 == strcmp(argv[i], "-N")) {
      decoder_flags |= IMAGE_DECODER_NO_FORK;
    } else {
      usage();
      return 1;
    }
  }
  for (; i < argc; i++) {
    add_argument(argv[i]);
  }
  if (0 == picture_count) {
    usage();
    return 1;
  }

  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_alloc_mint(sa_default_allocator(), ALLOC_TIER_BEST_EFFORT,
                         SIV_DECODER_RESIDENT_FRAMES, &decoder_allocator))) {
    LOG("could not mint the decoder's allocator: %s (%d)\n", error_name(e), e);
    return 1;
  }
  decoder.requests = -1;
  decoder.process = -1;
  // Before the window, so the fork copies as little as possible.
  if (!decoder_start()) {
    return 1;
  }

  struct ui_window win;
  if (ERROR_SUCCESS != (e = ui_window_open(&win, &opts))) {
    LOG("could not open a window: %s (%d)\n", error_name(e), e);
    image_decoder_close(&decoder);
    return 1;
  }
  gfx_set_target_fps(&win.win, SIV_FPS);
  if (ERROR_SUCCESS != (e = theme_watch(&theme_od))) {
    LOG("not following %s: %s (%d)\n", THEME_PATH, error_name(e), e);
  }
  struct theme theme;
  theme_read(&theme);
  ui_style_from_theme(&theme);
  struct ui_font font;
  if (ERROR_SUCCESS != (e = ui_font_open(&font, theme.font, theme.font_size))) {
    LOG("could not open %s at %dpx: %s (%d)\n", theme.font, theme.font_size,
        error_name(e), e);
    ui_window_close(&win);
    image_decoder_close(&decoder);
    return 1;
  }
  ui_style.window_bg = SIV_BG;
  struct ui_ctx ui;
  ui_init(&ui, ui_window_backend(&win), &font);

  bool running = true;
  while (running && ui_begin(&ui)) {
    if (theme_poll()) {
      theme_reload(&theme, &font);
      ui_style.window_bg = SIV_BG;
    }
    frame_no++;
    starts_this_frame = 0;
    if (ui.mouse_x != pointer_x || ui.mouse_y != pointer_y) {
      pointer_live = -1 != pointer_x;
      pointer_x = ui.mouse_x;
      pointer_y = ui.mouse_y;
    }
    struct ui_event ev;
    while (ui_take_key(&ui, &ev)) {
      pointer_live = false;
      if (!handle_key(&ui, &ev)) {
        running = false;
      }
    }
    collect();
    if (grid_mode) {
      grid_frame(&ui);
    } else {
      single_frame(&ui);
    }
    evict(true);
    evict(false);
    ui_end(&ui);
  }

  for (size_t n = 0; n < picture_count; n++) {
    pixels_free(&pictures[n].thumb);
    pixels_free(&pictures[n].full);
  }
  ui_font_close(&font);
  ui_window_close(&win);
  image_decoder_close(&decoder);
  close(decoder_allocator);

  if (print_on_quit) {
    bool any = false;
    for (size_t n = 0; n < picture_count; n++) {
      if (pictures[n].marked) {
        printf("%s\n", pictures[n].path);
        any = true;
      }
    }
    if (!any) {
      printf("%s\n", pictures[current].path);
    }
  }
  return 0;
}
