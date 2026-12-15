// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
//! Syscalls std does not wrap. rdi = syscall number, args in rsi/rdx/rbx/r8/r9/r10, return in rax.

use std::arch::asm;

use crate::kevent::Kevent;

const SYS_CLOSE: u64 = 1;
const SYS_CHANNEL: u64 = 27;
const SYS_SLEEP: u64 = 92;
const SYS_KPOLL: u64 = 94;
const SYS_IPC_SEND: u64 = 95;
const SYS_IPC_RECV: u64 = 96;

/// include/sys/time.h's struct timespec.
#[repr(C)]
struct Timespec {
    tv_sec: i64,
    tv_nsec: i64,
}

impl Timespec {
    fn from_ms(ms: u64) -> Self {
        Timespec { tv_sec: (ms / 1000) as i64, tv_nsec: ((ms % 1000) * 1_000_000) as i64 }
    }
}

/// As tv_sec: the object's own configured timeout, which set_nonblocking() changes.
const TIMEOUT_DEFAULT_SEC: i64 = -1;

/// Interrupted for a signal handler; the timeout cell holds the remainder, so re-issue verbatim.
/// err_t values are positional in include/error.h's enum: an entry added before one shifts it.
const ERROR_RESTART: i32 = 42;
const ERROR_NO_ALLOCATOR: i32 = 43;
const SYS_KPOLL_CREATE: u64 = 47;
const SYS_IPC_CONTROL: u64 = 51;

/// Nothing to receive yet on a non-blocking od; not a failure.
pub const ERROR_READ_WOULD_BLOCK: i32 = 20;

const IPC_CONTROL_SETFL: u64 = 1;
const O_NONBLOCK: u64 = 1 << 0;
const ERROR_SUCCESS: i32 = 1;


#[inline]
unsafe fn syscall5(num: u64, a0: u64, a1: u64, a2: u64, a3: u64, a4: u64) -> u64 {
    let ret: u64;
    // LLVM reserves rbx, so it cannot be an asm operand.
    unsafe {
        asm!(
            "push rbx",
            "mov rbx, {a2}",
            "syscall",
            "pop rbx",
            a2 = in(reg) a2,
            in("rdi") num,
            in("rsi") a0,
            in("rdx") a1,
            in("r8") a3,
            in("r9") a4,
            lateout("rax") ret,
            out("rcx") _,
            out("r11") _,
        );
    }
    ret
}

#[inline]
unsafe fn syscall8(
    num: u64,
    a0: u64,
    a1: u64,
    a2: u64,
    a3: u64,
    a4: u64,
    a5: u64,
    a6: u64,
    a7: u64,
) -> u64 {
    let ret: u64;
    unsafe {
        asm!(
            "push rbx",
            "mov rbx, {a2}",
            "syscall",
            "pop rbx",
            a2 = in(reg) a2,
            in("rdi") num,
            in("rsi") a0,
            in("rdx") a1,
            in("r8") a3,
            in("r9") a4,
            in("r10") a5,
            in("r12") a6,
            in("r13") a7,
            lateout("rax") ret,
            out("rcx") _,
            out("r11") _,
        );
    }
    ret
}

#[inline]
unsafe fn syscall9(
    num: u64,
    a0: u64,
    a1: u64,
    a2: u64,
    a3: u64,
    a4: u64,
    a5: u64,
    a6: u64,
    a7: u64,
    a8: u64,
) -> u64 {
    let ret: u64;
    unsafe {
        asm!(
            "push rbx",
            "mov rbx, {a2}",
            "syscall",
            "pop rbx",
            a2 = in(reg) a2,
            in("rdi") num,
            in("rsi") a0,
            in("rdx") a1,
            in("r8") a3,
            in("r9") a4,
            in("r10") a5,
            in("r12") a6,
            in("r13") a7,
            in("r14") a8,
            lateout("rax") ret,
            out("rcx") _,
            out("r11") _,
        );
    }
    ret
}

/// Looked up per call, not cached: a cached od goes stale once anything rebinds "/mem/self".
fn default_allocator() -> std::io::Result<u64> {
    std::os::salsola::mount_table()
        .default_allocator()
        .ok_or_else(|| std::io::Error::from_raw_os_error(ERROR_NO_ALLOCATOR))
}

pub fn kpoll_create() -> std::io::Result<i32> {
    let mut out_od: i32 = 0;
    let allocator = default_allocator()?;
    let status = unsafe {
        syscall5(
            SYS_KPOLL_CREATE,
            &mut out_od as *mut i32 as u64,
            allocator,
            0,
            0,
            0,
        ) as i32
    };
    if status != ERROR_SUCCESS {
        return Err(std::io::Error::from_raw_os_error(status));
    }
    Ok(out_od)
}

/// `events` is in/out: ADD_FD/MOD_FD/DEL_FD slots are registrations on the way in, and the
/// returned count of leading slots come back as completions.
pub fn kpoll(od: i32, events: &mut [Kevent], timeout_ms: i32) -> std::io::Result<usize> {
    let mut nchanges: u64 = 0;
    let mut timeout = Timespec::from_ms(timeout_ms.max(0) as u64);
    // A null timeout is forever.
    let timeout_addr = if timeout_ms < 0 { 0 } else { &mut timeout as *mut Timespec as u64 };
    let status = unsafe {
        syscall5(
            SYS_KPOLL,
            od as u64,
            events.as_mut_ptr() as u64,
            events.len() as u64,
            &mut nchanges as *mut u64 as u64,
            timeout_addr,
        ) as i32
    };
    // A handler ran mid-wait: no events, as when the wait times out.
    if status == ERROR_RESTART {
        return Ok(0);
    }
    if status != ERROR_SUCCESS {
        return Err(std::io::Error::from_raw_os_error(status));
    }
    Ok(nchanges as usize)
}

/// Required for every od the reactor drives: a blocking recv stalls the whole executor.
pub fn set_nonblocking(od: i32) -> std::io::Result<()> {
    let status = unsafe {
        syscall5(SYS_IPC_CONTROL, od as u64, IPC_CONTROL_SETFL, O_NONBLOCK, 0, 0) as i32
    };
    if status != ERROR_SUCCESS {
        return Err(std::io::Error::from_raw_os_error(status));
    }
    Ok(())
}

pub fn close(od: i32) -> std::io::Result<()> {
    let status = unsafe { syscall5(SYS_CLOSE, od as u64, 0, 0, 0, 0) as i32 };
    if status != ERROR_SUCCESS {
        return Err(std::io::Error::from_raw_os_error(status));
    }
    Ok(())
}

/// Returns (reader, writer).
pub fn channel() -> std::io::Result<(i32, i32)> {
    let mut reader: i32 = 0;
    let mut writer: i32 = 0;
    let allocator = default_allocator()?;
    let status = unsafe {
        syscall5(
            SYS_CHANNEL,
            &mut reader as *mut i32 as u64,
            &mut writer as *mut i32 as u64,
            allocator,
            0,
            0,
        ) as i32
    };
    if status != ERROR_SUCCESS {
        return Err(std::io::Error::from_raw_os_error(status));
    }
    Ok((reader, writer))
}

pub fn ipc_send(od: i32, buf: &[u8], to_send: &[i32]) -> std::io::Result<usize> {
    let mut sent: u64 = 0;
    let to_send_count: u64 = to_send.len() as u64;
    let mut timeout = Timespec { tv_sec: TIMEOUT_DEFAULT_SEC, tv_nsec: 0 };
    let status = loop {
        let status = unsafe {
            syscall8(
                SYS_IPC_SEND,
                od as u64,
                buf.as_ptr() as u64,
                buf.len() as u64,
                to_send.as_ptr() as u64,
                to_send_count,
                &mut sent as *mut u64 as u64,
                &mut timeout as *mut Timespec as u64,
                0,
            ) as i32
        };
        if status != ERROR_RESTART {
            break status;
        }
    };
    if status != ERROR_SUCCESS {
        return Err(std::io::Error::from_raw_os_error(status));
    }
    Ok(sent as usize)
}

pub fn ipc_recv(od: i32, buf: &mut [u8]) -> std::io::Result<(usize, Option<i32>)> {
    let mut received: u64 = 0;
    let mut recv_od: i32 = 0;
    let mut recv_count: u64 = 0;
    let mut timeout = Timespec { tv_sec: TIMEOUT_DEFAULT_SEC, tv_nsec: 0 };
    // Pays for the od table to hold the attached od.
    let allocator = default_allocator()?;
    let status = loop {
        let status = unsafe {
            syscall9(
                SYS_IPC_RECV,
                od as u64,
                buf.as_mut_ptr() as u64,
                buf.len() as u64,
                &mut received as *mut u64 as u64,
                &mut recv_od as *mut i32 as u64,
                1,
                &mut recv_count as *mut u64 as u64,
                &mut timeout as *mut Timespec as u64,
                allocator,
            ) as i32
        };
        if status != ERROR_RESTART {
            break status;
        }
    };
    if status != ERROR_SUCCESS {
        return Err(std::io::Error::from_raw_os_error(status));
    }
    let attached = if recv_count == 0 { None } else { Some(recv_od) };
    Ok((received as usize, attached))
}

/// Blocks the executor thread, and with it every task.
pub fn msleep(ms: u64) {
    let mut remaining = Timespec::from_ms(ms);
    while remaining.tv_sec != 0 || remaining.tv_nsec != 0 {
        let status = unsafe {
            syscall5(SYS_SLEEP, &mut remaining as *mut Timespec as u64, 0, 0, 0, 0) as i32
        };
        if status != ERROR_SUCCESS {
            return;
        }
    }
}
