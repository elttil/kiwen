// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
//! Async open/read/write/stat: each request carries a fresh reply channel's writer, and the
//! reactor watches the reader.

use std::future::Future;
use std::io;
use std::pin::Pin;
use std::sync::atomic::{AtomicU64, Ordering};
use std::task::{Context, Poll, Waker};

use crate::fsproto::{self, ERROR_SUCCESS, FS_OP_CTL, FS_OP_OPEN, FS_OP_READ, FS_OP_STAT, FS_OP_WRITE};
use crate::reactor::Reactor;
use crate::syscall;

static NEXT_REQUEST_ID: AtomicU64 = AtomicU64::new(1);

fn next_request_id() -> u64 {
    NEXT_REQUEST_ID.fetch_add(1, Ordering::Relaxed)
}

enum State {
    NotSubmitted,
    Waiting { reply_reader: i32, request_id: u64, reg: u64 },
    Finished,
}

/// `offered` travels after the reply channel and stays the caller's to close.
fn submit(target: i32, wire: &[u8], offered: Option<i32>, waker: Waker) -> io::Result<(i32, u64)> {
    let (reply_reader, reply_writer) = syscall::channel()?;
    let send_result = match offered {
        Some(od) => syscall::ipc_send(target, wire, &[reply_writer, od]),
        None => syscall::ipc_send(target, wire, &[reply_writer]),
    };
    let _ = syscall::close(reply_writer); // server owns its copy now
    if let Err(e) = send_result {
        let _ = syscall::close(reply_reader);
        return Err(e);
    }
    // A spurious poll re-checks the reply channel, and that recv must not block.
    if let Err(e) = syscall::set_nonblocking(reply_reader) {
        let _ = syscall::close(reply_reader);
        return Err(e);
    }
    let reg = match Reactor::current().register_readable(reply_reader, waker) {
        Ok(reg) => reg,
        Err(e) => {
            let _ = syscall::close(reply_reader);
            return Err(e);
        }
    };
    Ok((reply_reader, reg))
}

/// On `Pending` reply_reader stays open and the caller must re-register; `Done` closed it.
enum Recv {
    Pending,
    Done(io::Result<(fsproto::ReplyHeader, Vec<u8>, Option<i32>)>),
}

fn recv_and_check(reply_reader: i32, request_id: u64) -> Recv {
    let mut buf = vec![0u8; fsproto::FS_REPLY_MAX_SIZE];
    let result = syscall::ipc_recv(reply_reader, &mut buf);
    if let Err(ref e) = result {
        if e.raw_os_error() == Some(syscall::ERROR_READ_WOULD_BLOCK) {
            return Recv::Pending;
        }
    }
    let _ = syscall::close(reply_reader);
    let (received, attached) = match result {
        Ok(received) => received,
        Err(e) => return Recv::Done(Err(e)),
    };
    match check_reply(&buf[..received], request_id) {
        Ok(header) => Recv::Done(Ok((header, buf, attached))),
        Err(e) => {
            if let Some(od) = attached {
                let _ = syscall::close(od);
            }
            Recv::Done(Err(e))
        }
    }
}

fn check_reply(reply: &[u8], request_id: u64) -> io::Result<fsproto::ReplyHeader> {
    let Some(header) = fsproto::parse_reply_header(reply) else {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            format!("{}-byte reply is shorter than its header", reply.len()),
        ));
    };
    if header.request_id != request_id {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            format!("reply to request {} while waiting on {request_id}", header.request_id),
        ));
    }
    if header.status != ERROR_SUCCESS {
        return Err(io::Error::from_raw_os_error(header.status));
    }
    Ok(header)
}

pub struct AsyncOpen {
    target: i32,
    path: Vec<u8>,
    flags: i32,
    state: State,
    /// Our end of the connection offered with the open, until it resolves.
    kept_writer: Option<i32>,
}

impl Drop for AsyncOpen {
    fn drop(&mut self) {
        if let Some(od) = self.kept_writer.take() {
            let _ = syscall::close(od);
        }
    }
}

impl AsyncOpen {
    /// Resolves `path` through the mount table now; NotFound if nothing matches.
    pub fn new(path: &str, flags: i32) -> io::Result<Self> {
        let (target, remainder) = std::os::salsola::mount_table()
            .resolve(path)
            .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, format!("no mount for {path}")))?;

        // Servers read the path as a NUL-terminated C string.
        let mut path_with_nul = remainder.as_bytes().to_vec();
        path_with_nul.push(0);
        Ok(AsyncOpen { target, path: path_with_nul, flags, state: State::NotSubmitted, kept_writer: None })
    }
}

/// Closes its od on drop.
pub struct File {
    od: i32,
}

impl File {
    pub fn read<'a>(&self, buf: &'a mut [u8], offset: u64) -> AsyncRead<'a> {
        AsyncRead::new(self.od, buf, offset)
    }

    pub fn write<'a>(&self, buf: &'a [u8], offset: u64) -> AsyncWrite<'a> {
        AsyncWrite::new(self.od, buf, offset)
    }

    pub fn stat(&self) -> AsyncStat {
        AsyncStat::new(self.od)
    }

    /// The caller owns the od from here and must close it.
    pub fn into_raw_fd(self) -> i32 {
        let od = self.od;
        std::mem::forget(self);
        od
    }
}

impl Drop for File {
    fn drop(&mut self) {
        let _ = syscall::close(self.od);
    }
}

impl Future for AsyncOpen {
    type Output = io::Result<File>;

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<File>> {
        match &mut self.state {
            State::NotSubmitted => {
                let request_id = next_request_id();
                let wire =
                    fsproto::build_request(request_id, FS_OP_OPEN, 0, self.flags as u64, 0, &self.path);
                // The connection is ours, on our allocator; the server serves its reader end.
                let (conn_reader, conn_writer) = match syscall::channel() {
                    Ok(pair) => pair,
                    Err(e) => {
                        self.state = State::Finished;
                        return Poll::Ready(Err(e));
                    }
                };
                let submitted = submit(self.target, &wire, Some(conn_reader), cx.waker().clone());
                let _ = syscall::close(conn_reader);
                match submitted {
                    Ok((reply_reader, reg)) => {
                        self.kept_writer = Some(conn_writer);
                        self.state = State::Waiting { reply_reader, request_id, reg };
                        Poll::Pending
                    }
                    Err(e) => {
                        let _ = syscall::close(conn_writer);
                        self.state = State::Finished;
                        Poll::Ready(Err(e))
                    }
                }
            }
            State::Waiting { reply_reader, request_id, reg } => {
                let (reply_reader, request_id, reg) = (*reply_reader, *request_id, *reg);
                let recv = recv_and_check(reply_reader, request_id);
                let Recv::Done(recv) = recv else {
                    // Spurious poll: re-arm and stay Waiting.
                    Reactor::current().forget(reg);
                    match Reactor::current().register_readable(reply_reader, cx.waker().clone()) {
                        Ok(reg) => {
                            self.state = State::Waiting { reply_reader, request_id, reg };
                            return Poll::Pending;
                        }
                        Err(e) => {
                            self.state = State::Finished;
                            let _ = syscall::close(reply_reader);
                            return Poll::Ready(Err(e));
                        }
                    }
                };
                Reactor::current().forget(reg);
                self.state = State::Finished;
                // No od in a successful reply: the server took the connection we offered.
                let kept = self.kept_writer.take();
                match (recv, kept) {
                    (Ok((_header, _buf, Some(od))), kept) => {
                        if let Some(w) = kept {
                            let _ = syscall::close(w);
                        }
                        Poll::Ready(Ok(File { od }))
                    }
                    (Ok((_, _, None)), Some(od)) => Poll::Ready(Ok(File { od })),
                    (Ok((_, _, None)), None) => {
                        Poll::Ready(Err(io::Error::new(io::ErrorKind::InvalidData, "open reply carried no od")))
                    }
                    (Err(e), kept) => {
                        if let Some(w) = kept {
                            let _ = syscall::close(w);
                        }
                        Poll::Ready(Err(e))
                    }
                }
            }
            State::Finished => panic!("AsyncOpen polled after completion"),
        }
    }
}

/// include/sys/stat.h's `struct stat`; from_bytes() offsets follow its compiled x86-64 layout,
/// padding included.
#[derive(Debug, Clone, Copy)]
pub struct Metadata {
    pub dev: u16,
    pub rdev: u16,
    pub ino: u32,
    pub mode: u32,
    pub nlink: u16,
    pub uid: u32,
    pub gid: u32,
    pub size: i64,
    pub atime: i64,
    pub mtime: i64,
    pub ctime: i64,
    pub blksize: i64,
    pub blocks: i64,
}

const S_IFMT: u32 = 0o170000;
const S_IFDIR: u32 = 0o040000;
const S_IFREG: u32 = 0o100000;

impl Metadata {
    /// `sizeof(struct stat)`.
    pub const WIRE_SIZE: usize = 72;

    fn from_bytes(buf: &[u8]) -> Self {
        // Callers pass at least WIRE_SIZE bytes.
        Metadata {
            dev: u16::from_ne_bytes(buf[0..2].try_into().unwrap()),
            rdev: u16::from_ne_bytes(buf[2..4].try_into().unwrap()),
            ino: u32::from_ne_bytes(buf[4..8].try_into().unwrap()),
            mode: u32::from_ne_bytes(buf[8..12].try_into().unwrap()),
            nlink: u16::from_ne_bytes(buf[12..14].try_into().unwrap()),
            uid: u32::from_ne_bytes(buf[16..20].try_into().unwrap()),
            gid: u32::from_ne_bytes(buf[20..24].try_into().unwrap()),
            size: i64::from_ne_bytes(buf[24..32].try_into().unwrap()),
            atime: i64::from_ne_bytes(buf[32..40].try_into().unwrap()),
            mtime: i64::from_ne_bytes(buf[40..48].try_into().unwrap()),
            ctime: i64::from_ne_bytes(buf[48..56].try_into().unwrap()),
            blksize: i64::from_ne_bytes(buf[56..64].try_into().unwrap()),
            blocks: i64::from_ne_bytes(buf[64..72].try_into().unwrap()),
        }
    }

    /// Size in bytes.
    pub fn len(&self) -> u64 {
        self.size as u64
    }

    pub fn is_file(&self) -> bool {
        (self.mode & S_IFMT) == S_IFREG
    }

    pub fn is_dir(&self) -> bool {
        (self.mode & S_IFMT) == S_IFDIR
    }
}

pub struct AsyncStat {
    od: i32,
    state: State,
}

impl AsyncStat {
    pub fn new(od: i32) -> Self {
        AsyncStat { od, state: State::NotSubmitted }
    }
}

impl Future for AsyncStat {
    type Output = io::Result<Metadata>;

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<Metadata>> {
        match &mut self.state {
            State::NotSubmitted => {
                let request_id = next_request_id();
                let wire = fsproto::build_request(request_id, FS_OP_STAT, 0, 0, 0, &[]);
                match submit(self.od, &wire, None, cx.waker().clone()) {
                    Ok((reply_reader, reg)) => {
                        self.state = State::Waiting { reply_reader, request_id, reg };
                        Poll::Pending
                    }
                    Err(e) => {
                        self.state = State::Finished;
                        Poll::Ready(Err(e))
                    }
                }
            }
            State::Waiting { reply_reader, request_id, reg } => {
                let (reply_reader, request_id, reg) = (*reply_reader, *request_id, *reg);
                let recv = recv_and_check(reply_reader, request_id);
                let Recv::Done(recv) = recv else {
                    // Spurious poll: re-arm and stay Waiting.
                    Reactor::current().forget(reg);
                    match Reactor::current().register_readable(reply_reader, cx.waker().clone()) {
                        Ok(reg) => {
                            self.state = State::Waiting { reply_reader, request_id, reg };
                            return Poll::Pending;
                        }
                        Err(e) => {
                            self.state = State::Finished;
                            let _ = syscall::close(reply_reader);
                            return Poll::Ready(Err(e));
                        }
                    }
                };
                Reactor::current().forget(reg);
                self.state = State::Finished;
                match recv {
                    Ok((header, reply_buf, _)) => {
                        let start = fsproto::FS_REPLY_HEADER_SIZE;
                        let n = (header.length as usize).min(Metadata::WIRE_SIZE);
                        let mut padded = [0u8; Metadata::WIRE_SIZE];
                        padded[..n].copy_from_slice(&reply_buf[start..start + n]);
                        Poll::Ready(Ok(Metadata::from_bytes(&padded)))
                    }
                    Err(e) => Poll::Ready(Err(e)),
                }
            }
            State::Finished => panic!("AsyncStat polled after completion"),
        }
    }
}

/// pread: explicit offset, no stream position. Resolves to the bytes read, 0 at EOF.
pub struct AsyncRead<'a> {
    od: i32,
    buf: &'a mut [u8],
    offset: u64,
    state: State,
}

impl<'a> AsyncRead<'a> {
    pub fn new(od: i32, buf: &'a mut [u8], offset: u64) -> Self {
        AsyncRead { od, buf, offset, state: State::NotSubmitted }
    }
}

impl<'a> Future for AsyncRead<'a> {
    type Output = io::Result<usize>;

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<usize>> {
        match &mut self.state {
            State::NotSubmitted => {
                let request_id = next_request_id();
                let count = self.buf.len();
                let wire = fsproto::build_request(request_id, FS_OP_READ, 0, count as u64, self.offset, &[]);
                match submit(self.od, &wire, None, cx.waker().clone()) {
                    Ok((reply_reader, reg)) => {
                        self.state = State::Waiting { reply_reader, request_id, reg };
                        Poll::Pending
                    }
                    Err(e) => {
                        self.state = State::Finished;
                        Poll::Ready(Err(e))
                    }
                }
            }
            State::Waiting { reply_reader, request_id, reg } => {
                let (reply_reader, request_id, reg) = (*reply_reader, *request_id, *reg);
                let recv = recv_and_check(reply_reader, request_id);
                let Recv::Done(recv) = recv else {
                    // Spurious poll: re-arm and stay Waiting.
                    Reactor::current().forget(reg);
                    match Reactor::current().register_readable(reply_reader, cx.waker().clone()) {
                        Ok(reg) => {
                            self.state = State::Waiting { reply_reader, request_id, reg };
                            return Poll::Pending;
                        }
                        Err(e) => {
                            self.state = State::Finished;
                            let _ = syscall::close(reply_reader);
                            return Poll::Ready(Err(e));
                        }
                    }
                };
                Reactor::current().forget(reg);
                self.state = State::Finished;
                match recv {
                    Ok((header, reply_buf, _)) => {
                        let n = (header.length as usize).min(self.buf.len()).min(fsproto::FS_DATA_MAX);
                        let start = fsproto::FS_REPLY_HEADER_SIZE;
                        self.buf[..n].copy_from_slice(&reply_buf[start..start + n]);
                        Poll::Ready(Ok(n))
                    }
                    Err(e) => Poll::Ready(Err(e)),
                }
            }
            State::Finished => panic!("AsyncRead polled after completion"),
        }
    }
}

/// FS_OP_CTL with `request` in data[]. Resolves to the answer's bytes and the od attached to it, if
/// any. Dropping it while parked closes the reply channel, which tells the server the caller left.
pub(crate) struct AsyncCtl {
    od: i32,
    request: Vec<u8>,
    state: State,
}

impl AsyncCtl {
    pub(crate) fn new(od: i32, request: &[u8]) -> Self {
        AsyncCtl { od, request: request.to_vec(), state: State::NotSubmitted }
    }
}

impl Drop for AsyncCtl {
    fn drop(&mut self) {
        if let State::Waiting { reply_reader, reg, .. } = self.state {
            Reactor::current().forget(reg);
            let _ = syscall::close(reply_reader);
        }
    }
}

impl Future for AsyncCtl {
    type Output = io::Result<(Vec<u8>, Option<i32>)>;

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        match &mut self.state {
            State::NotSubmitted => {
                let request_id = next_request_id();
                let wire =
                    fsproto::build_request(request_id, FS_OP_CTL, 0, self.request.len() as u64, 0, &self.request);
                match submit(self.od, &wire, None, cx.waker().clone()) {
                    Ok((reply_reader, reg)) => {
                        self.state = State::Waiting { reply_reader, request_id, reg };
                        Poll::Pending
                    }
                    Err(e) => {
                        self.state = State::Finished;
                        Poll::Ready(Err(e))
                    }
                }
            }
            State::Waiting { reply_reader, request_id, reg } => {
                let (reply_reader, request_id, reg) = (*reply_reader, *request_id, *reg);
                let recv = recv_and_check(reply_reader, request_id);
                let Recv::Done(recv) = recv else {
                    // Spurious poll: re-arm and stay Waiting.
                    Reactor::current().forget(reg);
                    match Reactor::current().register_readable(reply_reader, cx.waker().clone()) {
                        Ok(reg) => {
                            self.state = State::Waiting { reply_reader, request_id, reg };
                            return Poll::Pending;
                        }
                        Err(e) => {
                            self.state = State::Finished;
                            let _ = syscall::close(reply_reader);
                            return Poll::Ready(Err(e));
                        }
                    }
                };
                Reactor::current().forget(reg);
                self.state = State::Finished;
                match recv {
                    Ok((header, reply_buf, attached)) => {
                        let n = (header.length as usize).min(fsproto::FS_DATA_MAX);
                        let start = fsproto::FS_REPLY_HEADER_SIZE;
                        Poll::Ready(Ok((reply_buf[start..start + n].to_vec(), attached)))
                    }
                    Err(e) => Poll::Ready(Err(e)),
                }
            }
            State::Finished => panic!("AsyncCtl polled after completion"),
        }
    }
}

/// pwrite. May write less than `buf.len()`; `net::TcpStream::write_all()` loops over it.
pub struct AsyncWrite<'a> {
    od: i32,
    buf: &'a [u8],
    offset: u64,
    state: State,
}

impl<'a> AsyncWrite<'a> {
    pub fn new(od: i32, buf: &'a [u8], offset: u64) -> Self {
        AsyncWrite { od, buf, offset, state: State::NotSubmitted }
    }
}

impl<'a> Future for AsyncWrite<'a> {
    type Output = io::Result<usize>;

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<usize>> {
        match &mut self.state {
            State::NotSubmitted => {
                let request_id = next_request_id();
                let wire =
                    fsproto::build_request(request_id, FS_OP_WRITE, 0, self.buf.len() as u64, self.offset, self.buf);
                match submit(self.od, &wire, None, cx.waker().clone()) {
                    Ok((reply_reader, reg)) => {
                        self.state = State::Waiting { reply_reader, request_id, reg };
                        Poll::Pending
                    }
                    Err(e) => {
                        self.state = State::Finished;
                        Poll::Ready(Err(e))
                    }
                }
            }
            State::Waiting { reply_reader, request_id, reg } => {
                let (reply_reader, request_id, reg) = (*reply_reader, *request_id, *reg);
                let recv = recv_and_check(reply_reader, request_id);
                let Recv::Done(recv) = recv else {
                    // Spurious poll: re-arm and stay Waiting.
                    Reactor::current().forget(reg);
                    match Reactor::current().register_readable(reply_reader, cx.waker().clone()) {
                        Ok(reg) => {
                            self.state = State::Waiting { reply_reader, request_id, reg };
                            return Poll::Pending;
                        }
                        Err(e) => {
                            self.state = State::Finished;
                            let _ = syscall::close(reply_reader);
                            return Poll::Ready(Err(e));
                        }
                    }
                };
                Reactor::current().forget(reg);
                self.state = State::Finished;
                match recv {
                    Ok((header, _, _)) => Poll::Ready(Ok(header.length as usize)),
                    Err(e) => Poll::Ready(Err(e)),
                }
            }
            State::Finished => panic!("AsyncWrite polled after completion"),
        }
    }
}
