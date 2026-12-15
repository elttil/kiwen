// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef LINEAR_H
#define LINEAR_H
// Mixing sRGB values directly darkens every edge: half of white over black
// comes out a quarter as bright as white. These tables convert a channel to
// linear light (0..LINEAR_MAX) for mixing, and back.
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#define LINEAR_MAX 4095

static uint16_t linear_from_srgb[256];
static uint8_t linear_to_srgb[LINEAR_MAX + 1];
static bool linear_ready;

static void linear_init(void) {
  for (int i = 0; i < 256; i++) {
    float v = (float)i / 255.0f;
    float l = v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
    linear_from_srgb[i] = (uint16_t)(l * LINEAR_MAX + 0.5f);
  }
  for (int i = 0; i <= LINEAR_MAX; i++) {
    float l = (float)i / LINEAR_MAX;
    float v =
        l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f;
    linear_to_srgb[i] = (uint8_t)(v * 255.0f + 0.5f);
  }
  linear_ready = true;
}

#endif // LINEAR_H
