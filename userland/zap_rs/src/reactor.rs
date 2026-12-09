// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
//! Owns one kpoll od and wakes the Waker registered for each event it returns.

use std::io;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Mutex, OnceLock};
use std::task::Waker;

use crate::kevent::{self, Kevent};
use crate::syscall;

static REACTOR: OnceLock<Reactor> = OnceLock::new();

/// Call once, before anything else in this crate; `#[zap_rs::main]` does.
pub fn init(max_events: usize) -> io::Result<()> {
    let reactor = Reactor::new(max_events)?;
    REACTOR.set(reactor).map_err(|_| io::Error::from(io::ErrorKind::AlreadyExists))
}

pub struct Reactor {
    kpoll: i32,
    // Mutex, not RefCell: Reactor stays Sync, and poll_once() mutates this.
    events: Mutex<Vec<Kevent>>,
    // Keyed by registration id, not by od, which is recycled per request. Owned here, not passed
    // through `ev.object`, because a registration can be delivered twice or never.
    wakers: Mutex<Vec<(u64, Waker)>>,
    next_id: AtomicU64,
}

impl Reactor {
    /// Panics if `init()` has not run.
    pub fn current() -> &'static Reactor {
        REACTOR.get().expect("no zap_rs runtime running - use #[zap_rs::main] or reactor::init() first")
    }

    pub fn new(max_events: usize) -> io::Result<Reactor> {
        Ok(Reactor {
            kpoll: syscall::kpoll_create()?,
            events: Mutex::new(vec![Kevent::zeroed(); max_events]),
            wakers: Mutex::new(Vec::new()),
            next_id: AtomicU64::new(1),
        })
    }

    /// Pass the returned id to `forget()` once done: a listener torn down by closing its od never
    /// delivers, so nothing else reclaims the entry.
    pub fn register_readable(&self, od: i32, waker: Waker) -> io::Result<u64> {
        let id = self.next_id.fetch_add(1, Ordering::Relaxed);
        self.wakers.lock().unwrap().push((id, waker));

        let mut ev = Kevent::zeroed();
        ev.od = od;
        ev.mode = kevent::KEVENT_ADD_ONESHOT_OD;
        ev.flags = kevent::KEVENT_CAN_READ;
        ev.identifier = id;

        match syscall::kpoll(self.kpoll, &mut [ev], 0) {
            Ok(_) => Ok(id),
            Err(e) => {
                self.forget(id);
                Err(e)
            }
        }
    }

    /// A no-op for an id that already fired.
    pub fn forget(&self, id: u64) {
        self.wakers.lock().unwrap().retain(|(stored, _)| *stored != id);
    }

    /// Blocks up to `timeout_ms` (-1 = forever), then wakes every registration that fired.
    pub fn poll_once(&self, timeout_ms: i32) -> io::Result<()> {
        let ready: Vec<u64> = {
            let mut events = self.events.lock().unwrap();
            let n = syscall::kpoll(self.kpoll, &mut events, timeout_ms)?;
            events[..n]
                .iter()
                .filter(|ev| ev.mode == kevent::KEVENT_KERNEL_RETURN)
                .map(|ev| ev.identifier)
                .collect()
        };

        let to_wake: Vec<Waker> = {
            let mut wakers = self.wakers.lock().unwrap();
            ready
                .iter()
                .filter_map(|id| {
                    wakers
                        .iter()
                        .position(|(stored, _)| stored == id)
                        .map(|pos| wakers.swap_remove(pos).1)
                })
                .collect()
        };

        // Wake outside both locks: a woken task may call register_readable() or poll_once().
        for waker in to_wake {
            waker.wake();
        }
        Ok(())
    }
}
