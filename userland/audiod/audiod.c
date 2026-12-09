// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// The audio mixer. It serves the same protocol it consumes from the device,
// so a client cannot tell mixer from driver. It never converts formats.

#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/audioproto.h>
#include <sys/shm.h>
#include <sys/mman.h>
#include <sys/uptime.h>
#include <typedefs.h>
#include <unistd.h>

#include "../libaudio/audio_client.h"
#include "../libfsserver/fsserver.h"

#define LOG(fmt, ...) logmsg("audiod", fmt, ##__VA_ARGS__)

#define MAX_STREAMS 8

// Temporary diagnostic
#define AUDIOD_DIAG 0

struct stream {
  bool in_use;
  int conn; // its closure ends the stream
  int region_od;
  struct audio_region *region;
  u64 bytes;
  // Stream frame minus the device frame it was mixed into: republishes the
  // device clock in the stream's own numbering.
  i64 clock_offset;
  bool clock_valid;
};

// Below the floor a short client is mixed anyway, or the card runs dry; above
// it, waiting for the client beats inserting silence it could have filled.
#define QUEUE_FLOOR_PERIODS 4
#define QUEUE_TARGET_PERIODS 8

static struct stream streams[MAX_STREAMS];
static struct audio_stream out; // the driver's ring, we are its producer
static bool feeding;

// Static: too large for a task stack.
static i32 accum[AUDIO_PERIOD_FRAMES * AUDIO_CHANNELS];
static i16 scratch[AUDIO_PERIOD_FRAMES * AUDIO_CHANNELS];
static i16 mixed[AUDIO_PERIOD_FRAMES * AUDIO_CHANNELS];

static struct stream *stream_by_conn(int conn) {
  for (int i = 0; i < MAX_STREAMS; i++) {
    if (streams[i].in_use && streams[i].conn == conn) {
      return &streams[i];
    }
  }
  return NULL;
}

static int count_active_streams(void) {
  int n = 0;
  for (int i = 0; i < MAX_STREAMS; i++) {
    if (streams[i].in_use && streams[i].region) {
      n++;
    }
  }
  return n;
}

static void stream_release(struct stream *s) {
  if (s->region) {
    sa_munmap(s->region, s->bytes);
    s->region = NULL;
  }
  if (-1 != s->region_od) {
    close(s->region_od);
    s->region_od = -1;
  }
  s->in_use = false;
  s->conn = -1;
}

static bool stream_alloc_region(struct stream *s) {
  u64 bytes = audio_region_bytes(AUDIO_RING_FRAMES);
  int od;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_shm_create(bytes, &od))) {
    LOG("sa_shm_create for a stream region failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  void *virt = NULL;
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, od, 0, &virt))) {
    LOG("sa_mmap of a stream region failed: %s (%d)\n", error_name(e), e);
    close(od);
    return false;
  }

  // DMA memory comes back uninitialised.
  memset(virt, 0, bytes);
  struct audio_region *r = virt;
  r->magic = AUDIO_REGION_MAGIC;
  r->version = AUDIO_REGION_VERSION;
  r->format = AUDIO_FMT_S16LE;
  r->rate = AUDIO_RATE;
  r->channels = AUDIO_CHANNELS;
  r->ring_frames = AUDIO_RING_FRAMES;
  r->period_frames = AUDIO_PERIOD_FRAMES;
  r->gain_q16 = AUDIO_GAIN_UNITY;
  r->state = AUDIO_STATE_PAUSED;

  s->region_od = od;
  s->region = r;
  s->bytes = bytes;
  return true;
}

// Each client reads the device clock from its own region, in its own frames.
static void publish_clocks(void) {
  u64 device_frames, device_us;
  if (!audio_clock_read(out.region, &device_frames, &device_us)) {
    return;
  }
  for (int i = 0; i < MAX_STREAMS; i++) {
    struct stream *s = &streams[i];
    if (!s->in_use || !s->region || !s->clock_valid) {
      continue;
    }
    struct audio_region *r = s->region;
    i64 played = (i64)device_frames + s->clock_offset;
    if (played < 0) {
      played = 0;
    }
    if ((u64)played > r->read_pos) {
      played = (i64)r->read_pos;
    }
    // played_at_us first: frames_played is the sequence counter readers check.
    r->played_at_us = device_us;
    r->frames_played = (u64)played;
  }
}

// Mixes whole periods into the device ring, keeping the amount queued
// ahead of the hardware between the floor and the target above.
static void audiod_mix(void) {
  struct audio_region *dst = out.region;
  if (!dst) {
    return;
  }

  int active = count_active_streams();
  if (0 == active) {
    // Only safe with nothing playing: pausing mid-stream would click.
    if (feeding) {
      dst->state = AUDIO_STATE_PAUSED;
      feeding = false;
      LOG("idle, stopped feeding the device\n");
    }
    return;
  }
  if (!feeding) {
    dst->state = AUDIO_STATE_RUNNING;
    feeding = true;
  }

  for (;;) {
    u64 queued = dst->write_pos - dst->read_pos;
    if (queued >= (u64)QUEUE_TARGET_PERIODS * AUDIO_PERIOD_FRAMES) {
      break;
    }
    if (audio_writable(dst) < AUDIO_PERIOD_FRAMES) {
      break;
    }

    // Let the device park rather than feed it silence, which would advance
    // every stream's clock past data it never supplied.
    bool any_available = false;
    for (int i = 0; i < MAX_STREAMS; i++) {
      struct audio_region *r = streams[i].region;
      if (streams[i].in_use && r && AUDIO_STATE_RUNNING == r->state &&
          audio_readable(r) > 0) {
        any_available = true;
        break;
      }
    }
    if (!any_available) {
      break;
    }

    // Above the floor, a stream short of a whole period is not late yet.
    bool urgent =
        queued < (u64)QUEUE_FLOOR_PERIODS * AUDIO_PERIOD_FRAMES;
    if (!urgent) {
      bool all_ready = true;
      for (int i = 0; i < MAX_STREAMS; i++) {
        struct audio_region *r = streams[i].region;
        if (!streams[i].in_use || !r ||
            AUDIO_STATE_RUNNING != r->state) {
          continue;
        }
        if (audio_readable(r) < AUDIO_PERIOD_FRAMES) {
          all_ready = false;
          break;
        }
      }
      if (!all_ready) {
        break;
      }
    }

    u64 chunk_end = dst->write_pos + AUDIO_PERIOD_FRAMES;
    memset(accum, 0, sizeof(accum));

    for (int i = 0; i < MAX_STREAMS; i++) {
      struct stream *s = &streams[i];
      if (!s->in_use || !s->region) {
        continue;
      }
      struct audio_region *r = s->region;
      if (AUDIO_STATE_RUNNING != r->state) {
        continue;
      }

      u64 available = audio_readable(r);
      u32 n = (available < AUDIO_PERIOD_FRAMES) ? (u32)available
                                                : AUDIO_PERIOD_FRAMES;

      // Only a partial period is an underrun: supplying nothing means the
      // client has simply delivered everything it wrote.
      if (0 < n && n < AUDIO_PERIOD_FRAMES) {
        r->underruns++;
      }

      if (0 == n) {
        continue;
      }

      audio_ring_read(r, r->read_pos, scratch, n);
      u32 gain = r->gain_q16;
      u32 samples = n * r->channels;
      if (AUDIO_GAIN_UNITY == gain) {
        for (u32 k = 0; k < samples; k++) {
          accum[k] += scratch[k];
        }
      } else {
        for (u32 k = 0; k < samples; k++) {
          accum[k] += ((i32)scratch[k] * (i32)gain) >> 16;
        }
      }
      r->read_pos += n;

      // Only remapped after contributing: from an unmoved read_pos the clock
      // would drift away from its samples and never reach their end.
      s->clock_offset = (i64)r->read_pos - (i64)chunk_end;
      s->clock_valid = true;
    }

    for (u32 k = 0; k < AUDIO_PERIOD_FRAMES * AUDIO_CHANNELS; k++) {
      i32 v = accum[k];
      if (v > 32767) {
        v = 32767;
      } else if (v < -32768) {
        v = -32768;
      }
      mixed[k] = (i16)v;
    }

    audio_ring_write(dst, dst->write_pos, mixed, AUDIO_PERIOD_FRAMES);
    // Published only after the samples are in place: write_pos is what
    // releases this range to the hardware.
    dst->write_pos += AUDIO_PERIOD_FRAMES;
  }

  publish_clocks();

#if AUDIOD_DIAG
  {
    static u64 last_ms;
    u64 now = uptime_ms();
    if (now - last_ms >= 1000) {
      last_ms = now;
      struct audio_region *r0 = streams[0].region;
      LOG("diag dev wp=%llu rp=%llu played=%llu queued=%llu under=%u | "
          "s0 wp=%llu rp=%llu played=%llu under=%u state=%u off=%lld\n",
          (unsigned long long)dst->write_pos,
          (unsigned long long)dst->read_pos,
          (unsigned long long)dst->frames_played,
          (unsigned long long)(dst->write_pos - dst->read_pos),
          dst->underruns,
          r0 ? (unsigned long long)r0->write_pos : 0,
          r0 ? (unsigned long long)r0->read_pos : 0,
          r0 ? (unsigned long long)r0->frames_played : 0,
          r0 ? r0->underruns : 0, r0 ? r0->state : 0,
          (long long)streams[0].clock_offset);
    }
  }
#endif
}

// "stream" mints the channel whose closure ends the stream; "region" then
// lends the ring on that channel.
static err_t audiod_open(int connection, const char *path, int flags,
                         int *out_client, int *out_server, u64 request_id,
                         int reply) {
  (void)flags;
  (void)request_id;
  (void)reply;

  if (0 == strcmp(path, "stream")) {
    struct stream *s = NULL;
    for (int i = 0; i < MAX_STREAMS; i++) {
      if (!streams[i].in_use) {
        s = &streams[i];
        break;
      }
    }
    if (!s) {
      return ERROR_EXHAUSTED;
    }

    int reader, writer;
    if (-1 == channel(&reader, &writer)) {
      return ERROR_NO_MEMORY;
    }
    memset(s, 0, sizeof(*s));
    s->in_use = true;
    s->conn = reader;
    s->region_od = -1;
    if (!stream_alloc_region(s)) {
      s->in_use = false;
      close(reader);
      close(writer);
      return ERROR_NO_MEMORY;
    }

    *out_client = writer;
    *out_server = reader; // fs_server_run starts watching this for us
    LOG("stream opened, %d active\n", count_active_streams());
    return ERROR_SUCCESS;
  }

  if (0 == strcmp(path, "region")) {
    struct stream *s = stream_by_conn(connection);
    if (!s || !s->region) {
      return ERROR_NO_FILE;
    }
    *out_client = s->region_od;
    *out_server = -1;
    return ERROR_SUCCESS;
  }

  return ERROR_NO_FILE;
}

static void audiod_close(int connection) {
  struct stream *s = stream_by_conn(connection);
  if (!s) {
    return;
  }
  LOG("stream closed after %llu frames, %u underrun(s)\n",
      (unsigned long long)s->region->read_pos, s->region->underruns);
  stream_release(s);
}

static const struct fs_server_ops audiod_ops = {
    .open = audiod_open,
    .close = audiod_close,
};

int main(int argc, char **argv) {
  if (argc < 3) {
    LOG("usage: audiod <device-path> <serve-path>\n");
    return 1;
  }
  for (int i = 0; i < MAX_STREAMS; i++) {
    streams[i].conn = -1;
    streams[i].region_od = -1;
  }

  int device;
  if (-1 == mount_table_resolve(argv[1], &device, NULL)) {
    LOG("'%s' not in our mount table: %s (errno %d)\n", argv[1],
        strerror(errno), errno);
    return 1;
  }
  err_t e;
  if (ERROR_SUCCESS != (e = audio_stream_open_on(device, &out))) {
    LOG("could not open a stream on the device: %s (%d)\n", error_name(e), e);
    return 1;
  }
  LOG("device: %u Hz, %u ch, ring %u frames, period %u frames\n",
      out.region->rate, out.region->channels, out.region->ring_frames,
      out.region->period_frames);

  int serve_reader;
  if (-1 == mount_table_resolve(argv[2], &serve_reader, NULL)) {
    LOG("'%s' not in our mount table: %s (errno %d)\n", argv[2],
        strerror(errno), errno);
    return 1;
  }
  LOG("serving '%s'\n", argv[2]);

  int server_channels[] = {serve_reader};
  if (!fs_server_init(server_channels, 1, &audiod_ops)) {
    LOG("fs_server_init failed\n");
    return 1;
  }

  // Every half period, so the device ring never comes close to draining.
  for (;;) {
    fs_server_wait((i32)(1000 * AUDIO_PERIOD_FRAMES / AUDIO_RATE / 2));
    fs_server_dispatch();
    audiod_mix();
  }

}
