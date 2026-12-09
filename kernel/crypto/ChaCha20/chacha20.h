// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#ifndef CHACHA20_H
#define CHACHA20_H
#include <stddef.h>
#include <typedefs.h>

#define KEY 4
#define KEY_SIZE 8 * sizeof(u32)
#define COUNT 12
#define COUNT_SIZE sizeof(u32)
#define COUNT_MAX (0x100000000 - 1) // 2^32 - 1
#define NONCE 13
#define NONCE_SIZE 2 * sizeof(u32)
#define BLOCK_SIZE 16 * sizeof(u32)
#define KEY_NONCE_SIZE (KEY_SIZE + NONCE_SIZE)

void chacha_block(u32 out[16], u32 const in[16]);
void chacha_seed(u32 state[16], const u8 key_nonce[KEY_NONCE_SIZE]);
void chacha_get_random_fast_key_erasure(u32 state[16], void *buffer, u64 len);
void chacha_derive(u32 parent[16], u32 child[16]);
void chacha_update_entropy(u32 state[16], const u8 *entropy, size_t length);
#endif
