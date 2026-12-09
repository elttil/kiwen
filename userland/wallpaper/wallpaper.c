// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "../libimage/image_decoder.h"

#include <errno.h>
#include <fcntl.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/gfxproto.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <syscalls.h>
#include <unistd.h>

#define WALLPAPER_PATH "/graphics/wm/wallpaper"
#define THEME_PATH "/graphics/wm/theme"
#define STDIN_PATH_MAX 1024

#define DECODER_VIRTUAL ((u64)1 << 30)
#define DECODER_RESIDENT_FRAMES (((u64)256 << 20) / 4096)

static void usage(void) {
  fprintf(stderr,
          "usage: wallpaper [--center|--maximize|--stretch|--tile|--zoom] "
          "[--color RRGGBB] file|-i\n"
          "       wallpaper --clear [--color RRGGBB]\n"
          "       wallpaper --color RRGGBB\n"
          "  -i, --stdin     read the file's path from the first line of "
          "stdin\n"
          "  --color RRGGBB  the desktop colour, also around a centred or "
          "maximized image\n");
}

// RRGGBB, #RRGGBB or 0xRRGGBB.
static bool parse_color(const char *s, u32 *out) {
  if ('#' == s[0]) {
    s++;
  } else if ('0' == s[0] && ('x' == s[1] || 'X' == s[1])) {
    s += 2;
  }
  if (6 != strlen(s)) {
    return false;
  }
  for (int i = 0; i < 6; i++) {
    if (!isxdigit((unsigned char)s[i])) {
      return false;
    }
  }
  *out = 0xFF000000 | (u32)strtoul(s, NULL, 16);
  return true;
}

static bool set_color(u32 color) {
  int fd = open(THEME_PATH, O_RDWR);
  if (-1 == fd) {
    fprintf(stderr, "wallpaper: %s: %s (errno %d)\n", THEME_PATH,
            strerror(errno), errno);
    return false;
  }
  struct wm_theme theme;
  ssize_t n = read(fd, &theme, sizeof(theme));
  if ((ssize_t)sizeof(theme) == n) {
    theme.desktop = color;
    n = write(fd, &theme, sizeof(theme));
  }
  if (-1 == n) {
    fprintf(stderr, "wallpaper: %s: %s (errno %d)\n", THEME_PATH,
            strerror(errno), errno);
  } else if ((ssize_t)sizeof(theme) != n) {
    fprintf(stderr, "wallpaper: %s: short transfer (%ld of %lu bytes)\n",
            THEME_PATH, (long)n, (unsigned long)sizeof(theme));
  }
  close(fd);
  return (ssize_t)sizeof(theme) == n;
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

static bool decode(const char *path, int *out_shm, struct image_info *info) {
  int allocator;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_alloc_mint(sa_default_allocator(), ALLOC_TIER_BEST_EFFORT,
                         DECODER_VIRTUAL, DECODER_RESIDENT_FRAMES,
                         &allocator))) {
    fprintf(stderr, "wallpaper: no allocator for the decoder: %s (%d)\n",
            error_name(e), e);
    return false;
  }
  struct image_decoder decoder;
  e = image_decoder_spawn(&decoder, allocator, 0);
  close(allocator);
  if (ERROR_SUCCESS != e) {
    fprintf(stderr, "wallpaper: could not start imagedec: %s (%d)\n",
            error_name(e), e);
    return false;
  }

  bool ok = false;
  int file_shm = -1;
  u64 file_length;
  u64 out_length =
      (u64)WM_WALLPAPER_MAX_SIDE * WM_WALLPAPER_MAX_SIDE * sizeof(u32);
  if (ERROR_SUCCESS != (e = image_file_read(path, &file_shm, &file_length))) {
    fprintf(stderr, "wallpaper: %s: %s (%d)\n", path, error_name(e), e);
  } else if (ERROR_SUCCESS != (e = sa_shm_create(out_length, out_shm))) {
    fprintf(stderr, "wallpaper: no shm for the pixels: %s (%d)\n",
            error_name(e), e);
  } else if (ERROR_SUCCESS !=
             (e = image_decoder_decode(&decoder, file_shm, file_length,
                                       WM_WALLPAPER_MAX_SIDE,
                                       WM_WALLPAPER_MAX_SIDE, *out_shm,
                                       out_length, info))) {
    fprintf(stderr, "wallpaper: %s: could not decode: %s (%d)\n", path,
            error_name(e), e);
    close(*out_shm);
  } else {
    ok = true;
  }
  if (-1 != file_shm) {
    close(file_shm);
  }
  image_decoder_close(&decoder);
  return ok;
}

static bool submit(int wallpaper, const struct wm_wallpaper *req, int pixels) {
  int reader;
  err_t e = sa_ipc_call(wallpaper, req, sizeof(*req), &pixels,
                        -1 == pixels ? 0 : 1, &reader, TIMEOUT_IPC_DEFAULT);
  if (ERROR_SUCCESS == e) {
    u32 status;
    u64 len = 0;
    if (ERROR_SUCCESS ==
        (e = sa_ipc_recv(reader, &status, sizeof(status), &len, NULL, 0, NULL,
                         TIMEOUT_IPC_DEFAULT))) {
      e = sizeof(status) == len ? (err_t)status : ERROR_INVALID_FORMAT;
    }
    close(reader);
  }
  if (ERROR_SUCCESS != e) {
    fprintf(stderr, "wallpaper: refused: %s (%d)\n", error_name(e), e);
    return false;
  }
  return true;
}

int main(int argc, char **argv) {
  static const struct {
    const char *flag;
    u32 mode;
  } modes[] = {
      {"--center", WM_WALLPAPER_CENTER},   {"--maximize", WM_WALLPAPER_MAXIMIZE},
      {"--stretch", WM_WALLPAPER_STRETCH}, {"--tile", WM_WALLPAPER_TILE},
      {"--zoom", WM_WALLPAPER_ZOOM},       {"--clear", WM_WALLPAPER_NONE},
  };
  u32 mode = WM_WALLPAPER_ZOOM;
  const char *path = NULL;
  bool clear = false;
  bool from_stdin = false;
  bool has_color = false;
  u32 color = 0;
  for (int i = 1; i < argc; i++) {
    if (0 == strcmp(argv[i], "-i") || 0 == strcmp(argv[i], "--stdin")) {
      from_stdin = true;
      continue;
    }
    if (0 == strcmp(argv[i], "--color")) {
      if (i + 1 >= argc || !parse_color(argv[++i], &color)) {
        usage();
        return 1;
      }
      has_color = true;
      continue;
    }
    bool matched = false;
    for (size_t m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
      if (0 == strcmp(argv[i], modes[m].flag)) {
        mode = modes[m].mode;
        clear = WM_WALLPAPER_NONE == mode;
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
  char stdin_path[STDIN_PATH_MAX];
  if (from_stdin) {
    if (path || clear) {
      usage();
      return 1;
    }
    if (!read_stdin_path(stdin_path, sizeof(stdin_path))) {
      return 1;
    }
    path = stdin_path;
  }
  if ((clear && path) || (!clear && !path && !has_color)) {
    usage();
    return 1;
  }

  if (has_color && !set_color(color)) {
    return 1;
  }
  if (!clear && !path) {
    return 0;
  }

  int wallpaper = open(WALLPAPER_PATH, O_WRONLY);
  if (-1 == wallpaper) {
    fprintf(stderr, "wallpaper: %s: %s (errno %d)\n", WALLPAPER_PATH,
            strerror(errno), errno);
    return 1;
  }

  struct wm_wallpaper req = {WM_WALLPAPER_NONE, 0, 0, 0};
  int pixels = -1;
  if (!clear) {
    struct image_info info;
    if (!decode(path, &pixels, &info)) {
      close(wallpaper);
      return 1;
    }
    req.mode = mode;
    req.width = info.width;
    req.height = info.height;
    req.stride = info.stride;
  }
  bool ok = submit(wallpaper, &req, pixels);
  if (-1 != pixels) {
    close(pixels);
  }
  close(wallpaper);
  return ok ? 0 : 1;
}
