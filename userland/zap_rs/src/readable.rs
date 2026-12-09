// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
//! Resolves once a raw od is readable.

use std::future::Future;
use std::pin::Pin;
use std::task::{Context, Poll};

use crate::reactor::Reactor;

pub struct Readable {
    od: i32,
    registered: bool,
}

impl Readable {
    pub fn new(od: i32) -> Self {
        Readable { od, registered: false }
    }
}

impl Future for Readable {
    type Output = ();

    fn poll(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<()> {
        if self.registered {
            // Any re-poll counts as readable, so a spurious one resolves early.
            return Poll::Ready(());
        }
        Reactor::current()
            .register_readable(self.od, cx.waker().clone())
            .expect("register_readable failed");
        self.registered = true;
        Poll::Pending
    }
}
