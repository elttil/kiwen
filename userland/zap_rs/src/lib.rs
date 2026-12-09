// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
//! An async runtime for Salsola over kpoll(), laid out like tokio: `fs` and `net` for I/O,
//! `#[zap_rs::main]` to run `async fn main()`. Every type reaches the ambient
//! `Reactor::current()`/`spawn()`; nothing takes a runtime handle.

pub mod executor;
pub mod fs;
pub mod fsproto;
pub mod kevent;
pub mod net;
mod netproto;
pub mod reactor;
pub mod readable;
pub mod syscall;

pub use executor::{Executor, Spawner, spawn};
pub use reactor::Reactor;
pub use readable::Readable;
pub use zap_rs_macros::main;

// Never called: they fail the build if Reactor loses Send + Sync or Kevent loses Send.
#[allow(dead_code)]
fn _reactor_is_send_and_sync() {
    fn assert_send_sync<T: Send + Sync>() {}
    assert_send_sync::<Reactor>();
}

#[allow(dead_code)]
fn _kevent_is_send() {
    fn assert_send<T: Send>() {}
    assert_send::<kevent::Kevent>();
}
