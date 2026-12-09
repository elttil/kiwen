// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
// FIXME: This is mostlikely incredibly inefficent and insecure.
#include <arch/amd64/idt.h>
#include <arch/amd64/msr.h>
#include <arch/amd64/smp.h>
#include <crypto/ChaCha20/chacha20.h>
#include <crypto/SHA1/sha1.h>
#include <crypto/SipHash/siphash.h>
#include <csprng.h>
#include <hwrng.h>
#include <lock.h>
#include <stddef.h>
#include <string.h>
#include <timer.h>

#define HASH_CTX SHA1_CTX
#define HASH_LEN SHA1_LEN

#define FOLD_INTERVAL_MS 1000
#define EVENTS_PER_CREDITED_BIT 64
#define RESEED_BITS 256
#define RESEED_MIN_MS 1000

// Lock order: input_pool_lock, then master_state_lock. Both are only
// taken with interrupts masked.
static lock_t input_pool_lock;
static HASH_CTX input_pool;
static u64 input_pool_credit;
static u64 last_reseed_ms;

static lock_t master_state_lock;
static struct csprng_state master_state;
static u64 master_generation;

static bool interrupts_save(void) {
  u64 flags;
  __asm__ volatile("pushfq\n\tpop %0" : "=r"(flags));
  interrupts_disable();
  return 0 != (flags & (1ull << 9));
}

static void interrupts_restore(bool was_enabled) {
  if (was_enabled) {
    interrupts_enable();
  }
}

void csprng_state_derive(struct csprng_state *state) {
  bool was_enabled = interrupts_save();
  lock_acquire(&master_state_lock);
  chacha_derive(master_state.block, state->block);
  state->generation = master_generation;
  lock_release(&master_state_lock);
  interrupts_restore(was_enabled);
}

void csprng_get_random(struct csprng_state *state, void *buffer, u64 len) {
  if (state->generation !=
      __atomic_load_n(&master_generation, __ATOMIC_ACQUIRE)) {
    csprng_state_derive(state);
  }
  chacha_get_random_fast_key_erasure(state->block, buffer, len);
}

u64 csprng_get_uniform(struct csprng_state *state, u64 upperbound) {
  const u64 max_64 = ~((u64)0);
  u64 x;
  if (max_64 == upperbound) {
    csprng_get_random(state, &x, sizeof(x));
    return x;
  }
  u64 range = upperbound + 1;
  u64 max = max_64 - (max_64 % range);
  do {
    csprng_get_random(state, &x, sizeof(x));
  } while (x >= max);
  return x % range;
}

// Interrupts masked: a task could migrate cores, or an ISR reuse this
// core's state, mid-call.
void csprng_core_get_random(void *buffer, u64 len) {
  bool was_enabled = interrupts_save();
  csprng_get_random(&kernel_threads[core_id_get()].csprng, buffer, len);
  interrupts_restore(was_enabled);
}

u64 csprng_core_get_uniform(u64 upperbound) {
  bool was_enabled = interrupts_save();
  u64 r = csprng_get_uniform(&kernel_threads[core_id_get()].csprng, upperbound);
  interrupts_restore(was_enabled);
  return r;
}

static void reseed_master(u64 now_ms) {
  u64 hw;
  if (hwrng_get(&hw)) {
    SHA1_Update(&input_pool, (u8 *)&hw, sizeof(hw));
  }
  u8 digest[HASH_LEN];
  SHA1_Final(&input_pool, digest);
  SHA1_Init(&input_pool);
  SHA1_Update(&input_pool, digest, HASH_LEN);
  input_pool_credit = 0;
  last_reseed_ms = now_ms;

  lock_acquire(&master_state_lock);
  chacha_update_entropy(master_state.block, digest, sizeof(digest));
  __atomic_store_n(&master_generation, master_generation + 1, __ATOMIC_RELEASE);
  lock_release(&master_state_lock);
}

void csprng_add_entropy(const void *buffer, u64 size) {
  bool was_enabled = interrupts_save();
  lock_acquire(&input_pool_lock);
  SHA1_Update(&input_pool, buffer, size);
  lock_release(&input_pool_lock);
  interrupts_restore(was_enabled);
}

// Linux random.c's fast_mix(): one SipRound per absorbed word.
static void fast_pool_mix(u64 pool[4], u64 v) {
  pool[3] ^= v;
  siphash_round(pool);
  pool[0] ^= v;
}

void csprng_add_entropy_fast(const void *buffer, u64 size) {
  bool was_enabled = interrupts_save();
  struct csprng_fast_pool *fp = &kernel_threads[core_id_get()].entropy;
  const u8 *p = buffer;
  for (; size > 0;) {
    u64 v = 0;
    u64 n = (size < sizeof(v)) ? size : sizeof(v);
    memcpy(&v, p, n);
    fast_pool_mix(fp->pool, v);
    p += n;
    size -= n;
  }
  interrupts_restore(was_enabled);
}

void csprng_add_interrupt_entropy(u64 vector, u64 rip, bool credit) {
  struct csprng_fast_pool *fp = &kernel_threads[core_id_get()].entropy;
  fast_pool_mix(fp->pool, rdtsc());
  fast_pool_mix(fp->pool, rip ^ (vector << 56));
  if (credit) {
    fp->events++;
  }
}

void csprng_core_tick(void) {
  struct csprng_fast_pool *fp = &kernel_threads[core_id_get()].entropy;
  u64 now = timer_get_ms();
  if (now - fp->last_fold_ms < FOLD_INTERVAL_MS) {
    return;
  }
  // Contended: keep the pool and fold on a later tick instead of spinning
  // in the timer interrupt.
  if (!lock_try(&input_pool_lock)) {
    return;
  }
  SHA1_Update(&input_pool, (u8 *)fp->pool, sizeof(fp->pool));
  input_pool_credit += fp->events / EVENTS_PER_CREDITED_BIT;
  fp->events %= EVENTS_PER_CREDITED_BIT;
  fp->last_fold_ms = now;
  // Not now - last: last_reseed_ms may come from a core whose TSC is ahead.
  if (input_pool_credit >= RESEED_BITS &&
      now >= last_reseed_ms + RESEED_MIN_MS) {
    reseed_master(now);
  }
  lock_release(&input_pool_lock);
}

void csprng_init(void) {
  const u8 zero_key_nonce[KEY_NONCE_SIZE] = {0};
  chacha_seed(master_state.block, zero_key_nonce);
  SHA1_Init(&input_pool);

  bool was_enabled = interrupts_save();
  lock_acquire(&input_pool_lock);
  reseed_master(0);
  lock_release(&input_pool_lock);
  interrupts_restore(was_enabled);
}
