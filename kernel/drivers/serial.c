// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/idt.h>
#include <arch/amd64/smp.h>
#include <atomic.h>
#include <channel.h>
#include <drivers/serial.h>
#include <io.h>
#include <kprintf.h>
#include <lock.h>
#include <object.h>
#include <stddef.h>
#include <string.h>
#include <sv.h>
#include <sys/fsproto.h>
#include <sys/stat.h>
#include <task.h>

// u16 *text_mode_ptr = (u16 *)0xB8000;
// uptr index = 0;

#define PORT 0x3f8 // COM1

bool serial_init(void) {
  outb(PORT + 1, 0x00); // Disable all interrupts
  outb(PORT + 3, 0x80); // Enable DLAB (set baud rate divisor)
  outb(PORT + 0, 0x03); // Set divisor to 3 (lo byte) 38400 baud
  outb(PORT + 1, 0x00); //                  (hi byte)
  outb(PORT + 3, 0x03); // 8 bits, no parity, one stop bit
  outb(PORT + 2, 0xC7); // Enable FIFO, clear them, with 14-byte threshold
  outb(PORT + 4, 0x0B); // IRQs enabled, RTS/DSR set
  outb(PORT + 4, 0x1E); // Set in loopback mode, test the serial chip
  outb(PORT + 0, 0xAE); // Test serial chip (send byte 0xAE and check if serial
                        // returns same byte)

  // Check if serial is faulty (i.e: not same byte as sent)
  if (inb(PORT + 0) != 0xAE) {
    return false;
  }

  // If serial is not faulty set it in normal operation mode
  // (not-loopback with IRQs enabled and OUT#1 and OUT#2 bits enabled)
  outb(PORT + 4, 0x0F);
  return true;
}

#define HISTORY_SIZE (128 * 1024)
static char history[HISTORY_SIZE];
// Bytes ever appended. Byte n lives at history[n % HISTORY_SIZE].
static volatile u64 history_written;
// Bytes out the port. Advanced only by drain_lock's holder, after the write.
static volatile u64 history_sent;
// Taken with interrupts masked, never across port I/O.
static lock_t history_lock;
static lock_t drain_lock;
// Set before either lock is taken: an NMI that prints from inside the console
// writes straight to the port instead of spinning on its own core's lock.
static volatile bool in_console[MAX_CORES];

static inline bool serial_interrupts_enabled(void) {
  u64 flags;
  __asm__ volatile("pushfq\n\tpop %0" : "=r"(flags));
  return 0 != (flags & (1ull << 9));
}

void serial_history_read(u64 position, char *buf, u64 capacity,
                         u64 *out_position, u64 *out_length) {
  u64 end = atomic_load_u64(&history_written);
  u64 oldest = end > HISTORY_SIZE ? end - HISTORY_SIZE : 0;
  if (position < oldest) {
    position = oldest;
  }
  if (position > end) {
    position = end;
  }
  u64 length = end - position < capacity ? end - position : capacity;
  for (u64 i = 0; i < length; i++) {
    buf[i] = history[(position + i) % HISTORY_SIZE];
  }
  *out_position = position;
  *out_length = length;
}

static int is_transmit_empty(void) {
  return inb(PORT + 5) & 0x20;
}

static void write_direct(const char *s, size_t length) {
  for (size_t i = 0; i < length; i++) {
    for (; 0 == is_transmit_empty();)
      ;
    outb(PORT, (u8)s[i]);
  }
}

// drain_lock held, interrupts masked. An empty transmit FIFO takes 16 bytes.
static u64 drain(u64 max) {
  u64 end = atomic_load_u64(&history_written);
  u64 at = history_sent;
  u64 n = 0;
  for (; at < end && n < max; at++, n++) {
    if (0 == n % 16) {
      for (; 0 == is_transmit_empty();)
        ;
    }
    outb(PORT, (u8)history[at % HISTORY_SIZE]);
  }
  atomic_store_u64(&history_sent, at);
  return n;
}

void serial_flush(void) {
  u8 core = core_id_get();
  if (in_console[core]) {
    return;
  }
  u64 end = atomic_load_u64(&history_written);
  while (atomic_load_u64(&history_sent) < end) {
    bool was_enabled = serial_interrupts_enabled();
    interrupts_disable();
    in_console[core] = true;
    lock_acquire(&drain_lock);
    drain(64);
    lock_release(&drain_lock);
    in_console[core] = false;
    if (was_enabled) {
      interrupts_enable();
    }
  }
}

void serial_kick(void) {
  u8 core = core_id_get();
  if (in_console[core]) {
    return;
  }
  while (atomic_load_u64(&history_sent) < atomic_load_u64(&history_written)) {
    bool was_enabled = serial_interrupts_enabled();
    interrupts_disable();
    in_console[core] = true;
    bool sending = lock_try(&drain_lock);
    if (sending) {
      drain(64);
      lock_release(&drain_lock);
    }
    in_console[core] = false;
    if (was_enabled) {
      interrupts_enable();
    }
    if (!sending) {
      return;
    }
    // A core whose lock_try() failed before the release left its bytes to
    // this one: the check below must not be read ahead of the release.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
  }
}

bool serial_drain_some(void) {
  u8 core = core_id_get();
  if (atomic_load_u64(&history_sent) == atomic_load_u64(&history_written)) {
    return false;
  }
  in_console[core] = true;
  bool sent = false;
  if (lock_try(&drain_lock)) {
    sent = 0 < drain(16);
    lock_release(&drain_lock);
  }
  in_console[core] = false;
  return sent;
}

void serial_panic_force_unlock(void) {
  in_console[core_id_get()] = false;
  lock_release(&history_lock);
  lock_release(&drain_lock);
}

static void append(const char *s, size_t length) {
  u8 core = core_id_get();
  if (in_console[core]) {
    write_direct(s, length);
    return;
  }
  for (;;) {
    bool was_enabled = serial_interrupts_enabled();
    interrupts_disable();
    in_console[core] = true;
    lock_acquire(&history_lock);
    u64 at = history_written;
    bool fits = at + length - atomic_load_u64(&history_sent) <= HISTORY_SIZE;
    if (fits) {
      for (size_t i = 0; i < length; i++) {
        history[(at + i) % HISTORY_SIZE] = s[i];
      }
      atomic_store_u64(&history_written, at + length);
    }
    lock_release(&history_lock);
    in_console[core] = false;
    if (was_enabled) {
      interrupts_enable();
    }
    if (fits) {
      return;
    }
    serial_flush();
  }
}

// Speaks the same fs_request/fs_reply wire protocol userspace fs servers
// do; serial is write-only over it. Served synchronously by
// channel_serviced_object_create, so there is no dispatch loop and the write
// happens inline before the reply goes back.
static WARN_UNUSED err_t serial_service(void *ctx, const void *request,
                                        size_t request_length, void *reply,
                                        size_t *reply_length) {
  (void)ctx;
  // A sender truncates to FS_REQUEST_HEADER_SIZE plus whatever it put in
  // path[]/data[], which still covers the fixed fields read below.
  if (request_length < FS_REQUEST_HEADER_SIZE) {
    return ERROR_INVALID_ARGUMENT;
  }
  const struct fs_request *req = request;
  struct fs_reply *rep = reply;
  memset(rep, 0, sizeof(*rep));
  rep->request_id = req->request_id;
  // How many real bytes of rep->data this op populated. WRITE's
  // rep->length is a byte count, not a sign that rep->data holds
  // anything.
  size_t reply_data_len = 0;

  if (FS_OP_WRITE == req->op) {
    size_t len = req->arg;
    if (len > FS_DATA_MAX || len > request_length - FS_REQUEST_HEADER_SIZE) {
      rep->status = ERROR_INVALID_ARGUMENT;
      *reply_length = FS_REPLY_HEADER_SIZE;
      return ERROR_SUCCESS;
    }
    append((const char *)req->data, len);
    task_poke_an_idle_core();
    rep->status = ERROR_SUCCESS;
    rep->length = len;
  } else if (FS_OP_STAT == req->op) {
    // fdopen() hard-fails if fstat() does, and every process's
    // _libc_setup() fdopens stdin/stdout/stderr. A plain character-device
    // stat is the correct answer, not an error.
    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_mode = S_IFCHR;
    memcpy(rep->data, &st, sizeof(st));
    rep->status = ERROR_SUCCESS;
    rep->length = sizeof(st);
    reply_data_len = sizeof(st);
  } else {
    // Serial is write-only over this wire protocol, plus the stat case
    // above.
    rep->status = ERROR_OPERATION_NOT_SUPPORTED;
  }

  *reply_length = FS_REPLY_HEADER_SIZE + reply_data_len;
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t serial_channel_object_create(struct object **out) {
  return channel_serviced_object_create(out, serial_service, NULL);
}

void serial_print(const char *s, size_t length) {
  append(s, length);
}
