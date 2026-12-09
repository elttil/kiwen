// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
//! TCP over netd's sockets (include/sys/netproto.h): a socket is an open of "/ipc/net/tcp", and
//! binding, listening and accepting are FS_OP_CTL requests on its od.

use std::fmt;
use std::future::Future;
use std::io;
use std::net::SocketAddrV4;
use std::pin::Pin;
use std::task::{Context, Poll};

use crate::fs::{AsyncCtl, AsyncOpen, AsyncRead, AsyncWrite};
use crate::fsproto::FS_OFFSET_CURSOR;
use crate::netproto::{NetAddr, NetCtl, NET_CTL_ACCEPT, NET_CTL_BIND, NET_CTL_LISTEN};
use crate::syscall;

const O_RDWR: i32 = 6; // include/fcntl.h's O_READ | O_WRITE
const BACKLOG: u32 = 128; // libc's SOMAXCONN

pub struct TcpListener {
    od: i32,
}

impl Drop for TcpListener {
    fn drop(&mut self) {
        let _ = syscall::close(self.od);
    }
}

impl TcpListener {
    /// `addr` is `"<ip>:<port>"`, e.g. `"0.0.0.0:7001"`.
    pub async fn bind(addr: &str) -> io::Result<TcpListener> {
        let local: SocketAddrV4 = addr
            .parse()
            .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, format!("{addr} is not <ip>:<port>")))?;
        let listener = TcpListener { od: AsyncOpen::new("/ipc/net/tcp", O_RDWR)?.await?.into_raw_fd() };
        AsyncCtl::new(listener.od, &NetCtl::new(NET_CTL_BIND, 0, NetAddr::from(local)).to_bytes()).await?;
        AsyncCtl::new(listener.od, &NetCtl::new(NET_CTL_LISTEN, BACKLOG, NetAddr::UNSPECIFIED).to_bytes()).await?;
        Ok(listener)
    }

    /// Dropping the future while netd still parks it leaves the connection queued for the next accept.
    pub fn accept(&self) -> Accept {
        // Not NET_ACCEPT_NONBLOCK: TcpStream's reads wait for netd to answer a parked read.
        let ctl = NetCtl::new(NET_CTL_ACCEPT, 0, NetAddr::UNSPECIFIED);
        Accept { ctl: AsyncCtl::new(self.od, &ctl.to_bytes()) }
    }
}

impl fmt::Display for TcpListener {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "TcpListener(od={})", self.od)
    }
}

pub struct Accept {
    ctl: AsyncCtl,
}

impl Future for Accept {
    type Output = io::Result<(TcpStream, SocketAddrV4)>;

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output> {
        let (answer, attached) = match Pin::new(&mut self.ctl).poll(cx) {
            Poll::Pending => return Poll::Pending,
            Poll::Ready(Err(e)) => return Poll::Ready(Err(e)),
            Poll::Ready(Ok(reply)) => reply,
        };
        let Some(conn) = attached else {
            return Poll::Ready(Err(io::Error::new(io::ErrorKind::InvalidData, "accept answer carried no od")));
        };
        let stream = TcpStream { od: conn };
        let Some(peer) = NetAddr::from_bytes(&answer) else {
            return Poll::Ready(Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("accept answered no AF_INET address ({} bytes)", answer.len()),
            )));
        };
        syscall::set_nonblocking(conn)?;
        Poll::Ready(Ok((stream, peer)))
    }
}

pub struct TcpStream {
    od: i32,
}

impl Drop for TcpStream {
    fn drop(&mut self) {
        let _ = syscall::close(self.od);
    }
}

impl TcpStream {
    /// Resolves to 0 at EOF.
    pub async fn read(&self, buf: &mut [u8]) -> io::Result<usize> {
        AsyncRead::new(self.od, buf, FS_OFFSET_CURSOR).await
    }

    pub async fn write_all(&self, mut buf: &[u8]) -> io::Result<()> {
        while !buf.is_empty() {
            let n = AsyncWrite::new(self.od, buf, FS_OFFSET_CURSOR).await?;
            if n == 0 {
                return Err(io::Error::from(io::ErrorKind::WriteZero));
            }
            buf = &buf[n..];
        }
        Ok(())
    }
}

impl fmt::Display for TcpStream {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "TcpStream(od={})", self.od)
    }
}
