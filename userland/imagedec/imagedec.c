// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <mount_table.h>
#include <stdlib.h>
#include <string.h>
#include <sys/imageproto.h>
#include <sys/mman.h>
#include <syscalls.h>
#include <sys/wait.h>
#include <unistd.h>

#define STBI_NO_STDIO
#define STBI_NO_THREAD_LOCALS
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_ONLY_GIF
#define STBI_ONLY_PNM
#define STBI_ONLY_TGA
#define STBI_MAX_DIMENSIONS 16384
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#define IMAGEDEC_MAX_FILE ((u64)128 << 20)

static void fit(u32 sw, u32 sh, u32 max_w, u32 max_h, u32 *out_w,
                u32 *out_h) {
  u64 w = sw;
  u64 h = sh;
  if (0 != max_w && w > max_w) {
    h = h * max_w / w;
    w = max_w;
  }
  if (0 != max_h && h > max_h) {
    w = w * max_h / h;
    h = max_h;
  }
  *out_w = 0 == w ? 1 : (u32)w;
  *out_h = 0 == h ? 1 : (u32)h;
}

// Each destination pixel is the mean of the source pixels its box covers.
static void downscale(const u8 *src, u32 sw, u32 sh, u32 *dst, u32 w, u32 h) {
  for (u32 y = 0; y < h; y++) {
    u32 sy0 = (u32)((u64)y * sh / h);
    u32 sy1 = (u32)((u64)(y + 1) * sh / h);
    if (sy1 == sy0) {
      sy1 = sy0 + 1;
    }
    for (u32 x = 0; x < w; x++) {
      u32 sx0 = (u32)((u64)x * sw / w);
      u32 sx1 = (u32)((u64)(x + 1) * sw / w);
      if (sx1 == sx0) {
        sx1 = sx0 + 1;
      }
      u64 r = 0, g = 0, b = 0, a = 0;
      for (u32 sy = sy0; sy < sy1; sy++) {
        const u8 *p = src + ((u64)sy * sw + sx0) * 4;
        for (u32 sx = sx0; sx < sx1; sx++, p += 4) {
          r += p[0];
          g += p[1];
          b += p[2];
          a += p[3];
        }
      }
      u64 n = (u64)(sy1 - sy0) * (sx1 - sx0);
      dst[(u64)y * w + x] = (u32)(a / n) << 24 | (u32)(r / n) << 16 |
                            (u32)(g / n) << 8 | (u32)(b / n);
    }
  }
}

static err_t stb_error(void) {
  const char *reason = stbi_failure_reason();
  if (reason && 0 == strcmp(reason, "outofmem")) {
    return ERROR_NO_MEMORY;
  }
  return ERROR_INVALID_FORMAT;
}

static err_t decode(const struct image_request *req, int file_shm, int out_shm,
                    struct image_reply *reply) {
  if (0 == req->file_length || req->file_length > IMAGEDEC_MAX_FILE) {
    return ERROR_INVALID_ARGUMENT;
  }
  err_t e;
  void *file;
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, req->file_length, PROT_READ,
                                    MAP_SHARED, file_shm, 0, &file))) {
    return e;
  }

  int sw, sh, channels;
  u8 *rgba = stbi_load_from_memory(file, (int)req->file_length, &sw, &sh,
                                   &channels, 4);
  UNUSED(sa_munmap(file, req->file_length));
  if (!rgba) {
    return stb_error();
  }

  u32 w, h;
  fit((u32)sw, (u32)sh, req->max_width, req->max_height, &w, &h);
  u64 bytes = (u64)w * h * 4;
  if (bytes > req->out_length) {
    stbi_image_free(rgba);
    return ERROR_BUFFER_TOO_SMALL;
  }
  void *out;
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, out_shm, 0, &out))) {
    stbi_image_free(rgba);
    return e;
  }
  downscale(rgba, (u32)sw, (u32)sh, out, w, h);
  UNUSED(sa_munmap(out, bytes));
  stbi_image_free(rgba);

  reply->width = w;
  reply->height = h;
  reply->stride = w * 4;
  reply->source_width = (u32)sw;
  reply->source_height = (u32)sh;
  return ERROR_SUCCESS;
}

static void answer(const struct image_request *req, u64 len, const int *ods,
                   u64 count, err_t forced) {
  struct image_reply reply;
  memset(&reply, 0, sizeof(reply));
  if (IMAGE_REQUEST_ODS != count || sizeof(*req) != len) {
    reply.status = ERROR_INVALID_ARGUMENT;
  } else if (ERROR_SUCCESS != forced) {
    reply.status = forced;
  } else {
    reply.status = decode(req, ods[IMAGE_REQUEST_FILE], ods[IMAGE_REQUEST_OUT],
                          &reply);
  }
  if (IMAGE_REQUEST_ODS == count) {
    UNUSED(sa_ipc_send(ods[IMAGE_REQUEST_REPLY], &reply, sizeof(reply), NULL,
                       0, NULL, 0));
  }
}

#define IMAGEDEC_MAX_CHILDREN 8

int main(int argc, char **argv) {
  int requests;
  if (argc < 2 || -1 == mount_table_resolve(argv[1], &requests, NULL)) {
    return 1;
  }
  bool fork_each = !(argc > 2 && 0 == strcmp(argv[2], "nofork"));
  size_t children = 0;

  for (;;) {
    while (children > 0 &&
           ERROR_SUCCESS == waitod_nohang(-1, NULL, NULL)) {
      children--;
    }
    struct image_request req;
    int ods[IMAGE_REQUEST_ODS];
    u64 len = 0, count = 0;
    err_t e = sa_ipc_recv(requests, &req, sizeof(req), &len, ods,
                          IMAGE_REQUEST_ODS, &count, TIMEOUT_IPC_FOREVER);
    if (ERROR_SUCCESS != e) {
      for (; children > 0; children--) {
        UNUSED(waitod(-1, NULL, NULL));
      }
      return ERROR_IPC_CHANNEL_CLOSED == e ? 0 : 1;
    }
    if (count > IMAGE_REQUEST_ODS) {
      count = IMAGE_REQUEST_ODS;
    }

    bool well_formed = IMAGE_REQUEST_ODS == count && sizeof(req) == len;
    if (!fork_each || !well_formed) {
      answer(&req, len, ods, count, ERROR_SUCCESS);
    } else {
      if (IMAGEDEC_MAX_CHILDREN == children) {
        UNUSED(waitod(-1, NULL, NULL));
        children--;
      }
      pid_t pid;
      if (ERROR_SUCCESS != (e = sa_fork(&pid))) {
        answer(&req, len, ods, count, e);
      } else if (0 == pid) {
        int keep[] = {ods[0], ods[1], ods[2], sa_default_allocator()};
        if (ERROR_SUCCESS != sa_close_all_except(keep, 4)) {
          exit(1);
        }
        answer(&req, len, ods, count, ERROR_SUCCESS);
        exit(0);
      } else {
        children++;
      }
    }
    for (u64 i = 0; i < count; i++) {
      close(ods[i]);
    }
  }
}
