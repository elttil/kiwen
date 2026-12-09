// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
//! `#[repr(C)]` mirrors of `include/sys/netproto.h`'s `struct net_addr` and `struct net_ctl`.

use std::mem::{offset_of, size_of};
use std::net::{Ipv4Addr, SocketAddrV4};

pub const NET_AF_INET: u16 = 2;

pub const NET_CTL_BIND: u32 = 0x4E45_5400 | 1;
pub const NET_CTL_LISTEN: u32 = 0x4E45_5400 | 2;
pub const NET_CTL_ACCEPT: u32 = 0x4E45_5400 | 4;

/// sockaddr_in's layout: `port` and `ip` in network byte order.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct NetAddr {
    pub family: u16,
    pub port: u16,
    pub ip: u32,
    pub zero: [u8; 8],
}

const _: () = assert!(size_of::<NetAddr>() == 16);
const _: () = assert!(offset_of!(NetAddr, port) == 2);
const _: () = assert!(offset_of!(NetAddr, ip) == 4);
const _: () = assert!(offset_of!(NetAddr, zero) == 8);

impl From<SocketAddrV4> for NetAddr {
    fn from(addr: SocketAddrV4) -> Self {
        NetAddr {
            family: NET_AF_INET,
            port: addr.port().to_be(),
            ip: u32::from_ne_bytes(addr.ip().octets()),
            zero: [0; 8],
        }
    }
}

impl NetAddr {
    pub const UNSPECIFIED: NetAddr = NetAddr { family: 0, port: 0, ip: 0, zero: [0; 8] };

    /// None unless the bytes are a whole NET_AF_INET address.
    pub fn from_bytes(bytes: &[u8]) -> Option<SocketAddrV4> {
        let bytes: [u8; size_of::<NetAddr>()] = bytes.get(..size_of::<NetAddr>())?.try_into().ok()?;
        // Every bit pattern is a valid NetAddr: it is integers only, with no padding.
        let addr: NetAddr = unsafe { std::mem::transmute(bytes) };
        if addr.family != NET_AF_INET {
            return None;
        }
        Some(SocketAddrV4::new(Ipv4Addr::from(addr.ip.to_ne_bytes()), u16::from_be(addr.port)))
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NetCtl {
    pub op: u32,
    pub arg: u32,
    pub level: u32,
    pub name: u32,
    pub addr: NetAddr,
}

const _: () = assert!(size_of::<NetCtl>() == 32);
const _: () = assert!(offset_of!(NetCtl, arg) == 4);
const _: () = assert!(offset_of!(NetCtl, level) == 8);
const _: () = assert!(offset_of!(NetCtl, name) == 12);
const _: () = assert!(offset_of!(NetCtl, addr) == 16);

impl NetCtl {
    pub fn new(op: u32, arg: u32, addr: NetAddr) -> Self {
        NetCtl { op, arg, level: 0, name: 0, addr }
    }

    pub fn to_bytes(self) -> [u8; size_of::<NetCtl>()] {
        // No padding, so every byte is a field's.
        unsafe { std::mem::transmute(self) }
    }
}
