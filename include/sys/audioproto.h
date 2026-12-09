// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_AUDIOPROTO_H
#define SYS_AUDIOPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <stdbool.h>
#include <typedefs.h>

// The shared-memory convention a PCM stream moves over, in the same
// spirit as fsproto.h: a userland-only agreement the kernel knows
// nothing about. One sa_dma_alloc()'d region per link, handed to the
// peer as the fd attached to an OPEN reply and sa_mmap()'d there - the
// same handoff wmx_open() already does for "frame".
//
// Every link in an audio chain uses this same layout, so a mixer is a
// consumer of N of these and a producer on one more, with no second
// protocol involved. Each link gets its own private region; what is
// shared is the layout, not the memory.
//
// Layout: this header in the first AUDIO_HEADER_SIZE bytes, then
// ring_frames * channels interleaved samples.

#define AUDIO_REGION_MAGIC 0x30445541 // "AUD0"
#define AUDIO_REGION_VERSION 1
#define AUDIO_HEADER_SIZE 4096

#define AUDIO_FMT_S16LE 1

// The only format anything speaks today, and what the AC'97 hardware
// does natively. Deliberately not negotiable: the server fills these
// in before the client ever sees the region, and a client that wants
// something else converts on its own side. Putting a resampler and a
// format-conversion matrix in the server is where most of the bulk of
// ALSA/PulseAudio lives, and nothing here needs it.
#define AUDIO_RATE 48000
#define AUDIO_CHANNELS 2
#define AUDIO_BYTES_PER_FRAME (AUDIO_CHANNELS * (u32)sizeof(i16))

// 10ms at 48kHz. The quantum every stage of the chain works in.
#define AUDIO_PERIOD_FRAMES 480
// One per AC'97 buffer-descriptor-list entry, so the BDL is a static
// 1:1 map onto this ring and never has to be rewritten (see ac97d).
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

  // Monotonic frame counts that never wrap, rather than indices into
  // the ring: the difference between them is the fill level with no
  // full-vs-empty ambiguity to resolve, and since each side writes
  // only its own cursor there is nothing to lock. Single producer,
  // single consumer, no more.
  volatile u64 write_pos;
  volatile u64 read_pos;

  // The audio clock: how many frames have actually left the DAC, and
  // when that was true, in the same microsecond base as sys/tsc.h's
  // rdtsc-derived clock. A consumer of this interpolates against its
  // own rdtsc to get a position between updates, which is what lets a
  // player slave video to audio with no syscall in the path.
  //
  // Read as a pair via audio_clock_read() below. The ordering rule the
  // consumer must follow: write played_at_us first, frames_played
  // second. frames_played is monotonic, so it doubles as the sequence
  // counter and no separate one is needed.
  //
  // This is the only genuinely subtle thing in this header, and it has
  // no barriers because none are available - there is no userland
  // atomics or fence facility in this tree at all. It is safe on
  // x86_64 for three specific reasons: naturally-aligned 64-bit loads
  // and stores are atomic, volatile stops the compiler reordering the
  // pair, and x86-TSO stops the CPU reordering two stores. A port to a
  // weakly-ordered architecture would need real release/acquire here.
  volatile u64 played_at_us;
  volatile u64 frames_played;

  // Producer-settable, applied by the consumer. Lives here rather than
  // behind an IPC call so a fade can be done per-period without a
  // syscall per step.
  volatile u32 gain_q16;
  volatile u32 state;

  // Consumer-incremented: one per period it wanted data for and found
  // none. The headline health metric - a sustained run that ends with
  // this at zero is the pass condition, and it is also the cheapest
  // scheduler-tail measurement available, since it counts the times a
  // wakeup came too late to matter.
  volatile u32 underruns;
};

// Samples live immediately after the header. Interleaved, so frame N
// occupies channels samples starting at N * channels.
static inline i16 *audio_samples(struct audio_region *r) {
  return (i16 *)((u8 *)r + AUDIO_HEADER_SIZE);
}

static inline u64 audio_region_bytes(u32 ring_frames) {
  return AUDIO_HEADER_SIZE + (u64)ring_frames * AUDIO_BYTES_PER_FRAME;
}

// Frames the consumer has not yet passed, i.e. what the producer still
// owes the hardware.
static inline u64 audio_readable(const struct audio_region *r) {
  return r->write_pos - r->read_pos;
}

// Free space, in frames. The producer may write exactly this many
// before it has to wait for read_pos to advance.
static inline u64 audio_writable(const struct audio_region *r) {
  return r->ring_frames - (r->write_pos - r->read_pos);
}

// Frames from `pos` to the end of the ring, so a caller copying a run
// knows where it has to split. Both sides address the ring by absolute
// position and let this do the wrapping.
static inline u32 audio_contiguous(const struct audio_region *r, u64 pos) {
  return (u32)(r->ring_frames - (pos % r->ring_frames));
}

static inline i16 *audio_frame_at(struct audio_region *r, u64 pos) {
  return audio_samples(r) + (pos % r->ring_frames) * r->channels;
}

// Reads the (frames_played, played_at_us) pair consistently - see the
// ordering note on those fields. Returns false if it could not get a
// stable pair, which only happens if the consumer updated the clock
// twice during the read; a caller that cares can simply try again.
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

// True if this region is one we understand. Checked by both sides on
// map: the graphics path's equivalent derives its layout independently
// on each side from argv with nothing validating that they agree, and
// a ring is far less forgiving of a mismatch than a pixel buffer.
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
