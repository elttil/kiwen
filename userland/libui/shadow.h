// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SHADOW_H
#define SHADOW_H
// The soft shadow under windows and the bar's islands, shared so the
// compositor and the bar draw the same one.
#include <math.h>
#include <stdint.h>

// How dark the shadow of the rounded rectangle [x0, x1) x [y0, y1) with
// corner `radius` is at the centre of pixel (x, y), from 0 to `strength`.
// It is full under the rectangle moved a third of `size` down, so it falls
// mostly below, and fades out `size` pixels past that.
static float shadow_alpha(int32_t x0, int32_t y0, int32_t x1, int32_t y1,
                          int32_t radius, int32_t size, float strength,
                          int32_t x, int32_t y) {
  float half_w = (float)(x1 - x0) / 2.0f;
  float half_h = (float)(y1 - y0) / 2.0f;
  float cx = (float)x0 + half_w;
  float cy = (float)(y0 + size / 3) + half_h;
  float qx = fabsf((float)x + 0.5f - cx) - half_w + (float)radius;
  float qy = fabsf((float)y + 0.5f - cy) - half_h + (float)radius;
  float ox = qx > 0.0f ? qx : 0.0f;
  float oy = qy > 0.0f ? qy : 0.0f;
  float in = qx > qy ? qx : qy;
  float d = sqrtf(ox * ox + oy * oy) + (in < 0.0f ? in : 0.0f) - (float)radius;
  if (d >= (float)size) {
    return 0.0f;
  }
  if (d <= 0.0f) {
    return strength;
  }
  float t = 1.0f - d / (float)size;
  return strength * t * t;
}

// How far past its rectangle a shadow of `size` reaches on any side: it
// falls a third of `size` down, then fades out over `size`.
static int32_t shadow_room(int32_t size) {
  return size + size / 3;
}

#endif // SHADOW_H
