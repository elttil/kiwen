// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <arch/amd64/apic.h>
#include <arch/amd64/idt.h>
#include <arch/amd64/smp.h>
#include <csprng.h>
#include <error.h>
#include <group.h>
#include <mmu.h>
#include <pci.h>
#include <stddef.h>
#include <sv.h>
#include <sys/ipc_control.h>
#include <sys/stat.h>
#include <sys/thread.h>
#include <sys/time.h>
#include <sys/types.h>
#include <syscall.h>
#include <syscalls.h>
#include <task.h>
#include <timer.h>
#include <ubuf.h>
#include <usage.h>

#include <kprintf.h>
#include <limits.h>

// An od register is an int sign-extended to 64 bits. Anything else becomes
// INT_MIN, which names no od and which no callee gives a meaning, as it
// does -1.
static int od_arg(u64 raw) {
  int od = (int)raw;
  return ((u64)(i64)od == raw) ? od : INT_MIN;
}

#define NS_PER_SEC 1000000000ULL

// `allow_default` admits TIMEOUT_DEFAULT_SEC, as TIMEOUT_IPC_DEFAULT.
static WARN_UNUSED err_t timeout_from_timespec(struct timespec ts,
                                               bool allow_default, u64 *out) {
  if (allow_default && TIMEOUT_DEFAULT_SEC == ts.tv_sec) {
    *out = TIMEOUT_IPC_DEFAULT;
    return ERROR_SUCCESS;
  }
  if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= (long)NS_PER_SEC) {
    return ERROR_INVALID_ARGUMENT;
  }
  *out = (ts.tv_sec >= TIMEOUT_FOREVER_SEC)
             ? TIMEOUT_IPC_FOREVER
             : (u64)ts.tv_sec * NS_PER_SEC + (u64)ts.tv_nsec;
  return ERROR_SUCCESS;
}

static struct timespec timespec_from_timeout(u64 ns) {
  if (TIMEOUT_IPC_FOREVER == ns) {
    return (struct timespec){.tv_sec = TIMEOUT_FOREVER_SEC};
  }
  if (TIMEOUT_IPC_DEFAULT == ns) {
    return (struct timespec){.tv_sec = TIMEOUT_DEFAULT_SEC};
  }
  return (struct timespec){.tv_sec = (time_t)(ns / NS_PER_SEC),
                           .tv_nsec = (long)(ns % NS_PER_SEC)};
}

// NULL is forever.
static WARN_UNUSED err_t timeout_get(u64 addr, bool allow_default,
                                     struct ubuf_optional *buf, u64 *out) {
  TRY(ubuf_user_optional(addr, sizeof(struct timespec), buf));
  struct timespec ts;
  bool present;
  TRY(copyin_optional(&ts, *buf, sizeof(ts), &present));
  if (!present) {
    *out = TIMEOUT_IPC_FOREVER;
    return ERROR_SUCCESS;
  }
  return timeout_from_timespec(ts, allow_default, out);
}

static WARN_UNUSED err_t timeout_put(struct ubuf_optional buf, u64 ns) {
  struct timespec ts = timespec_from_timeout(ns);
  return UBUF_PUT_OPTIONAL(buf, ts);
}

static WARN_UNUSED err_t syscall_close(int od) {
  return task_od_close(od);
}

#define RANDOMFILL_CHUNK 256

static WARN_UNUSED err_t syscall_randomfill(u64 buffer, u32 size) {
  struct ubuf out;
  TRY(ubuf_user(buffer, size, &out));
  u8 chunk[RANDOMFILL_CHUNK];
  for (u64 done = 0; done < size;) {
    u64 n = size - done < sizeof(chunk) ? size - done : sizeof(chunk);
    csprng_core_get_random(chunk, (u32)n);
    struct ubuf part;
    TRY(ubuf_slice(out, done, n, &part));
    TRY(copyout(part, chunk, n));
    done += n;
  }
  return ERROR_SUCCESS;
}

static WARN_UNUSED err_t syscall_alloc_mint(int parent_od, u64 tier, u64 limit,
                                            u64 out_od) {
  struct ubuf out;
  TRY(ubuf_user(out_od, sizeof(int), &out));
  return task_alloc_mint(parent_od, tier, limit, out);
}

static WARN_UNUSED err_t syscall_alloc_reduce(int od, u64 limit) {
  return task_alloc_reduce(od, limit);
}

static WARN_UNUSED err_t syscall_alloc_query(int od, u64 out_limit_addr,
                                             u64 out_left_addr) {
  struct ubuf out_limit, out_left;
  TRY(ubuf_user(out_limit_addr, sizeof(u64), &out_limit));
  TRY(ubuf_user(out_left_addr, sizeof(u64), &out_left));
  return task_alloc_query(od, out_limit, out_left);
}

static WARN_UNUSED err_t syscall_shm_create(u64 length, int alloc_od,
                                            u64 out_od) {
  struct ubuf out;
  TRY(ubuf_user(out_od, sizeof(int), &out));
  return task_shm_create(length, alloc_od, out);
}

static WARN_UNUSED err_t syscall_adjtime(int cap_od, u64 in_addr) {
  TRY(task_od_can_adjtime(cap_od));

  struct ubuf in;
  TRY(ubuf_user(in_addr, sizeof(struct timespec), &in));
  struct timespec delta;
  TRY(copyin(&delta, in, sizeof(delta)));
  return timer_adjtime(delta);
}

static WARN_UNUSED err_t syscall_uptime(u64 out_addr) {
  struct ubuf out;
  TRY(ubuf_user(out_addr, sizeof(struct timespec), &out));
  u64 ns = timer_get_user_facing_ns();
  struct timespec ts = {.tv_sec = (time_t)(ns / NS_PER_SEC),
                        .tv_nsec = (long)(ns % NS_PER_SEC)};
  return UBUF_PUT(out, ts);
}

static WARN_UNUSED err_t syscall_kpoll_create(u64 out_od, int alloc_od) {
  struct ubuf out;
  TRY(ubuf_user(out_od, sizeof(int), &out));
  return task_kpoll_create(alloc_od, out);
}

static WARN_UNUSED err_t syscall_tsc_mhz(u64 out_mhz) {
  struct ubuf out;
  TRY(ubuf_user(out_mhz, sizeof(u64), &out));
  u64 mhz = timer_get_tsc_mhz();
  return UBUF_PUT(out, mhz);
}

static WARN_UNUSED err_t syscall_core_count(u64 out_addr) {
  struct ubuf out;
  TRY(ubuf_user(out_addr, sizeof(u64), &out));
  u64 cores = smp_cores_alive();
  return UBUF_PUT(out, cores);
}

static WARN_UNUSED err_t syscall_mmap(void *addr, size_t length, int prot,
                                      int flags, int od, off_t offset,
                                      u64 out_addr, int alloc_od) {
  // NOTE: task_mmap has to ensure that addr can not be used in a
  // malicious way to allocate within the kernel region.
  if (offset < 0) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct ubuf out;
  TRY(ubuf_user(out_addr, sizeof(void *), &out));
  return task_mmap(addr, length, prot, flags, od, offset, out, alloc_od);
}

static WARN_UNUSED err_t syscall_munmap(void *addr, size_t length) {
  // Unverified: task_munmap() only compares addr, never dereferences it.
  return task_munmap(addr, length);
}

static WARN_UNUSED err_t syscall_mprotect(void *addr, size_t length, int prot) {
  // Unverified, like munmap: only compared against the mapping list.
  return task_mprotect(addr, length, prot);
}

// out_child_od is optional - NULL is plain fork(). When present it
// receives a capability to the new child.
static WARN_UNUSED err_t syscall_fork(struct syscall_arguments *regs,
                                      u64 pid_addr, u64 out_child_od,
                                      int alloc_od, int handle_alloc_od) {
  struct ubuf pid;
  TRY(ubuf_user(pid_addr, sizeof(pid_t), &pid));
  struct ubuf_optional child_od;
  TRY(ubuf_user_optional(out_child_od, sizeof(int), &child_od));
  return task_fork(regs, alloc_od, handle_alloc_od, pid, child_od);
}

static WARN_UNUSED err_t syscall_signal_send(int od, u64 signo) {
  return task_signal_send(od, signo);
}

static WARN_UNUSED err_t syscall_signal_dispatch(u64 address) {
  return task_signal_dispatch(address);
}

static WARN_UNUSED err_t syscall_sigaction(u64 signo, u64 enable) {
  return task_sigaction(signo, 0 != enable);
}

static WARN_UNUSED err_t syscall_dup2(int old_od, int new_od, int alloc_od) {
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  return task_od_dup2(alloc, old_od, new_od);
}

static WARN_UNUSED err_t syscall_dup(int od, int offset, u64 out_od,
                                     int alloc_od) {
  struct ubuf out;
  TRY(ubuf_user(out_od, sizeof(int), &out));
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  return task_od_dup(alloc, od, offset, out);
}

static WARN_UNUSED err_t syscall_kpoll(int od, u64 events_addr, size_t nevents,
                                       u64 nchanges_addr, u64 timeout_addr) {
  if (nevents > KPOLL_MAX_EVENTS) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct ubuf events;
  TRY(ubuf_user_array(events_addr, nevents, sizeof(struct kevent), &events));
  struct ubuf_optional nchanges;
  TRY(ubuf_user_optional(nchanges_addr, sizeof(size_t), &nchanges));
  struct ubuf_optional timeout_buf;
  u64 timeout;
  TRY(timeout_get(timeout_addr, false, &timeout_buf, &timeout));
  // Events are consumed before the write-back, so a fault there would lose
  // them.
  if (timeout_buf.present) {
    TRY(ubuf_check_writable(timeout_buf.buf));
  }
  err_t err = task_kpoll(od, events, nevents, nchanges, &timeout);
  // ERROR_RESTART: what is left of the timeout, for the call libc re-issues.
  TRY(timeout_put(timeout_buf, timeout));
  return err;
}

__attribute__((noreturn)) static void syscall_exit(u8 exit_code) {
  task_exit(exit_code);
}

static WARN_UNUSED err_t syscall_futex_wake(u64 word, u64 count,
                                            u64 out_woken) {
  struct ubuf out;
  TRY(ubuf_user(out_woken, sizeof(u64), &out));
  u64 woken = 0;
  TRY(task_futex_wake(word, count, &woken));
  return UBUF_PUT(out, woken);
}

static WARN_UNUSED err_t syscall_futex_wait(u64 word_addr, u32 expected,
                                            u64 timeout_addr) {
  struct ubuf word;
  TRY(ubuf_user(word_addr, sizeof(u32), &word));
  struct ubuf_optional timeout_buf;
  u64 timeout;
  TRY(timeout_get(timeout_addr, false, &timeout_buf, &timeout));
  // A wake is consumed before the write-back, so a fault there would lose it.
  if (timeout_buf.present) {
    TRY(ubuf_check_writable(timeout_buf.buf));
  }
  err_t err = task_futex_wait(word_addr, word, expected, &timeout);
  TRY(timeout_put(timeout_buf, timeout));
  return err;
}

static WARN_UNUSED err_t syscall_thread_create(u64 start_addr, int alloc_od,
                                               int handle_alloc_od,
                                               u64 out_od_addr,
                                               u64 out_tid_addr) {
  struct ubuf start_buf, out_od, out_tid;
  TRY(ubuf_user(start_addr, sizeof(struct thread_start), &start_buf));
  TRY(ubuf_user(out_od_addr, sizeof(int), &out_od));
  TRY(ubuf_user(out_tid_addr, sizeof(u64), &out_tid));
  struct thread_start start;
  TRY(UBUF_GET(start_buf, start));
  return task_thread_create(&start, alloc_od, handle_alloc_od, out_od, out_tid);
}

static WARN_UNUSED err_t syscall_thread_self(int alloc_od, u64 out_od_addr,
                                             u64 out_tid_addr) {
  struct ubuf out_od, out_tid;
  TRY(ubuf_user(out_od_addr, sizeof(int), &out_od));
  TRY(ubuf_user(out_tid_addr, sizeof(u64), &out_tid));
  return task_thread_self(alloc_od, out_od, out_tid);
}

static WARN_UNUSED err_t syscall_waitod(int od, u64 error_code, u64 pid,
                                        int flags) {
  struct ubuf_optional code_out, pid_out;
  TRY(ubuf_user_optional(error_code, sizeof(u8), &code_out));
  TRY(ubuf_user_optional(pid, sizeof(pid_t), &pid_out));
  return task_waitod(od, code_out, pid_out, 0 != (flags & WAITOD_NOHANG));
}

static WARN_UNUSED err_t syscall_sleep(u64 duration_addr) {
  struct ubuf buf;
  TRY(ubuf_user(duration_addr, sizeof(struct timespec), &buf));
  struct timespec ts;
  TRY(UBUF_GET(buf, ts));
  u64 ns;
  TRY(timeout_from_timespec(ts, false, &ns));
  ts = timespec_from_timeout(task_sleep(ns));
  return UBUF_PUT(buf, ts);
}

static WARN_UNUSED err_t syscall_channel(u64 out_reader, u64 out_writer,
                                         int alloc_od) {
  struct ubuf reader, writer;
  TRY(ubuf_user(out_reader, sizeof(int), &reader));
  TRY(ubuf_user(out_writer, sizeof(int), &writer));
  return task_channel(alloc_od, reader, writer);
}

static WARN_UNUSED err_t syscall_ipc_send(int od, u64 buffer_addr, u64 length,
                                          u64 ods_addr, u64 od_count,
                                          u64 out_addr, u64 timeout_addr) {
  // Before the array is built, which a huge count would overflow.
  if (od_count > IPC_MAX_ODS) {
    return ERROR_IPC_MESSAGE_TOO_LARGE;
  }
  struct ubuf buffer, ods, out;
  TRY(ubuf_user(buffer_addr, length, &buffer));
  TRY(ubuf_user_array(ods_addr, od_count, sizeof(int), &ods));
  TRY(ubuf_user(out_addr, sizeof(u64), &out));
  struct ubuf_optional timeout_buf;
  u64 timeout;
  TRY(timeout_get(timeout_addr, true, &timeout_buf, &timeout));
  err_t err = task_ipc_send(od, buffer, ods, od_count, out, &timeout);
  TRY(timeout_put(timeout_buf, timeout));
  return err;
}

static WARN_UNUSED err_t syscall_ipc_call(int od, u64 buffer_addr, u64 length,
                                          u64 ods_addr, u64 od_count,
                                          u64 out_reply_addr, u64 timeout_addr,
                                          int alloc_od) {
  if (od_count >= IPC_MAX_ODS) {
    return ERROR_IPC_MESSAGE_TOO_LARGE;
  }
  struct ubuf buffer, ods, out_reply;
  TRY(ubuf_user(buffer_addr, length, &buffer));
  TRY(ubuf_user_array(ods_addr, od_count, sizeof(int), &ods));
  TRY(ubuf_user(out_reply_addr, sizeof(int), &out_reply));
  TRY(ubuf_check_writable(out_reply));
  struct ubuf_optional timeout_buf;
  u64 timeout;
  TRY(timeout_get(timeout_addr, true, &timeout_buf, &timeout));
  // Written back after the message is sent, which a failure cannot undo.
  if (timeout_buf.present) {
    TRY(ubuf_check_writable(timeout_buf.buf));
  }
  err_t err =
      task_ipc_call(od, buffer, ods, od_count, out_reply, &timeout, alloc_od);
  TRY(timeout_put(timeout_buf, timeout));
  return err;
}

static WARN_UNUSED err_t syscall_ipc_recv(int od, u64 buffer_addr, u64 length,
                                          u64 out_len_addr, u64 ods_addr,
                                          u64 od_capacity,
                                          u64 out_od_count_addr,
                                          u64 timeout_addr, int alloc_od) {
  // A capacity past what any message can carry is not an error.
  if (od_capacity > IPC_MAX_ODS) {
    od_capacity = IPC_MAX_ODS;
  }
  // `length` is the caller's whole buffer, and a message is usually a small
  // fraction of it, so only what a message fills is ever backed.
  struct ubuf buffer, out_len, ods, out_od_count;
  TRY(ubuf_user(buffer_addr, length, &buffer));
  TRY(ubuf_user(out_len_addr, sizeof(u64), &out_len));
  TRY(ubuf_user_array(ods_addr, od_capacity, sizeof(int), &ods));
  TRY(ubuf_user(out_od_count_addr, sizeof(u64), &out_od_count));
  struct ubuf_optional timeout_buf;
  u64 timeout;
  TRY(timeout_get(timeout_addr, true, &timeout_buf, &timeout));
  // Written back after the ods are installed, where a failure would leak them.
  if (timeout_buf.present) {
    TRY(ubuf_check_writable(timeout_buf.buf));
  }
  err_t err = task_ipc_recv(od, buffer, out_len, ods, od_capacity, out_od_count,
                            &timeout, alloc_od);
  TRY(timeout_put(timeout_buf, timeout));
  return err;
}

static WARN_UNUSED err_t syscall_irq_ack(int od) {
  return task_irq_ack(od);
}

static WARN_UNUSED err_t syscall_ipc_control(int od, int cmd, u64 arg) {
  if (IPC_CONTROL_GETFL == cmd) {
    struct ubuf out;
    TRY(ubuf_user(arg, sizeof(int), &out));
    return task_ipc_getfl(od, out);
  }
  if (IPC_CONTROL_SET_TIMEOUT == cmd) {
    struct ubuf_optional buf;
    u64 timeout;
    TRY(timeout_get(arg, false, &buf, &timeout));
    return task_ipc_set_timeout(od, timeout);
  }
  return task_ipc_control(od, cmd, (int)arg);
}

static WARN_UNUSED err_t syscall_io_port_read(int od, u64 out_value) {
  struct ubuf out;
  TRY(ubuf_user(out_value, sizeof(u64), &out));
  return task_io_port_read(od, out);
}

static WARN_UNUSED err_t syscall_framebuffer_get_info(int od, u64 out_width,
                                                      u64 out_height,
                                                      u64 out_bpp,
                                                      u64 out_pitch) {
  struct ubuf width, height, bpp, pitch;
  TRY(ubuf_user(out_width, sizeof(u32), &width));
  TRY(ubuf_user(out_height, sizeof(u32), &height));
  TRY(ubuf_user(out_bpp, sizeof(u8), &bpp));
  TRY(ubuf_user(out_pitch, sizeof(u32), &pitch));
  return task_framebuffer_get_info(od, width, height, bpp, pitch);
}

static WARN_UNUSED err_t syscall_io_port_write(int od, u64 value) {
  return task_io_port_write(od, value);
}

static WARN_UNUSED err_t syscall_io_port_read_at(int od, u16 off, u8 width,
                                                 u64 out_value) {
  struct ubuf out;
  TRY(ubuf_user(out_value, sizeof(u64), &out));
  return task_io_port_read_at(od, off, width, out);
}

static WARN_UNUSED err_t syscall_io_port_write_at(int od, u16 off, u8 width,
                                                  u64 value) {
  return task_io_port_write_at(od, off, width, value);
}

static WARN_UNUSED err_t syscall_close_all_except(u64 keep_addr, u64 count) {
  struct ubuf keep;
  TRY(ubuf_user_array(keep_addr, count, sizeof(int), &keep));
  return task_od_close_all_except(keep, count);
}

static WARN_UNUSED err_t syscall_munmap_all_except(u64 keep_addr, u64 count) {
  if (count > MUNMAP_KEEP_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct ubuf keep;
  TRY(ubuf_user_array(keep_addr, count, sizeof(void *), &keep));
  return task_munmap_all_except(keep, count);
}

static WARN_UNUSED err_t syscall_process_set_name(u64 name_addr, u64 length,
                                                  int alloc_od) {
  if (0 == length || length > PROCESS_NAME_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct ubuf name_buf;
  TRY(ubuf_user(name_addr, length, &name_buf));
  char name[PROCESS_NAME_MAX];
  TRY(copyin(name, name_buf, length));
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  return task_set_name(sv_init(name, length), alloc);
}

static WARN_UNUSED err_t syscall_process_self(int alloc_od, u64 out_od) {
  struct ubuf out;
  TRY(ubuf_user(out_od, sizeof(int), &out));
  return usage_process_self(alloc_od, out);
}

static WARN_UNUSED err_t syscall_process_mint(int od, u64 rights, u64 out_od,
                                              int alloc_od) {
  if (rights > U32_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct ubuf out;
  TRY(ubuf_user(out_od, sizeof(int), &out));
  return usage_process_mint(od, (u32)rights, alloc_od, out);
}

static WARN_UNUSED err_t syscall_process_from_pid(int od, u64 pid, u64 out_od,
                                                  int alloc_od) {
  struct ubuf out;
  TRY(ubuf_user(out_od, sizeof(int), &out));
  return usage_process_from_pid(od, (i64)pid, alloc_od, out);
}

static WARN_UNUSED err_t syscall_group_create(u64 out_od, int alloc_od) {
  struct ubuf out;
  TRY(ubuf_user(out_od, sizeof(int), &out));
  return group_create(alloc_od, out);
}

static WARN_UNUSED err_t syscall_group_self(u64 out_od, int alloc_od) {
  struct ubuf out;
  TRY(ubuf_user(out_od, sizeof(int), &out));
  return group_self(alloc_od, out);
}

static WARN_UNUSED err_t syscall_process_snapshot(int od, u64 buf_addr,
                                                  u64 capacity,
                                                  u64 out_total_addr,
                                                  int alloc_od) {
  if (capacity > USAGE_SNAPSHOT_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct ubuf buf, out_total;
  TRY(ubuf_user_array(buf_addr, capacity, sizeof(struct usage_process), &buf));
  TRY(ubuf_user(out_total_addr, sizeof(u64), &out_total));
  return usage_process_snapshot(od, buf, capacity, out_total, alloc_od);
}

static WARN_UNUSED err_t syscall_system_usage(int od, u64 out_addr) {
  struct ubuf out;
  TRY(ubuf_user(out_addr, sizeof(struct usage_system), &out));
  return usage_system(od, out);
}

static WARN_UNUSED err_t syscall_system_log(int od, u64 position, u64 buf_addr,
                                            u64 capacity, u64 out_addr) {
  struct ubuf buf, out;
  TRY(ubuf_user(buf_addr, capacity, &buf));
  TRY(ubuf_user(out_addr, sizeof(struct usage_log_span), &out));
  return usage_system_log(od, position, buf, out);
}

static WARN_UNUSED err_t syscall_process_pid(int od, u64 out_pid) {
  struct ubuf out;
  TRY(ubuf_user(out_pid, sizeof(u64), &out));
  return usage_process_pid(od, out);
}

static WARN_UNUSED err_t syscall_process_parent_pid(u64 out_pid) {
  struct ubuf out;
  TRY(ubuf_user(out_pid, sizeof(u64), &out));
  return usage_process_parent_pid(out);
}

static WARN_UNUSED err_t syscall_pci_list(int bus_od, u64 buf_addr,
                                          u64 capacity, u64 out_total_addr) {
  struct ubuf buf, out_total;
  TRY(ubuf_user_array(buf_addr, capacity, sizeof(struct pci_listing), &buf));
  TRY(ubuf_user(out_total_addr, sizeof(u64), &out_total));
  return pci_sys_list(bus_od, buf, capacity, out_total);
}

static WARN_UNUSED err_t syscall_pci_open(int bus_od, u64 bus, u64 slot,
                                          u64 func, u64 out_od, int alloc_od) {
  struct ubuf out;
  TRY(ubuf_user(out_od, sizeof(int), &out));
  return pci_sys_open(bus_od, bus, slot, func, out, alloc_od);
}

static WARN_UNUSED err_t syscall_pci_describe(int od, u64 out_addr) {
  struct ubuf out;
  TRY(ubuf_user(out_addr, sizeof(struct pci_description), &out));
  return pci_sys_describe(od, out);
}

static WARN_UNUSED err_t syscall_pci_config_read(int od, u64 offset, u64 width,
                                                 u64 out_addr) {
  struct ubuf out;
  TRY(ubuf_user(out_addr, sizeof(u32), &out));
  return pci_sys_config_read(od, offset, width, out);
}

static WARN_UNUSED err_t syscall_pci_open_bar(int od, u64 bar, u64 offset,
                                              u64 length, u64 flags, u64 out_od,
                                              int alloc_od) {
  struct ubuf out;
  TRY(ubuf_user(out_od, sizeof(int), &out));
  return pci_sys_open_bar(od, bar, offset, length, flags, out, alloc_od);
}

static WARN_UNUSED err_t syscall_pci_open_irq(int od, u64 out_od,
                                              int alloc_od) {
  struct ubuf out;
  TRY(ubuf_user(out_od, sizeof(int), &out));
  return pci_sys_open_irq(od, out, alloc_od);
}

static WARN_UNUSED err_t syscall_pci_open_msi(int od, u64 index, u64 out_od,
                                              u64 out_message, int alloc_od) {
  struct ubuf out, message;
  TRY(ubuf_user(out_od, sizeof(int), &out));
  TRY(ubuf_user(out_message, sizeof(struct pci_msi_message), &message));
  return pci_sys_open_msi(od, index, out, message, alloc_od);
}

static WARN_UNUSED err_t syscall_pci_dma_alloc(int od, u64 size, u64 addr_limit,
                                               u64 out_od_addr,
                                               u64 out_cpu_addr,
                                               u64 out_device_addr,
                                               int alloc_od) {
  struct ubuf out_od, out_cpu, out_device;
  TRY(ubuf_user(out_od_addr, sizeof(int), &out_od));
  TRY(ubuf_user(out_cpu_addr, sizeof(void *), &out_cpu));
  TRY(ubuf_user(out_device_addr, sizeof(u64), &out_device));
  return pci_sys_dma_alloc(od, size, addr_limit, out_od, out_cpu, out_device,
                           alloc_od);
}

static WARN_UNUSED err_t syscall_pci_dma_map(int od, int shm, u64 offset,
                                             u64 length, u64 addr_limit,
                                             u64 out_od_addr,
                                             u64 out_addresses_addr,
                                             u64 capacity, int alloc_od) {
  struct ubuf out_od, out_addresses;
  TRY(ubuf_user(out_od_addr, sizeof(int), &out_od));
  TRY(ubuf_user_array(out_addresses_addr, capacity, sizeof(u64),
                      &out_addresses));
  return pci_sys_dma_map(od, shm, offset, length, addr_limit, out_od,
                         out_addresses, capacity, alloc_od);
}

static WARN_UNUSED err_t syscall_dispatch(struct syscall_arguments *regs) {
  u64 syscall = regs->rdi;
  const u64 args[] = {regs->rsi, regs->rdx, regs->rbx, regs->r8,  regs->r9,
                      regs->r10, regs->r12, regs->r13, regs->r14, regs->r15};
  switch (syscall) {
  case SYS_CLOSE:
    return syscall_close(od_arg(args[0]));
  case SYS_MMAP:
    return syscall_mmap((void *)args[0], args[1], (int)args[2], (int)args[3],
                        od_arg(args[4]), (off_t)args[5], args[6],
                        od_arg(args[7]));
  case SYS_MUNMAP:
    return syscall_munmap((void *)args[0], args[1]);
  case SYS_RANDOMFILL:
    return syscall_randomfill(args[0], (u32)args[1]);
  case SYS_FORK:
    return syscall_fork(regs, args[0], args[1], od_arg(args[2]),
                        od_arg(args[3]));
  case SYS_DUP2:
    return syscall_dup2(od_arg(args[0]), od_arg(args[1]), od_arg(args[2]));
  case SYS_DUP:
    return syscall_dup(od_arg(args[0]), od_arg(args[1]), args[2],
                       od_arg(args[3]));
  case SYS_KPOLL:
    return syscall_kpoll(od_arg(args[0]), args[1], args[2], args[3], args[4]);
  case SYS_WAITOD:
    return syscall_waitod(od_arg(args[0]), args[1], args[2], (int)args[3]);
  case SYS_EXIT:
    syscall_exit((u8)args[0]);
  case SYS_SLEEP:
    return syscall_sleep(args[0]);
  case SYS_CHANNEL:
    return syscall_channel(args[0], args[1], od_arg(args[2]));
  case SYS_IPC_SEND:
    return syscall_ipc_send(od_arg(args[0]), args[1], args[2], args[3], args[4],
                            args[5], args[6]);
  case SYS_IPC_CALL:
    return syscall_ipc_call(od_arg(args[0]), args[1], args[2], args[3], args[4],
                            args[5], args[6], od_arg(args[7]));
  case SYS_IPC_RECV:
    return syscall_ipc_recv(od_arg(args[0]), args[1], args[2], args[3], args[4],
                            args[5], args[6], args[7], od_arg(args[8]));
  case SYS_IRQ_ACK:
    return syscall_irq_ack(od_arg(args[0]));
  case SYS_ALLOC_MINT:
    return syscall_alloc_mint(od_arg(args[0]), args[1], args[2], args[3]);
  case SYS_ALLOC_REDUCE:
    return syscall_alloc_reduce(od_arg(args[0]), args[1]);
  case SYS_ALLOC_QUERY:
    return syscall_alloc_query(od_arg(args[0]), args[1], args[2]);
  case SYS_SHM_CREATE:
    return syscall_shm_create(args[0], od_arg(args[2]), args[1]);
  case SYS_IO_PORT_READ:
    return syscall_io_port_read(od_arg(args[0]), args[1]);
  case SYS_IO_PORT_WRITE:
    return syscall_io_port_write(od_arg(args[0]), args[1]);
  case SYS_IO_PORT_READ_AT:
    return syscall_io_port_read_at(od_arg(args[0]), (u16)args[1], (u8)args[2],
                                   args[3]);
  case SYS_IO_PORT_WRITE_AT:
    return syscall_io_port_write_at(od_arg(args[0]), (u16)args[1], (u8)args[2],
                                    args[3]);
  case SYS_FRAMEBUFFER_GET_INFO:
    return syscall_framebuffer_get_info(od_arg(args[0]), args[1], args[2],
                                        args[3], args[4]);
  case SYS_CLOSE_ALL_EXCEPT:
    return syscall_close_all_except(args[0], args[1]);
  case SYS_MUNMAP_ALL_EXCEPT:
    return syscall_munmap_all_except(args[0], args[1]);
  case SYS_THREAD_CREATE:
    return syscall_thread_create(args[0], od_arg(args[1]), od_arg(args[2]),
                                 args[3], args[4]);
  case SYS_THREAD_EXIT:
    task_thread_exit((u8)args[0]);
  case SYS_THREAD_SELF:
    return syscall_thread_self(od_arg(args[0]), args[1], args[2]);
  case SYS_FUTEX_WAIT:
    return syscall_futex_wait(args[0], (u32)args[1], args[2]);
  case SYS_MPROTECT:
    return syscall_mprotect((void *)args[0], args[1], (int)args[2]);
  case SYS_FUTEX_WAKE:
    return syscall_futex_wake(args[0], args[1], args[2]);
  case SYS_SET_FSBASE:
    return task_set_fsbase(args[0]);
  case SYS_PROCESS_SET_NAME:
    return syscall_process_set_name(args[0], args[1], od_arg(args[2]));
  case SYS_UPTIME:
    return syscall_uptime(args[0]);
  case SYS_KPOLL_CREATE:
    return syscall_kpoll_create(args[0], od_arg(args[1]));
  case SYS_TSC_MHZ:
    return syscall_tsc_mhz(args[0]);
  case SYS_CORE_COUNT:
    return syscall_core_count(args[0]);
  case SYS_IPC_CONTROL:
    return syscall_ipc_control(od_arg(args[0]), (int)args[1], args[2]);
  case SYS_SIGNAL_SEND:
    return syscall_signal_send(od_arg(args[0]), args[1]);
  case SYS_SIGNAL_DISPATCH:
    return syscall_signal_dispatch(args[0]);
  case SYS_SIGACTION:
    return syscall_sigaction(args[0], args[1]);
  case SYS_PROCESS_SELF:
    return syscall_process_self(od_arg(args[0]), args[1]);
  case SYS_PROCESS_SNAPSHOT:
    return syscall_process_snapshot(od_arg(args[0]), args[1], args[2], args[3],
                                    od_arg(args[4]));
  case SYS_SYSTEM_USAGE:
    return syscall_system_usage(od_arg(args[0]), args[1]);
  case SYS_SYSTEM_LOG:
    return syscall_system_log(od_arg(args[0]), args[1], args[2], args[3],
                              args[4]);
  case SYS_PROCESS_PID:
    return syscall_process_pid(od_arg(args[0]), args[1]);
  case SYS_PROCESS_PARENT_PID:
    return syscall_process_parent_pid(args[0]);
  case SYS_PROCESS_MINT:
    return syscall_process_mint(od_arg(args[0]), args[1], args[2],
                                od_arg(args[3]));
  case SYS_PROCESS_FROM_PID:
    return syscall_process_from_pid(od_arg(args[0]), args[1], args[2],
                                    od_arg(args[3]));
  case SYS_GROUP_CREATE:
    return syscall_group_create(args[0], od_arg(args[1]));
  case SYS_GROUP_ATTACH:
    return group_attach(od_arg(args[0]), od_arg(args[1]));
  case SYS_GROUP_DETACH:
    return group_detach(od_arg(args[0]));
  case SYS_GROUP_SELF:
    return syscall_group_self(args[0], od_arg(args[1]));
  case SYS_PCI_LIST:
    return syscall_pci_list(od_arg(args[0]), args[1], args[2], args[3]);
  case SYS_PCI_OPEN:
    return syscall_pci_open(od_arg(args[0]), args[1], args[2], args[3], args[4],
                            od_arg(args[5]));
  case SYS_PCI_DESCRIBE:
    return syscall_pci_describe(od_arg(args[0]), args[1]);
  case SYS_PCI_CONFIG_READ:
    return syscall_pci_config_read(od_arg(args[0]), args[1], args[2], args[3]);
  case SYS_PCI_CONFIG_WRITE:
    return pci_sys_config_write(od_arg(args[0]), args[1], args[2], args[3]);
  case SYS_PCI_NARROW:
    return pci_sys_narrow(od_arg(args[0]), args[1]);
  case SYS_PCI_OPEN_BAR:
    return syscall_pci_open_bar(od_arg(args[0]), args[1], args[2], args[3],
                                args[4], args[5], od_arg(args[6]));
  case SYS_PCI_OPEN_IRQ:
    return syscall_pci_open_irq(od_arg(args[0]), args[1], od_arg(args[2]));
  case SYS_PCI_OPEN_MSI:
    return syscall_pci_open_msi(od_arg(args[0]), args[1], args[2], args[3],
                                od_arg(args[4]));
  case SYS_PCI_DMA_ALLOC:
    return syscall_pci_dma_alloc(od_arg(args[0]), args[1], args[2], args[3],
                                 args[4], args[5], od_arg(args[6]));
  case SYS_PCI_DMA_MAP:
    return syscall_pci_dma_map(od_arg(args[0]), od_arg(args[1]), args[2],
                               args[3], args[4], args[5], args[6], args[7],
                               od_arg(args[8]));
  case SYS_ADJTIME:
    return syscall_adjtime(od_arg(args[0]), args[1]);
  default:
    // regs->rdi is userland's, so an unknown number is a bad argument and
    // not an invariant this kernel gets to assert
    return ERROR_INVALID_ARGUMENT;
  }
}

// For once the syscall body has returned, so its locks are released and
// no half-finished kernel state is live. Signal delivery comes after it:
// a handler must never run on a task already asked to die.
static void syscall_body_done(void) {
  task_od_put_held();
  task_free_retired();
  alloc_reap();
  task_take_kill_request();
}

// Deferred from int_apic_clock(): a timer tick landed while this core
// was inside the syscall body.
static void syscall_take_resched(void) {
  if (apic_take_need_resched()) {
    task_legacy_switch();
  }
}

// Leaves through iretq, not sysret: sysret needs rcx and r11 for rip and
// rflags, and a handler entered from an interrupt owes both back.
__attribute__((noreturn)) static void syscall_signal_return(u64 frame) {
  struct cpu_status r;
  task_signal_return(&r, frame);
  syscall_body_done();
  task_take_signal_interrupt(&r);
  syscall_take_resched();
  interrupt_return_to_user(&r);
}

u64 syscall_handler(struct syscall_arguments *regs) {
  if (SYS_SIGRETURN == regs->rdi) {
    syscall_signal_return(regs->rsi);
  }
  u64 result = (u64)syscall_dispatch(regs);
  syscall_body_done();
  // Rewrites `regs`/`result` to enter this task's signal dispatch
  // instead of returning where the syscall came from.
  task_take_signal(regs, &result);
  syscall_take_resched();
  return result;
}

void syscall_init(void) {
  setup_syscall();
}
