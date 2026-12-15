// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "audio_client.h"

static void stream_reset(struct audio_stream *s) {
  memset(s, 0, sizeof(*s));
  s->ctl = -1;
  s->region_od = -1;
}

static err_t finish_open(int ctl, struct audio_stream *out) {
  stream_reset(out);
  int reply_od;
  int connection;
  if (-1 == open_async_on(ctl, "region", O_RDWR, &reply_od, &connection)) {
    close(ctl);
    return ERROR_NO_FILE;
  }
  int region_od = open_result(reply_od, connection);
  if (-1 == region_od) {
    close(ctl);
    return ERROR_NO_FILE;
  }

  u64 bytes = audio_region_bytes(AUDIO_RING_FRAMES);
  struct audio_region *r = NULL;
  err_t err = sa_mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                      region_od, 0, (void **)&r);
  if (ERROR_SUCCESS != err) {
    close(region_od);
    close(ctl);
    return err;
  }
  if (!audio_region_valid(r)) {
    sa_munmap(r, bytes);
    close(region_od);
    close(ctl);
    return ERROR_INVALID_ARGUMENT;
  }

  out->ctl = ctl;
  out->region_od = region_od;
  out->region = r;
  out->bytes = bytes;
  return ERROR_SUCCESS;
}

err_t audio_stream_open(const char *service_path, struct audio_stream *out) {
  stream_reset(out);
  char path[128];
  snprintf(path, sizeof(path), "%s/stream", service_path);
  int ctl = open_retry(path, O_RDWR, 3000, 20);
  if (-1 == ctl) {
    return ERROR_NO_FILE;
  }
  return finish_open(ctl, out);
}

err_t audio_stream_open_async(const char *service_path, int *out_reply_od,
                              int *out_connection) {
  char path[128];
  snprintf(path, sizeof(path), "%s/stream", service_path);
  if (-1 == open_async(path, O_RDWR, out_reply_od, out_connection)) {
    return ERROR_NO_FILE;
  }
  return ERROR_SUCCESS;
}

err_t audio_stream_open_poll(int reply_od, int connection,
                             struct audio_stream *out, bool *out_ready) {
  stream_reset(out);
  *out_ready = false;
  int ctl = -1;
  int ready = open_result_poll(reply_od, connection, &ctl);
  if (0 == ready) {
    return ERROR_SUCCESS;
  }
  *out_ready = true;
  if (-1 == ctl) {
    return ERROR_NO_FILE;
  }
  // Blocking is fine here: the server has already answered once.
  return finish_open(ctl, out);
}

err_t audio_stream_open_on(int service, struct audio_stream *out) {
  stream_reset(out);
  int reply_od;
  int connection;
  if (-1 == open_async_on(service, "stream", O_RDWR, &reply_od, &connection)) {
    return ERROR_NO_FILE;
  }
  int ctl = open_result(reply_od, connection);
  if (-1 == ctl) {
    return ERROR_NO_FILE;
  }
  return finish_open(ctl, out);
}

void audio_stream_close(struct audio_stream *s) {
  if (s->region) {
    sa_munmap(s->region, s->bytes);
    s->region = NULL;
  }
  close(s->region_od);
  s->region_od = -1;
  // Last: closing ctl is what tells the server the stream is over.
  close(s->ctl);
  s->ctl = -1;
  stream_reset(s);
}

bool audio_stream_alive(const struct audio_stream *s) {
  return NULL != s->region;
}

void audio_ring_write(struct audio_region *r, u64 pos, const i16 *src,
                      u32 frames) {
  if (!r) {
    return;
  }
  u32 contig = audio_contiguous(r, pos);
  u32 first = (frames < contig) ? frames : contig;
  memcpy(audio_frame_at(r, pos), src, (size_t)first * AUDIO_BYTES_PER_FRAME);
  if (first < frames) {
    memcpy(audio_frame_at(r, pos + first), src + (size_t)first * r->channels,
           (size_t)(frames - first) * AUDIO_BYTES_PER_FRAME);
  }
}

void audio_ring_read(struct audio_region *r, u64 pos, i16 *dst, u32 frames) {
  if (!r) {
    return;
  }
  u32 contig = audio_contiguous(r, pos);
  u32 first = (frames < contig) ? frames : contig;
  memcpy(dst, audio_frame_at(r, pos), (size_t)first * AUDIO_BYTES_PER_FRAME);
  if (first < frames) {
    memcpy(dst + (size_t)first * r->channels, audio_frame_at(r, pos + first),
           (size_t)(frames - first) * AUDIO_BYTES_PER_FRAME);
  }
}
