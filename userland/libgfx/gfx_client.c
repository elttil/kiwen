// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/tsc.h>
#include <unistd.h>

#include "gfx_client.h"

// service_od of -1 opens "/graphics/self/<name>" through the mount table.
static err_t open_resource(int service_od, const char *name, int flags,
                           int *out_od) {
  u64 request_id;
  if (-1 == service_od) {
    char path[64];
    snprintf(path, sizeof(path), "/graphics/self/%s", name);
    if (-1 == open_async(path, flags, &request_id)) {
      return ERROR_NO_FILE;
    }
  } else if (-1 == open_async_on(service_od, name, flags, &request_id)) {
    return ERROR_NO_FILE;
  }
  return open_result_status(request_id, out_od);
}

// Two mmaps: the header page's dimensions decide the full mapping's length.
static err_t map_frame(struct gfx_window *w) {
  if (w->frame) {
    UNUSED(sa_munmap(w->frame, w->bytes));
    w->frame = NULL;
  }
  if (-1 != w->frame_od) {
    close(w->frame_od);
    w->frame_od = -1;
  }

  int frame_od;
  err_t err;
  if (ERROR_SUCCESS !=
      (err = open_resource(w->service_od, "frame", O_RDWR, &frame_od))) {
    return err;
  }

  struct gfx_frame_header *probe = NULL;
  err = sa_mmap(NULL, GFX_FRAME_HEADER_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
                frame_od, 0, (void **)&probe);
  if (ERROR_SUCCESS != err) {
    close(frame_od);
    return err;
  }
  u32 width = probe->width;
  u32 height = probe->height;
  u32 pitch = probe->pitch;
  bool ok = GFX_FRAME_MAGIC == probe->magic &&
            GFX_FRAME_VERSION == probe->version && 0 != width && 0 != height;
  UNUSED(sa_munmap(probe, GFX_FRAME_HEADER_SIZE));
  if (!ok) {
    close(frame_od);
    return ERROR_INVALID_ARGUMENT;
  }

  u64 bytes = gfx_frame_bytes_pitched(pitch, height);
  struct gfx_frame_header *frame = NULL;
  err = sa_mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, frame_od, 0,
                (void **)&frame);
  if (ERROR_SUCCESS != err) {
    close(frame_od);
    return err;
  }
  // The header can change between the two maps.
  if (!gfx_frame_valid(frame, width, height) || pitch != frame->pitch) {
    UNUSED(sa_munmap(frame, bytes));
    close(frame_od);
    return ERROR_INVALID_ARGUMENT;
  }

  w->frame_od = frame_od;
  w->frame = frame;
  w->bytes = bytes;
  w->width = width;
  w->height = height;
  w->pitch = pitch;
  w->presented_seq = frame->frame_seq;
  return ERROR_SUCCESS;
}

// For gfx_close_all(). A window past this bound is not tracked.
#define GFX_MAX_OPEN_WINDOWS 8
static struct gfx_window *open_windows[GFX_MAX_OPEN_WINDOWS];

static void track_window(struct gfx_window *w) {
  for (int i = 0; i < GFX_MAX_OPEN_WINDOWS; i++) {
    if (!open_windows[i]) {
      open_windows[i] = w;
      return;
    }
  }
}

static void untrack_window(struct gfx_window *w) {
  for (int i = 0; i < GFX_MAX_OPEN_WINDOWS; i++) {
    if (open_windows[i] == w) {
      open_windows[i] = NULL;
    }
  }
}

static void init_window(struct gfx_window *out, int service_od) {
  out->service_od = service_od;
  out->ctl_od = -1;
  out->frame_od = -1;
  out->kb_od = -1;
  out->mouse_od = -1;
  out->frame = NULL;
  out->width = 0;
  out->height = 0;
  out->pitch = 0;
  out->bytes = 0;
  out->should_close = false;
  out->focused = false;
  out->visible = true;
  out->open = false;
  out->resized = false;
  out->auto_resize = true;
  out->has_request = false;
  out->request_w = 0;
  out->request_h = 0;
  out->has_menu = false;
  out->menu_id = 0;
  out->frame_interval_us = 0;
  out->next_frame_us = 0;
  out->manual_dirty = false;
  out->dirty = false;
  memset(&out->damage, 0, sizeof(out->damage));
  out->presented_seq = 0;
  memset(&out->ctl_in, 0, sizeof(out->ctl_in));
  memset(&out->kb_in, 0, sizeof(out->kb_in));
  memset(&out->mouse_in, 0, sizeof(out->mouse_in));
}

static void stream_cancel(struct gfx_stream *s) {
  if (s->pending) {
    async_fs_cancel(s->request_id);
    s->pending = false;
  }
  s->have = s->pos = 0;
}

// Next `size`-byte event from `od`, never waiting. wmx answers a read with
// every queued event that fits, so a burst arrives in one reply.
static bool stream_next(int od, struct gfx_stream *s, void *out, size_t size) {
  if (-1 == od) {
    return false;
  }
  size_t want = sizeof(s->buf) / size * size;
  if (s->pos + size > s->have) {
    s->have = s->pos = 0;
    if (s->pending) {
      size_t n = 0;
      int r = pread_result_poll(s->request_id, s->buf, want, &n);
      if (0 == r) {
        return false;
      }
      s->pending = false;
      s->have = (u32)n;
    }
    u64 request_id;
    if (-1 != read_async(od, want, &request_id)) {
      s->pending = true;
      s->request_id = request_id;
    }
    if (s->pos + size > s->have) {
      return false;
    }
  }
  memcpy(out, s->buf + s->pos, size);
  s->pos += (u32)size;
  return true;
}

int gfx_pending_ods(struct gfx_window *w, int *out, int max) {
  struct gfx_stream *streams[] = {&w->ctl_in, &w->kb_in, &w->mouse_in};
  int n = 0;
  for (int i = 0; i < 3 && n < max; i++) {
    if (streams[i]->pending) {
      int od = async_fs_pending_od(streams[i]->request_id);
      if (-1 != od) {
        out[n++] = od;
      }
    }
  }
  return n;
}

static err_t finish_open(int service_od, int want, struct gfx_window *out) {
  init_window(out, service_od);

  err_t err;
  if (ERROR_SUCCESS !=
      (err = open_resource(service_od, "ctl", O_RDWR, &out->ctl_od))) {
    return err;
  }

  err = map_frame(out);
  if (ERROR_SUCCESS != err) {
    close(out->ctl_od);
    out->ctl_od = -1;
    return err;
  }
  out->open = true;
  track_window(out);

  // Input is optional: a window that cannot read the keyboard still draws.
  if (want & GFX_WANT_KEYBOARD) {
    UNUSED(open_resource(service_od, "keyboard", O_RDONLY, &out->kb_od));
  }
  if (want & GFX_WANT_MOUSE) {
    UNUSED(open_resource(service_od, "mouse", O_RDONLY, &out->mouse_od));
  }

  return ERROR_SUCCESS;
}

err_t gfx_window_open_on(int service_od, int want, struct gfx_window *out) {
  return finish_open(service_od, want, out);
}

err_t gfx_window_open(int want, struct gfx_window *out) {
  int service_od;
  err_t err;
  if (ERROR_SUCCESS !=
      (err = open_resource(-1, "claim", O_RDWR, &service_od))) {
    init_window(out, -1);
    return err;
  }
  err = finish_open(service_od, want, out);
  if (ERROR_SUCCESS != err) {
    close(service_od);
    out->service_od = -1;
  }
  return err;
}

err_t gfx_window_new_od(int *out_od) {
  return open_resource(-1, "new", O_RDWR, out_od);
}

err_t gfx_window_new(u32 width, u32 height, int want,
                     struct gfx_window *out) {
  int service_od;
  err_t err;
  if (ERROR_SUCCESS != (err = gfx_window_new_od(&service_od))) {
    init_window(out, -1);
    return err;
  }
  err = finish_open(service_od, want, out);
  if (ERROR_SUCCESS != err) {
    close(service_od);
    out->service_od = -1;
    return err;
  }
  // A new window is born at the window manager's default size.
  if (width != out->width || height != out->height) {
    UNUSED(gfx_window_set_size(out, width, height));
  }
  return ERROR_SUCCESS;
}

err_t gfx_window_open_argv(int argc, char **argv, int want,
                           struct gfx_window *out) {
  (void)argc;
  (void)argv;
  return gfx_window_open(want, out);
}

void gfx_window_close(struct gfx_window *w) {
  // Error paths call this on windows that were never opened.
  if (!w->open) {
    return;
  }
  w->open = false;
  untrack_window(w);

  if (w->frame) {
    UNUSED(sa_munmap(w->frame, w->bytes));
    w->frame = NULL;
  }
  stream_cancel(&w->ctl_in);
  stream_cancel(&w->kb_in);
  stream_cancel(&w->mouse_in);
  if (-1 != w->kb_od) {
    close(w->kb_od);
    w->kb_od = -1;
  }
  if (-1 != w->mouse_od) {
    close(w->mouse_od);
    w->mouse_od = -1;
  }
  if (-1 != w->frame_od) {
    close(w->frame_od);
    w->frame_od = -1;
  }
  if (-1 != w->ctl_od) {
    close(w->ctl_od);
    w->ctl_od = -1;
  }
  // Last: a claimed window ends when the channels above close, and
  // dropping this stops its name resolving afterwards.
  if (-1 != w->service_od) {
    close(w->service_od);
    w->service_od = -1;
  }
}

void gfx_close_all(void) {
  for (int i = 0; i < GFX_MAX_OPEN_WINDOWS; i++) {
    if (open_windows[i]) {
      gfx_window_close(open_windows[i]);
    }
  }
}

u32 *gfx_begin_frame(struct gfx_window *w) {
  return gfx_back_buffer(w->frame);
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

static bool same_pixels(struct gfx_window *w) {
  const u8 *a = (const u8 *)gfx_back_buffer(w->frame);
  const u8 *b = (const u8 *)gfx_front_buffer(w->frame);
  for (u32 y = 0; y < w->height; y++) {
    const u32 *ra = (const u32 *)(a + (size_t)y * w->pitch);
    const u32 *rb = (const u32 *)(b + (size_t)y * w->pitch);
    for (u32 x = 0; x < w->width; x++) {
      if (ra[x] != rb[x]) {
        return false;
      }
    }
  }
  return true;
}

void gfx_set_manual_dirty(struct gfx_window *w, bool manual) {
  w->manual_dirty = manual;
}

void gfx_mark_dirty(struct gfx_window *w) {
  w->dirty = true;
}

void gfx_set_damage(struct gfx_window *w, i32 x0, i32 y0, i32 x1, i32 y1) {
  w->damage = (struct gfx_damage){x0, y0, x1, y1};
}

bool gfx_can_draw(struct gfx_window *w) {
  return !(w->frame->flags & GFX_FRAME_PRESENT) ||
         w->presented_seq == w->frame->frame_seq;
}

static void present(struct gfx_window *w) {
  struct wm_request req;
  memset(&req, 0, sizeof(req));
  req.type = WM_REQ_PRESENT;
  req.a = w->frame->frame_seq;
  memcpy(req.data, &w->damage, sizeof(w->damage));
  UNUSED(write(w->ctl_od, &req, sizeof(req)));
}

void gfx_set_cursor(struct gfx_window *w, i32 x, i32 y,
                    const struct gfx_cursor *cursor) {
  struct wm_request req;
  memset(&req, 0, sizeof(req));
  req.type = WM_REQ_CURSOR;
  req.a = (u32)x;
  req.b = (u32)y;
  memcpy(req.data, cursor, sizeof(*cursor));
  UNUSED(write(w->ctl_od, &req, sizeof(req)));
}

void gfx_end_frame(struct gfx_window *w) {
  struct gfx_frame_header *h = w->frame;
  bool publish;
  // frame_seq 0: the front buffer was never drawn, whatever it holds
  if (0 == h->frame_seq) {
    publish = true;
  } else if (w->manual_dirty) {
    publish = w->dirty;
  } else {
    publish = !same_pixels(w);
  }
  w->dirty = false;
  if (publish) {
    h->front_index = 1 - (h->front_index & 1);
    // After the index, never before: this is what publishes the frame.
    h->frame_seq++;
    if (h->flags & GFX_FRAME_PRESENT) {
      present(w);
    }
    memset(&w->damage, 0, sizeof(w->damage));
  }
  if (w->frame_interval_us) {
    pace(w);
  }
}

// Bounded so an event flood cannot starve drawing; the rest stays queued.
#define GFX_CTL_DRAIN_MAX 8

bool gfx_poll(struct gfx_window *w) {
  for (int i = 0; i < GFX_CTL_DRAIN_MAX; i++) {
    struct wm_event ev;
    if (!stream_next(w->ctl_od, &w->ctl_in, &ev, sizeof(ev))) {
      break;
    }
    switch (ev.type) {
    case WM_EVENT_CLOSE:
      w->should_close = true;
      break;
    case WM_EVENT_FOCUS:
      w->focused = (0 != ev.a);
      break;
    case WM_EVENT_PRESENTED:
      if ((i32)(ev.a - w->presented_seq) > 0) {
        w->presented_seq = ev.a;
      }
      break;
    case WM_EVENT_MENU:
      w->menu_id = ev.a;
      w->has_menu = true;
      break;
    case WM_EVENT_VISIBLE:
      // Not a reason to stop: the buffer is still ours to draw into.
      w->visible = (0 != ev.a);
      break;
    case WM_EVENT_RESIZE:
      // A suggestion: nothing changes until gfx_window_set_size().
      w->request_w = ev.a;
      w->request_h = ev.b;
      w->has_request = true;
      if (w->auto_resize && ERROR_SUCCESS != gfx_window_set_size(w, ev.a, ev.b)) {
        w->has_request = false;
      }
      break;
    default:
      // Ignored, so a client built against an older header keeps running.
      break;
    }
  }
  return !w->should_close;
}

err_t gfx_window_set_size(struct gfx_window *w, u32 width, u32 height) {
  if (width == w->width && height == w->height) {
    w->has_request = false;
    return ERROR_SUCCESS;
  }

  // The write returns only once the new buffer exists, so map_frame() can
  // fetch it, and a refusal leaves the old buffer untouched.
  struct wm_request req;
  memset(&req, 0, sizeof(req));
  req.type = WM_REQ_RESIZE;
  req.a = width;
  req.b = height;
  if (write(w->ctl_od, &req, sizeof(req)) != (ssize_t)sizeof(req)) {
    return ERROR_INVALID_ARGUMENT;
  }

  // The size comes from the region, not `width`/`height`: the server clamps.
  err_t err = map_frame(w);
  if (ERROR_SUCCESS != err) {
    // The old mapping is already gone, so there is nothing left to draw into.
    w->should_close = true;
    return err;
  }

  w->has_request = false;
  w->resized = true;
  return ERROR_SUCCESS;
}

bool gfx_take_resize_request(struct gfx_window *w, u32 *out_w, u32 *out_h) {
  if (!w->has_request) {
    return false;
  }
  w->has_request = false;
  if (out_w) {
    *out_w = w->request_w;
  }
  if (out_h) {
    *out_h = w->request_h;
  }
  return true;
}

bool gfx_take_resized(struct gfx_window *w) {
  bool was = w->resized;
  w->resized = false;
  return was;
}

bool gfx_next_key(struct gfx_window *w, struct key_event *out) {
  return stream_next(w->kb_od, &w->kb_in, out, sizeof(*out));
}

bool gfx_next_mouse(struct gfx_window *w, struct mouse_event *out) {
  return stream_next(w->mouse_od, &w->mouse_in, out, sizeof(*out));
}

err_t gfx_add_menu_item(struct gfx_window *w, u32 id, const char *label) {
  struct wm_request req;
  memset(&req, 0, sizeof(req));
  req.type = WM_REQ_ADD_MENU_ITEM;
  req.a = id;
  strlcpy(req.data, label, sizeof(req.data));
  if (write(w->ctl_od, &req, sizeof(req)) != (ssize_t)sizeof(req)) {
    return ERROR_INVALID_ARGUMENT;
  }
  return ERROR_SUCCESS;
}

bool gfx_take_menu(struct gfx_window *w, u32 *out_id) {
  if (!w->has_menu) {
    return false;
  }
  w->has_menu = false;
  if (out_id) {
    *out_id = w->menu_id;
  }
  return true;
}

err_t gfx_set_title(struct gfx_window *w, const char *title) {
  struct wm_request req;
  memset(&req, 0, sizeof(req));
  req.type = WM_REQ_SET_TITLE;
  strlcpy(req.data, title, sizeof(req.data));
  if (write(w->ctl_od, &req, sizeof(req)) != (ssize_t)sizeof(req)) {
    return ERROR_INVALID_ARGUMENT;
  }
  return ERROR_SUCCESS;
}
