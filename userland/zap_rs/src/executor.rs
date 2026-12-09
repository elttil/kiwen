// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
//! Worker threads share one ready queue; one more thread blocks in the reactor and wakes tasks
//! into it. `Executor::block_on()` polls its own future on the calling thread.

use std::collections::VecDeque;
use std::future::Future;
use std::io;
use std::pin::{Pin, pin};
use std::sync::atomic::{AtomicBool, AtomicU8, Ordering};
use std::sync::{Arc, Condvar, Mutex, OnceLock};
use std::task::{Context, Poll, Wake, Waker};
use std::thread::{self, Thread};

use crate::reactor::Reactor;

// The first set_spawner() wins; later calls are ignored.
static SPAWNER: OnceLock<Spawner> = OnceLock::new();

/// Panics if no Executor exists yet.
pub fn spawn(future: impl Future<Output = ()> + Send + 'static) {
    SPAWNER
        .get()
        .expect("no zap_rs runtime running - use #[zap_rs::main] or Executor::new() first")
        .spawn(future);
}

#[doc(hidden)]
pub fn set_spawner(spawner: Spawner) {
    let _ = SPAWNER.set(spawner);
}

/// Worker threads when nothing says how many.
pub fn default_workers() -> usize {
    thread::available_parallelism().map_or(4, |n| n.get())
}

// Futures live on the heap, so a poll needs little stack; the address space is charged up front.
const THREAD_STACK_SIZE: usize = 256 * 1024;

type BoxFuture = Pin<Box<dyn Future<Output = ()> + Send>>;

struct Queue {
    tasks: VecDeque<Arc<Task>>,
    idle_workers: usize,
}

struct Shared {
    queue: Mutex<Queue>,
    available: Condvar,
}

impl Shared {
    fn push(&self, task: Arc<Task>) {
        let mut queue = self.queue.lock().unwrap();
        queue.tasks.push_back(task);
        let idle = queue.idle_workers > 0;
        drop(queue);
        if idle {
            self.available.notify_one();
        }
    }

    fn pop(&self) -> Arc<Task> {
        let mut queue = self.queue.lock().unwrap();
        loop {
            if let Some(task) = queue.tasks.pop_front() {
                return task;
            }
            queue.idle_workers += 1;
            queue = self.available.wait(queue).unwrap();
            queue.idle_workers -= 1;
        }
    }
}

// In no queue, waiting for its waker.
const IDLE: u8 = 0;
// In the ready queue exactly once.
const SCHEDULED: u8 = 1;
const RUNNING: u8 = 2;
// Woken while RUNNING: its worker queues it again instead of going IDLE.
const NOTIFIED: u8 = 3;
const DONE: u8 = 4;

pub struct Task {
    // Only the worker that moved the task to RUNNING locks this.
    future: Mutex<Option<BoxFuture>>,
    state: AtomicU8,
    shared: Arc<Shared>,
}

impl Task {
    fn schedule(self: &Arc<Self>) {
        let mut state = self.state.load(Ordering::Acquire);
        loop {
            let next = match state {
                IDLE => SCHEDULED,
                RUNNING => NOTIFIED,
                _ => return,
            };
            match self.state.compare_exchange_weak(state, next, Ordering::AcqRel, Ordering::Acquire) {
                Ok(_) => {
                    if next == SCHEDULED {
                        self.shared.push(self.clone());
                    }
                    return;
                }
                Err(actual) => state = actual,
            }
        }
    }

    fn run(self: Arc<Self>) {
        self.state.store(RUNNING, Ordering::Release);
        let mut slot = self.future.lock().unwrap();
        let Some(future) = slot.as_mut() else {
            return;
        };
        let waker = Waker::from(self.clone());
        let mut cx = Context::from_waker(&waker);
        if future.as_mut().poll(&mut cx).is_ready() {
            *slot = None;
            self.state.store(DONE, Ordering::Release);
            return;
        }
        drop(slot);
        if self.state.compare_exchange(RUNNING, IDLE, Ordering::AcqRel, Ordering::Acquire).is_err() {
            self.state.store(SCHEDULED, Ordering::Release);
            let shared = self.shared.clone();
            shared.push(self);
        }
    }
}

impl Wake for Task {
    fn wake(self: Arc<Self>) {
        self.schedule();
    }
    fn wake_by_ref(self: &Arc<Self>) {
        self.schedule();
    }
}

/// Queues tasks onto the Executor that created it.
#[derive(Clone)]
pub struct Spawner {
    shared: Arc<Shared>,
}

impl Spawner {
    pub fn spawn(&self, future: impl Future<Output = ()> + Send + 'static) {
        let task = Arc::new(Task {
            future: Mutex::new(Some(Box::pin(future))),
            state: AtomicU8::new(SCHEDULED),
            shared: self.shared.clone(),
        });
        self.shared.push(task);
    }
}

// Waker for block_on()'s own future.
struct Unpark {
    woken: AtomicBool,
    thread: Thread,
}

impl Wake for Unpark {
    fn wake(self: Arc<Self>) {
        self.wake_by_ref();
    }
    fn wake_by_ref(self: &Arc<Self>) {
        self.woken.store(true, Ordering::Release);
        self.thread.unpark();
    }
}

pub struct Executor {
    _shared: Arc<Shared>,
}

impl Executor {
    /// Starts `workers` worker threads and the reactor thread, and installs the returned Spawner
    /// as the one `spawn()` uses. Panics if the reactor has not been initialised.
    pub fn new(workers: usize) -> io::Result<(Executor, Spawner)> {
        let reactor = Reactor::current();
        let shared = Arc::new(Shared {
            queue: Mutex::new(Queue { tasks: VecDeque::new(), idle_workers: 0 }),
            available: Condvar::new(),
        });
        for i in 0..workers.max(1) {
            let shared = shared.clone();
            thread::Builder::new()
                .name(format!("zap_rs worker {i}"))
                .stack_size(THREAD_STACK_SIZE)
                .spawn(move || loop {
                    shared.pop().run();
                })?;
        }
        thread::Builder::new()
            .name("zap_rs reactor".into())
            .stack_size(THREAD_STACK_SIZE)
            .spawn(move || loop {
                reactor.poll_once(-1).expect("kpoll failed");
            })?;
        let spawner = Spawner { shared: shared.clone() };
        set_spawner(spawner.clone());
        Ok((Executor { _shared: shared }, spawner))
    }

    /// Returns once `future` resolves; spawned tasks still pending then are not awaited.
    pub fn block_on<F: Future>(&self, future: F) -> F::Output {
        let unpark = Arc::new(Unpark { woken: AtomicBool::new(true), thread: thread::current() });
        let waker = Waker::from(unpark.clone());
        let mut cx = Context::from_waker(&waker);
        let mut future = pin!(future);
        loop {
            // swap, not load then store: a wake() between the two would be lost.
            if !unpark.woken.swap(false, Ordering::Acquire) {
                thread::park();
                continue;
            }
            if let Poll::Ready(output) = future.as_mut().poll(&mut cx) {
                return output;
            }
        }
    }
}
