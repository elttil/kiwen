// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
//! include/sys/fsproto.h's fs_request/fs_reply, encoded into a Vec rather than mirrored as
//! `#[repr(C)]` structs: both are ~32KB at full size, too large for this process's stack.

pub const FS_DATA_MAX: usize = 32704;
pub const FS_REQUEST_HEADER_SIZE: usize = 40;
pub const FS_REPLY_HEADER_SIZE: usize = 32;
// A receive buffer must fit a full read's reply; only the sender trims.
pub const FS_REPLY_MAX_SIZE: usize = FS_REPLY_HEADER_SIZE + FS_DATA_MAX;

pub const FS_OP_OPEN: i32 = 1;
pub const FS_OP_READ: i32 = 2;
pub const FS_OP_WRITE: i32 = 3;
pub const FS_OP_STAT: i32 = 6;
pub const FS_OP_CTL: i32 = 12;

/// As a READ or WRITE offset: at the connection's own position. The only offset a stream takes.
pub const FS_OFFSET_CURSOR: u64 = u64::MAX;

pub const ERROR_SUCCESS: i32 = 1;

/// `payload` is the path for FS_OP_OPEN, the data for FS_OP_WRITE and the request for FS_OP_CTL,
/// and empty otherwise.
pub fn build_request(
    request_id: u64,
    op: i32,
    handle: u64,
    arg: u64,
    offset: u64,
    payload: &[u8],
) -> Vec<u8> {
    let payload_len = payload.len().min(FS_DATA_MAX);
    let mut buf = Vec::with_capacity(FS_REQUEST_HEADER_SIZE + payload_len);
    buf.extend_from_slice(&request_id.to_ne_bytes());
    buf.extend_from_slice(&op.to_ne_bytes());
    buf.extend_from_slice(&[0u8; 4]); // padding, as in the C struct
    buf.extend_from_slice(&handle.to_ne_bytes());
    buf.extend_from_slice(&arg.to_ne_bytes());
    buf.extend_from_slice(&offset.to_ne_bytes());
    buf.extend_from_slice(&payload[..payload_len]);
    buf
}

pub struct ReplyHeader {
    pub request_id: u64,
    pub status: i32,
    pub handle: u64,
    pub length: u64,
}

/// The payload, if any, is `buf[FS_REPLY_HEADER_SIZE..][..length]`.
pub fn parse_reply_header(buf: &[u8]) -> Option<ReplyHeader> {
    if buf.len() < FS_REPLY_HEADER_SIZE {
        return None;
    }
    Some(ReplyHeader {
        request_id: u64::from_ne_bytes(buf[0..8].try_into().unwrap()),
        status: i32::from_ne_bytes(buf[8..12].try_into().unwrap()),
        handle: u64::from_ne_bytes(buf[16..24].try_into().unwrap()),
        length: u64::from_ne_bytes(buf[24..32].try_into().unwrap()),
    })
}
