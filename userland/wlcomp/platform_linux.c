// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// memfd_create()
#define _GNU_SOURCE
#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "platform.h"

#define DEFAULT_WIDTH 800
#define DEFAULT_HEIGHT 600

static Display *x;
static Window window;
static GC gc;
static Atom wm_delete_window;
// Owns its pixels: XDestroyImage() frees them.
static XImage *image;
// The keys held now, by X keycode.
static bool key_down[256];
// Another X window has the keyboard, so the releases of the keys held here go
// to it.
static bool unfocused;
static uint32_t buttons; // OUTPUT_BUTTON_* held now

// 0 for the buttons X makes of the wheel.
static uint32_t button_of(unsigned x_button) {
  switch (x_button) {
  case Button1:
    return OUTPUT_BUTTON_LEFT;
  case Button2:
    return OUTPUT_BUTTON_MIDDLE;
  case Button3:
    return OUTPUT_BUTTON_RIGHT;
  }
  return 0;
}

// While a button is held X goes on reporting the pointer when it is outside
// the window.
static void pointer_emit(struct output_events *out, int event_x, int event_y,
                         bool is_motion) {
  int32_t px = event_x;
  int32_t py = event_y;
  if (px < 0) {
    px = 0;
  }
  if (py < 0) {
    py = 0;
  }
  if (px >= image->width) {
    px = image->width - 1;
  }
  if (py >= image->height) {
    py = image->height - 1;
  }
  output_pointer_add(out, px, py, buttons, 0, is_motion);
}

static void key_emit(struct output_events *out, unsigned keycode,
                     bool pressed) {
  key_down[keycode] = pressed;
  // An X keycode is the Linux input event code plus 8.
  out->keys[out->num_keys].code = keycode - 8;
  out->keys[out->num_keys].pressed = pressed;
  out->num_keys++;
}

static bool image_resize(int width, int height) {
  uint32_t *pixels = calloc((size_t)width * (size_t)height, sizeof(uint32_t));
  if (!pixels) {
    LOG("no memory for a %dx%d frame\n", width, height);
    return false;
  }
  int screen = DefaultScreen(x);
  XImage *resized = XCreateImage(
      x, DefaultVisual(x, screen), (unsigned)DefaultDepth(x, screen), ZPixmap,
      0, (char *)pixels, (unsigned)width, (unsigned)height, 32, 0);
  if (!resized) {
    LOG("XCreateImage() failed for a %dx%d frame\n", width, height);
    free(pixels);
    return false;
  }
  if (image) {
    XDestroyImage(image);
  }
  image = resized;
  return true;
}

static void image_show(void) {
  XPutImage(x, window, gc, image, 0, 0, 0, 0, (unsigned)image->width,
            (unsigned)image->height);
  XFlush(x);
}

bool output_open(void) {
  x = XOpenDisplay(NULL);
  if (!x) {
    LOG("XOpenDisplay() failed\n");
    return false;
  }
  int screen = DefaultScreen(x);
  // A frame is XRGB8888, which is what a 24 bit TrueColor visual takes.
  if (24 != DefaultDepth(x, screen)) {
    LOG("the X screen is %d bits deep, 24 is needed\n",
        DefaultDepth(x, screen));
    return false;
  }
  window = XCreateSimpleWindow(x, RootWindow(x, screen), 0, 0, DEFAULT_WIDTH,
                               DEFAULT_HEIGHT, 0, 0, 0);
  XStoreName(x, window, "wlcomp");
  // X repeats a held key. By default as release and press pairs, which look
  // like the key really going up and down; with this as presses alone,
  // which output_poll() drops.
  if (!XkbSetDetectableAutoRepeat(x, True, NULL)) {
    LOG("the X server cannot tell a repeated key from a pressed one\n");
    return false;
  }
  XSelectInput(x, window,
               ExposureMask | StructureNotifyMask | KeyPressMask |
                   KeyReleaseMask | FocusChangeMask | PointerMotionMask |
                   ButtonPressMask | ButtonReleaseMask);
  wm_delete_window = XInternAtom(x, "WM_DELETE_WINDOW", False);
  XSetWMProtocols(x, window, &wm_delete_window, 1);
  gc = DefaultGC(x, screen);
  if (!image_resize(DEFAULT_WIDTH, DEFAULT_HEIGHT)) {
    return false;
  }
  XMapWindow(x, window);
  XFlush(x);
  return true;
}

bool output_poll(struct output_events *out) {
  out->resized = false;
  out->num_keys = 0;
  out->num_pointer = 0;
  out->pointer_tail_is_motion = false;
  if (unfocused) {
    for (unsigned keycode = 0; keycode < 256; keycode++) {
      if (OUTPUT_MAX_KEYS == out->num_keys) {
        break;
      }
      if (key_down[keycode]) {
        key_emit(out, keycode, false);
      }
    }
  }
  for (; out->num_keys < OUTPUT_MAX_KEYS &&
         out->num_pointer < OUTPUT_MAX_POINTER && XPending(x);) {
    XEvent event;
    XNextEvent(x, &event);
    switch (event.type) {
    case Expose:
      if (0 == event.xexpose.count) {
        image_show();
      }
      break;
    case ConfigureNotify:
      if (event.xconfigure.width == image->width &&
          event.xconfigure.height == image->height) {
        break;
      }
      if (!image_resize(event.xconfigure.width, event.xconfigure.height)) {
        return false;
      }
      out->resized = true;
      break;
    case ClientMessage:
      if ((Atom)event.xclient.data.l[0] == wm_delete_window) {
        return false;
      }
      break;
    case KeyPress:
      // A repeat of a key that is held.
      if (key_down[event.xkey.keycode]) {
        break;
      }
      key_emit(out, event.xkey.keycode, true);
      break;
    case KeyRelease:
      // Its press went to another X window, or it was let go of in
      // FocusOut.
      if (!key_down[event.xkey.keycode]) {
        break;
      }
      key_emit(out, event.xkey.keycode, false);
      break;
    case MotionNotify:
      pointer_emit(out, event.xmotion.x, event.xmotion.y, true);
      break;
    case ButtonPress:
      buttons |= button_of(event.xbutton.button);
      pointer_emit(out, event.xbutton.x, event.xbutton.y, false);
      break;
    case ButtonRelease:
      buttons &= ~button_of(event.xbutton.button);
      pointer_emit(out, event.xbutton.x, event.xbutton.y, false);
      break;
    case FocusIn:
      unfocused = false;
      break;
    case FocusOut:
      unfocused = true;
      break;
    default:
      printf("Got unknown event type: %d\n", event.type);
      break;
    }
  }
  return true;
}

void output_warp_pointer(int32_t px, int32_t py) {
  if (px >= image->width) {
    px = image->width - 1;
  }
  if (py >= image->height) {
    py = image->height - 1;
  }
  if (px < 0) {
    px = 0;
  }
  if (py < 0) {
    py = 0;
  }
  XWarpPointer(x, None, window, 0, 0, 0, 0, px, py);
  // Drop pre-warp and synthetic motion events so the pointer does not snap
  // back.
  XSync(x, False);
  XEvent ignored;
  for (; XCheckTypedWindowEvent(x, window, MotionNotify, &ignored);)
    ;
}

bool output_draws_pointer(void) {
  return true;
}

bool output_can_draw(void) {
  return true;
}

void output_size(int32_t *out_width, int32_t *out_height) {
  *out_width = image->width;
  *out_height = image->height;
}

void output_begin(struct frame *out) {
  out->pixels = (uint32_t *)image->data;
  out->width = image->width;
  out->height = image->height;
  out->stride = image->width;
}

// The whole image is put, not just what changed.
void output_end(struct rect changed) {
  (void)changed;
  image_show();
}

bool platform_listen(struct wl_display *display) {
  const char *name = wl_display_add_socket_auto(display);
  if (!name) {
    LOG("wl_display_add_socket_auto() failed: %s (errno %d)\n", strerror(errno),
        errno);
    return false;
  }
  if (-1 == setenv("WAYLAND_DISPLAY", name, 1)) {
    LOG("setenv(WAYLAND_DISPLAY) failed: %s (errno %d)\n", strerror(errno),
        errno);
    return false;
  }
  LOG("listening on WAYLAND_DISPLAY=%s\n", name);
  return true;
}

int platform_shared_file(const void *data, size_t size) {
  int fd = memfd_create("wlcomp", MFD_CLOEXEC);
  if (-1 == fd) {
    LOG("memfd_create() failed: %s (errno %d)\n", strerror(errno), errno);
    return -1;
  }
  if ((ssize_t)size != write(fd, data, size)) {
    LOG("write() to the memfd failed: %s (errno %d)\n", strerror(errno), errno);
    close(fd);
    return -1;
  }
  return fd;
}

// TODO: follow THEME_PATH here too.
void platform_theme_watch(void) {
}

bool platform_theme_changed(void) {
  return false;
}
