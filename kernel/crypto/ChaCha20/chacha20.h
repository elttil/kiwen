// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#ifndef CHACHA20_H
#define CHACHA20_H
#include <stddef.h>
#include <typedefs.h>

#define CHACHA20_KEY 4
#define CHACHA20_KEY_SIZE (8 * sizeof(u32))
#define CHACHA20_COUNT 12
#define CHACHA20_COUNT_MAX (0x100000000 - 1)
#define CHACHA20_NONCE 13
#define CHACHA20_NONCE_SIZE (2 * sizeof(u32))
#define CHACHA20_BLOCK_SIZE (16 * sizeof(u32))
#define CHACHA20_KEY_NONCE_SIZE (CHACHA20_KEY_SIZE + CHACHA20_NONCE_SIZE)

void chacha_block(u32 out[16], u32 const in[16]);
void chacha_seed(u32 state[16], const u8 key_nonce[CHACHA20_KEY_NONCE_SIZE]);
void chacha_get_random_fast_key_erasure(u32 state[16], void *buffer, u64 len);
void chacha_derive(u32 parent[16], u32 child[16]);
void chacha_update_entropy(u32 state[16], const u8 *entropy, size_t length);
#endif
