// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_AUDIOPROTO_H
#define SYS_AUDIOPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <stdbool.h>
#include <stddef.h>
#include <typedefs.h>

// The shared-memory region every link in an audio chain moves PCM over:
// this header in the first AUDIO_HEADER_SIZE bytes, then
// ring_frames * channels interleaved samples.

#define AUDIO_REGION_MAGIC 0x30445541 // "AUD0"
#define AUDIO_REGION_VERSION 1
#define AUDIO_HEADER_SIZE 4096

#define AUDIO_FMT_S16LE 1

// The only format: the server fills these in, and a client that wants
// another converts on its own side.
#define AUDIO_RATE 48000
#define AUDIO_CHANNELS 2
#define AUDIO_BYTES_PER_FRAME (AUDIO_CHANNELS * (u32)sizeof(i16))

// 10ms at 48kHz. The quantum every stage of the chain works in.
#define AUDIO_PERIOD_FRAMES 480
// One per AC'97 buffer-descriptor-list entry, so the BDL maps this ring 1:1.
#define AUDIO_PERIODS 32
#define AUDIO_RING_FRAMES (AUDIO_PERIOD_FRAMES * AUDIO_PERIODS)

#define AUDIO_GAIN_UNITY (1u << 16)

#define AUDIO_STATE_PAUSED 0
#define AUDIO_STATE_RUNNING 1

struct audio_region {
  u32 magic;
  u32 version;
  u32 format;
  u32 rate;
  u32 channels;
  u32 ring_frames;
  u32 period_frames;
  u32 reserved;

  // Monotonic frame counts that never wrap; each side writes only its own.
  // Single producer, single consumer.
  volatile u64 write_pos;
  volatile u64 read_pos;

  // Frames that have left the DAC, and when, in sys/tsc.h's microseconds.
  // The consumer writes played_at_us first, then frames_played, and readers
  // use audio_clock_read(). No fences: relies on x86-TSO store order.
  volatile u64 played_at_us;
  volatile u64 frames_played;

  // Set by the producer, applied by the consumer.
  volatile u32 gain_q16;
  volatile u32 state;

  // Consumer-incremented: periods it wanted data for and found none.
  volatile u32 underruns;
  u32 reserved_end;
};
_Static_assert(32 == offsetof(struct audio_region, write_pos),
               "audio_region is ABI");
_Static_assert(48 == offsetof(struct audio_region, played_at_us),
               "audio_region is ABI");
_Static_assert(72 == offsetof(struct audio_region, underruns),
               "audio_region is ABI");
_Static_assert(80 == sizeof(struct audio_region), "audio_region is ABI");

// Frame N is `channels` samples from N * channels.
static inline i16 *audio_samples(struct audio_region *r) {
  return (i16 *)((u8 *)r + AUDIO_HEADER_SIZE);
}

static inline u64 audio_region_bytes(u32 ring_frames) {
  return AUDIO_HEADER_SIZE + (u64)ring_frames * AUDIO_BYTES_PER_FRAME;
}

static inline u64 audio_readable(const struct audio_region *r) {
  return r->write_pos - r->read_pos;
}

static inline u64 audio_writable(const struct audio_region *r) {
  return r->ring_frames - (r->write_pos - r->read_pos);
}

// Frames from absolute position `pos` to the end of the ring.
static inline u32 audio_contiguous(const struct audio_region *r, u64 pos) {
  return (u32)(r->ring_frames - (pos % r->ring_frames));
}

static inline i16 *audio_frame_at(struct audio_region *r, u64 pos) {
  return audio_samples(r) + (pos % r->ring_frames) * r->channels;
}

// False if the consumer updated the clock during every attempt.
static inline bool audio_clock_read(const struct audio_region *r,
                                    u64 *out_frames, u64 *out_at_us) {
  for (int attempt = 0; attempt < 4; attempt++) {
    u64 frames = r->frames_played;
    u64 at_us = r->played_at_us;
    if (frames == r->frames_played) {
      *out_frames = frames;
      *out_at_us = at_us;
      return true;
    }
  }
  return false;
}

// Both sides check this on map.
static inline bool audio_region_valid(const struct audio_region *r) {
  return AUDIO_REGION_MAGIC == r->magic &&
         AUDIO_REGION_VERSION == r->version && AUDIO_FMT_S16LE == r->format &&
         0 != r->ring_frames && 0 != r->period_frames && 0 != r->channels &&
         0 == (r->ring_frames % r->period_frames);
}

#ifdef __cplusplus
}
#endif
#endif // SYS_AUDIOPROTO_H
