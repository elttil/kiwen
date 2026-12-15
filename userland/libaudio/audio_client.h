// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef AUDIO_CLIENT_H
#define AUDIO_CLIENT_H
#include <error.h>
#include <stdbool.h>
#include <sys/audioproto.h>
#include <typedefs.h>

// Client half of the audio protocol (include/sys/audioproto.h), used against
// both audiod and the driver. Opening takes two steps because an OPEN reply
// carries one od: first a channel dedicated to the stream, then its region.

struct audio_stream {
  int ctl;       // this stream's own channel; closing it ends the stream
  int region_od; // the shared-memory region behind `region`
  struct audio_region *region;
  u64 bytes; // mapped length, for munmap
};

// `service_path` names a registry entry, e.g. "/ipc/audio" for the
// mixer or "/ipc/audio0" for the driver itself. Retries, because the
// server may not have attached yet.
WARN_UNUSED err_t audio_stream_open(const char *service_path,
                                    struct audio_stream *out);

// Same, on a connection already in hand rather than a path to open.
WARN_UNUSED err_t audio_stream_open_on(int service, struct audio_stream *out);

WARN_UNUSED bool audio_stream_alive(const struct audio_stream *s);

// The same open without blocking, for a caller that must keep answering
// others while the daemon may still be starting or never arrive. Call the
// poll half once per loop pass; *out_ready stays false while in flight.
WARN_UNUSED err_t audio_stream_open_async(const char *service_path,
                                          int *out_reply_od,
                                          int *out_connection);
WARN_UNUSED err_t audio_stream_open_poll(int reply_od, int connection,
                                         struct audio_stream *out,
                                         bool *out_ready);

void audio_stream_close(struct audio_stream *s);

// Ring copies that handle the wrap, so callers address the ring by
// absolute position and ignore where it ends.
void audio_ring_write(struct audio_region *r, u64 pos, const i16 *src,
                      u32 frames);
void audio_ring_read(struct audio_region *r, u64 pos, i16 *dst, u32 frames);

#endif // AUDIO_CLIENT_H
