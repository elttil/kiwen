// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include "chacha20.h"
#include <string.h>

#define ROTL(a, b) (((a) << (b)) | ((a) >> (32 - (b))))
#define QR(a, b, c, d)                                                         \
  (a += b, d ^= a, d = ROTL(d, 16), c += d, b ^= c, b = ROTL(b, 12), a += b,   \
   d ^= a, d = ROTL(d, 8), c += d, b ^= c, b = ROTL(b, 7))
#define ROUNDS 20

void chacha_block(u32 out[16], u32 const in[16]) {
  int i;
  u32 x[16];

  for (i = 0; i < 16; ++i) {
    x[i] = in[i];
  }
  for (i = 0; i < ROUNDS; i += 2) {
    QR(x[0], x[4], x[8], x[12]);
    QR(x[1], x[5], x[9], x[13]);
    QR(x[2], x[6], x[10], x[14]);
    QR(x[3], x[7], x[11], x[15]);

    QR(x[0], x[5], x[10], x[15]);
    QR(x[1], x[6], x[11], x[12]);
    QR(x[2], x[7], x[8], x[13]);
    QR(x[3], x[4], x[9], x[14]);
  }
  for (i = 0; i < 16; ++i) {
    out[i] = x[i] + in[i];
  }
}

static const u32 chacha_constants[4] = {
    // "expand 32-byte k"
    0x61707865,
    0x3320646e,
    0x79622d32,
    0x6b206574,
};

static void wipe(void *p, size_t n) {
  volatile u8 *v = p;
  for (; n > 0; n--) {
    *v++ = 0;
  }
}

static void rekey(u32 state[16], const u8 *key_nonce) {
  memcpy(state + CHACHA20_KEY, key_nonce, CHACHA20_KEY_SIZE);
  memcpy(state + CHACHA20_NONCE, key_nonce + CHACHA20_KEY_SIZE,
         CHACHA20_NONCE_SIZE);
  state[CHACHA20_COUNT] = 0;
}

// TODO: state word 15 is never set and stays zero.
void chacha_seed(u32 state[16], const u8 key_nonce[CHACHA20_KEY_NONCE_SIZE]) {
  memcpy(state, chacha_constants, sizeof(chacha_constants));
  rekey(state, key_nonce);
}

static void next_block(u32 state[16], u32 out[16]) {
  chacha_block(out, state);
  if (CHACHA20_COUNT_MAX == state[CHACHA20_COUNT]) {
    rekey(state, (u8 *)out);
    chacha_block(out, state);
  }
  state[CHACHA20_COUNT]++;
}

// Every call ends by replacing key and nonce with keystream it never
// returned, so a captured state cannot reproduce earlier output.
void chacha_get_random_fast_key_erasure(u32 state[16], void *buffer, u64 len) {
  u32 keystream[16];
  u8 *out = buffer;
  u64 unused = 0;
  while (len > 0) {
    next_block(state, keystream);
    u64 n = (len < CHACHA20_BLOCK_SIZE) ? len : CHACHA20_BLOCK_SIZE;
    memcpy(out, keystream, n);
    out += n;
    len -= n;
    unused = CHACHA20_BLOCK_SIZE - n;
  }
  if (unused < CHACHA20_KEY_NONCE_SIZE) {
    next_block(state, keystream);
    unused = CHACHA20_BLOCK_SIZE;
  }
  rekey(state, (u8 *)keystream + CHACHA20_BLOCK_SIZE - unused);
  wipe(keystream, sizeof(keystream));
}

void chacha_derive(u32 parent[16], u32 child[16]) {
  u8 key_nonce[CHACHA20_KEY_NONCE_SIZE];
  chacha_get_random_fast_key_erasure(parent, key_nonce, sizeof(key_nonce));
  chacha_seed(child, key_nonce);
  wipe(key_nonce, sizeof(key_nonce));
}

void chacha_update_entropy(u32 state[16], const u8 *entropy, size_t length) {
  u32 keystream[16];
  next_block(state, keystream);
  u8 *key_nonce = (u8 *)keystream;
  for (size_t i = 0; i < length; i++) {
    key_nonce[i % CHACHA20_KEY_NONCE_SIZE] ^= entropy[i];
  }
  rekey(state, key_nonce);
  wipe(keystream, sizeof(keystream));
}
