// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// SDL2 backend, host only: hands libui's buffer to SDL as a texture.
#include "backend_sdl2.h"
#include "ui_window.h"

#include <SDL2/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EVQ_MAX 64

struct sdl_ctx {
  SDL_Window *win;
  SDL_Renderer *ren;
  SDL_Texture *tex;
  ui_color *pixels;
  int w, h;
  struct ui_event q[EVQ_MAX];
  int q_len, q_pos;
  bool quit;
};

static void push(struct sdl_ctx *c, struct ui_event e) {
  if (c->q_len < EVQ_MAX) {
    c->q[c->q_len++] = e;
  }
}

static ui_color *sdl_begin(void *vctx, int *out_w, int *out_h) {
  struct sdl_ctx *c = vctx;

  c->q_len = 0;
  c->q_pos = 0;

  SDL_Event e;
  while (SDL_PollEvent(&e)) {
    struct ui_event out;
    memset(&out, 0, sizeof(out));
    switch (e.type) {
    case SDL_QUIT:
      c->quit = true;
      break;
    case SDL_MOUSEMOTION:
      out.type = UI_EVENT_MOUSE_MOVE;
      out.x = e.motion.x;
      out.y = e.motion.y;
      push(c, out);
      break;
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP:
      if (SDL_BUTTON_LEFT == e.button.button) {
        out.button = UI_BUTTON_LEFT;
      } else if (SDL_BUTTON_RIGHT == e.button.button) {
        out.button = UI_BUTTON_RIGHT;
      } else {
        break;
      }
      out.type = (SDL_MOUSEBUTTONDOWN == e.type) ? UI_EVENT_MOUSE_DOWN
                                                 : UI_EVENT_MOUSE_UP;
      out.x = e.button.x;
      out.y = e.button.y;
      push(c, out);
      break;
    case SDL_TEXTINPUT:
      for (int i = 0; e.text.text[i]; i++) {
        out.type = UI_EVENT_TEXT;
        out.ch = e.text.text[i];
        push(c, out);
      }
      break;
    case SDL_KEYDOWN:
      out.type = UI_EVENT_KEY;
      if (SDLK_BACKSPACE == e.key.keysym.sym) {
        out.key = UI_KEY_BACKSPACE;
      } else if (SDLK_RETURN == e.key.keysym.sym) {
        out.key = UI_KEY_ENTER;
      } else if (SDLK_TAB == e.key.keysym.sym) {
        out.key = UI_KEY_TAB;
      } else if (SDLK_ESCAPE == e.key.keysym.sym) {
        out.key = UI_KEY_ESCAPE;
      } else if (SDLK_UP == e.key.keysym.sym) {
        out.key = UI_KEY_UP;
      } else if (SDLK_DOWN == e.key.keysym.sym) {
        out.key = UI_KEY_DOWN;
      } else if (SDLK_LEFT == e.key.keysym.sym) {
        out.key = UI_KEY_LEFT;
      } else if (SDLK_RIGHT == e.key.keysym.sym) {
        out.key = UI_KEY_RIGHT;
      } else if (SDLK_HOME == e.key.keysym.sym) {
        out.key = UI_KEY_HOME;
      } else if (SDLK_END == e.key.keysym.sym) {
        out.key = UI_KEY_END;
      } else if (SDLK_PAGEUP == e.key.keysym.sym) {
        out.key = UI_KEY_PAGE_UP;
      } else if (SDLK_PAGEDOWN == e.key.keysym.sym) {
        out.key = UI_KEY_PAGE_DOWN;
      } else {
        break;
      }
      push(c, out);
      break;
    case SDL_WINDOWEVENT:
      if (SDL_WINDOWEVENT_SIZE_CHANGED == e.window.event) {
        c->w = e.window.data1;
        c->h = e.window.data2;
        free(c->pixels);
        c->pixels = calloc((size_t)c->w * c->h, sizeof(ui_color));
        SDL_DestroyTexture(c->tex);
        c->tex = SDL_CreateTexture(c->ren, SDL_PIXELFORMAT_ARGB8888,
                                   SDL_TEXTUREACCESS_STREAMING, c->w, c->h);
      }
      break;
    }
  }

  if (c->quit || !c->pixels) {
    return NULL;
  }
  *out_w = c->w;
  *out_h = c->h;
  return c->pixels;
}

static void sdl_end(void *vctx) {
  struct sdl_ctx *c = vctx;
  SDL_UpdateTexture(c->tex, NULL, c->pixels, c->w * (int)sizeof(ui_color));
  SDL_RenderClear(c->ren);
  SDL_RenderCopy(c->ren, c->tex, NULL, NULL);
  SDL_RenderPresent(c->ren);
}

static bool sdl_next_event(void *vctx, struct ui_event *out) {
  struct sdl_ctx *c = vctx;
  if (c->q_pos >= c->q_len) {
    return false;
  }
  *out = c->q[c->q_pos++];
  return true;
}

static void sdl_destroy(struct sdl_ctx *c) {
  if (!c) {
    return;
  }
  if (c->tex) {
    SDL_DestroyTexture(c->tex);
  }
  if (c->ren) {
    SDL_DestroyRenderer(c->ren);
  }
  if (c->win) {
    SDL_DestroyWindow(c->win);
  }
  free(c->pixels);
  free(c);
  SDL_QuitSubSystem(SDL_INIT_VIDEO);
}

static struct sdl_ctx *sdl_create(const char *title, int w, int h) {
  if (0 != SDL_InitSubSystem(SDL_INIT_VIDEO)) {
    fprintf(stderr, "SDL video init failed: %s\n", SDL_GetError());
    return NULL;
  }
  struct sdl_ctx *c = calloc(1, sizeof(*c));
  if (!c) {
    fprintf(stderr, "SDL backend: out of memory\n");
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    return NULL;
  }
  c->w = w;
  c->h = h;
  c->win = SDL_CreateWindow(title ? title : "", SDL_WINDOWPOS_CENTERED,
                            SDL_WINDOWPOS_CENTERED, w, h,
                            SDL_WINDOW_RESIZABLE);
  if (c->win) {
    c->ren = SDL_CreateRenderer(c->win, -1, SDL_RENDERER_ACCELERATED);
  }
  if (c->ren) {
    c->tex = SDL_CreateTexture(c->ren, SDL_PIXELFORMAT_ARGB8888,
                               SDL_TEXTUREACCESS_STREAMING, w, h);
  }
  c->pixels = calloc((size_t)w * h, sizeof(ui_color));
  if (!c->win || !c->ren || !c->tex || !c->pixels) {
    fprintf(stderr, "SDL window setup failed: %s\n",
            c->tex ? "out of memory" : SDL_GetError());
    sdl_destroy(c);
    return NULL;
  }
  SDL_StartTextInput();
  return c;
}

static void sdl_fill_backend(struct ui_backend *out, struct sdl_ctx *c) {
  out->begin_frame = sdl_begin;
  out->end_frame = sdl_end;
  out->next_event = sdl_next_event;
  out->ctx = c;
}

bool backend_sdl2_init(struct ui_backend *out, const char *title, int w,
                       int h) {
  struct sdl_ctx *c = sdl_create(title, w, h);
  if (!c) {
    return false;
  }
  sdl_fill_backend(out, c);
  return true;
}

// --- ui_window ---

#define UI_WINDOW_DEFAULT_W 640
#define UI_WINDOW_DEFAULT_H 480

err_t ui_window_open(struct ui_window *w, const struct ui_window_opts *opts) {
  memset(w, 0, sizeof(*w));
  // sdl_create() logs SDL's own reason; there is no err_t for it.
  w->c = sdl_create(opts->title,
                    opts->width > 0 ? opts->width : UI_WINDOW_DEFAULT_W,
                    opts->height > 0 ? opts->height : UI_WINDOW_DEFAULT_H);
  if (!w->c) {
    return ERROR_GENERIC_TODO;
  }
  sdl_fill_backend(&w->backend, w->c);
  return ERROR_SUCCESS;
}

void ui_window_close(struct ui_window *w) {
  sdl_destroy(w->c);
  w->c = NULL;
}

bool ui_window_set_title(struct ui_window *w, const char *title) {
  SDL_SetWindowTitle(w->c->win, title);
  return true;
}

struct ui_backend ui_window_backend(struct ui_window *w) { return w->backend; }

bool ui_window_closed(const struct ui_window *w) { return w->c->quit; }
