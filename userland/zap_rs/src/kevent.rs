// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
//! `#[repr(C)]` mirror of `include/sys/kpoll.h`'s `struct kevent`.

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Kevent {
    pub od: i32,
    // `void *object` in C; an integer so Kevent, and Reactor with it, stays Send + Sync.
    pub object: u64,
    pub flags: u8,
    pub mode: u8, // `mod` in C, a Rust keyword
    pub object_type: u8,
    pub identifier: u64,
}

const _: () = assert!(std::mem::size_of::<Kevent>() == 32);
const _: () = assert!(std::mem::offset_of!(Kevent, identifier) == 24);

impl Kevent {
    pub fn zeroed() -> Kevent {
        Kevent { od: 0, object: 0, flags: 0, mode: 0, object_type: 0, identifier: 0 }
    }
}

pub const KEVENT_CAN_READ: u8 = 1 << 0;
pub const KEVENT_CAN_WRITE: u8 = 1 << 1;
pub const KEVENT_EDGE_TRIGGERED: u8 = 1 << 2;

pub const KEVENT_NOP_OD: u8 = 0;
pub const KEVENT_ADD_OD: u8 = 1;
pub const KEVENT_MOD_OD: u8 = 2;
pub const KEVENT_DEL_OD: u8 = 3;
pub const KEVENT_KERNEL_RETURN: u8 = 4;
// ADD_OD, but the kernel removes the listener after its first delivery.
pub const KEVENT_ADD_ONESHOT_OD: u8 = 5;
// Written into `mode` for a failed ADD; a successful one is left as KEVENT_KERNEL_RETURN.
pub const KEVENT_KERNEL_RETURN_OOM: u8 = 6;
pub const KEVENT_KERNEL_RETURN_INVALID_OD: u8 = 7;
