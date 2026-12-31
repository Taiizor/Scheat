//! A minimal parallel-for on scoped threads.

use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Mutex, MutexGuard, PoisonError};
use std::thread;

pub(crate) const MAX_THREADS: usize = 64;

pub(crate) fn cpu_count() -> usize {
    thread::available_parallelism().map_or(1, |n| n.get())
}

/// A lock that ignores poisoning: a panic in a worker is propagated by the scope anyway.
pub(crate) fn lock<T: ?Sized>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    m.lock().unwrap_or_else(PoisonError::into_inner)
}

/// Runs `f(i)` for every `i` in `0..count` on up to `threads` threads.
pub(crate) fn parallel(threads: usize, count: usize, f: impl Fn(usize) + Sync) {
    let next = AtomicUsize::new(0);
    let run = || {
        loop {
            let i = next.fetch_add(1, Ordering::Relaxed);
            if i >= count {
                break;
            }
            f(i);
        }
    };
    let want = threads.min(count).min(MAX_THREADS).saturating_sub(1);
    thread::scope(|s| {
        for _ in 0..want {
            // fewer threads than asked for is fine
            if thread::Builder::new().spawn_scoped(s, run).is_err() {
                break;
            }
        }
        run();
    });
}

/// Like [`parallel`], but collects the results in order.
pub(crate) fn parallel_map<R: Send>(threads: usize, count: usize, f: impl Fn(usize) -> R + Sync) -> Vec<R> {
    let slots: Vec<Mutex<Option<R>>> = (0..count).map(|_| Mutex::new(None)).collect();
    parallel(threads, count, |i| *lock(&slots[i]) = Some(f(i)));
    slots.into_iter().filter_map(|m| m.into_inner().unwrap_or_else(PoisonError::into_inner)).collect()
}
