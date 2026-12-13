// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! A counting global allocator: `System`, with per-thread counts of the allocations and frees of
//! one block size (or of every size) while counting is armed on that thread, a per-thread watch on
//! one block, and an optional per-thread sample of the counted allocations' call stacks.
//!
//! The counts are thread-local, so tests running in parallel in one binary do not see each other's
//! blocks, and a block freed on another thread is not counted here.

use std::alloc::GlobalAlloc;
use std::alloc::Layout;
use std::alloc::System;
use std::backtrace::Backtrace;
use std::cell::Cell;
use std::cell::RefCell;

/// The global allocator of every test binary.
pub struct Counting;

/// The counted size that stands for every size; no block has it.
const ANY_SIZE: usize = usize::MAX;

thread_local! {
    static ARMED: Cell<bool> = const { Cell::new(false) };
    static SIZE: Cell<usize> = const { Cell::new(0) };
    static ALLOCS: Cell<u64> = const { Cell::new(0) };
    static FREES: Cell<u64> = const { Cell::new(0) };
    static WATCHED: Cell<usize> = const { Cell::new(0) };
    static WATCHED_FREED: Cell<bool> = const { Cell::new(false) };
    /// Every how many counted allocations a call stack is captured; 0 captures none.
    static SAMPLE_EVERY: Cell<u64> = const { Cell::new(0) };
    /// Counted allocations since sampling started, across arms, so the sample is not biased to the
    /// first allocations of each arm.
    static SEEN: Cell<u64> = const { Cell::new(0) };
    /// A capture is running: its own blocks are neither counted nor sampled.
    static CAPTURING: Cell<bool> = const { Cell::new(false) };
    static SITES: RefCell<Vec<Site>> = const { RefCell::new(Vec::new()) };
}

/// A sampled allocation: its size and its call stack, unresolved.
pub struct Site {
    #[allow(dead_code)]
    pub size: usize,
    #[allow(dead_code)]
    pub stack: Backtrace,
}

/// Allocations and frees of the counted size since counting was armed.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[allow(dead_code)]
pub struct Counts {
    /// Blocks of the size allocated (a `realloc` to the size counts as one).
    pub allocs: u64,
    /// Blocks of the size freed (a `realloc` from the size counts as one).
    pub frees: u64,
}

/// Starts counting, on this thread, the blocks of exactly `size` bytes, from zero.
#[allow(dead_code)]
pub fn arm(size: usize) {
    let _ = SIZE.try_with(|s| s.set(size));
    let _ = ALLOCS.try_with(|c| c.set(0));
    let _ = FREES.try_with(|c| c.set(0));
    let _ = ARMED.try_with(|a| a.set(true));
}

/// Starts counting, on this thread, the blocks of every size, from zero.
#[allow(dead_code)]
pub fn arm_all() {
    arm(ANY_SIZE);
}

/// Stops counting on this thread and returns the counts.
#[allow(dead_code)]
pub fn disarm() -> Counts {
    let _ = ARMED.try_with(|a| a.set(false));
    counts()
}

/// The counts on this thread so far.
#[allow(dead_code)]
pub fn counts() -> Counts {
    Counts {
        allocs: ALLOCS.try_with(Cell::get).unwrap_or(0),
        frees: FREES.try_with(Cell::get).unwrap_or(0),
    }
}

/// Watches the address `ptr` on this thread: [`watched_freed`] turns true when this thread frees
/// the block that holds it (the block may start before it).
#[allow(dead_code)]
pub fn watch(ptr: *const u8) {
    let _ = WATCHED.try_with(|w| w.set(ptr as usize));
    let _ = WATCHED_FREED.try_with(|f| f.set(false));
}

/// Whether this thread has freed the watched block since [`watch`].
#[allow(dead_code)]
pub fn watched_freed() -> bool {
    WATCHED_FREED.try_with(Cell::get).unwrap_or(false)
}

/// Captures, on this thread, the call stack of every `every`-th allocation counted from now on
/// (0 stops). The captures allocate but are not counted; they take their time inside the caller's
/// counted calls.
#[allow(dead_code)]
pub fn sample_sites(every: u64) {
    let _ = SAMPLE_EVERY.try_with(|s| s.set(every));
    let _ = SEEN.try_with(|s| s.set(0));
}

/// Takes the sites sampled on this thread so far.
#[allow(dead_code)]
pub fn take_sites() -> Vec<Site> {
    SITES
        .try_with(|sites| std::mem::take(&mut *sites.borrow_mut()))
        .unwrap_or_default()
}

/// Whether a block of `size` bytes is counted on this thread now.
fn counted(size: usize) -> bool {
    ARMED.try_with(Cell::get).unwrap_or(false)
        && !CAPTURING.try_with(Cell::get).unwrap_or(true)
        && SIZE
            .try_with(Cell::get)
            .is_ok_and(|counted| counted == size || counted == ANY_SIZE)
}

fn note_alloc(size: usize) {
    if counted(size) {
        let _ = ALLOCS.try_with(|c| c.set(c.get() + 1));
        sample(size);
    }
}

/// Captures the call stack of a counted allocation of `size` bytes when it is the sample's turn.
fn sample(size: usize) {
    let every = SAMPLE_EVERY.try_with(Cell::get).unwrap_or(0);
    if every == 0 {
        return;
    }
    let seen = SEEN
        .try_with(|s| {
            s.set(s.get() + 1);
            s.get()
        })
        .unwrap_or(0);
    if !seen.is_multiple_of(every) {
        return;
    }
    let _ = CAPTURING.try_with(|c| c.set(true));
    let stack = Backtrace::force_capture();
    let _ = SITES.try_with(|sites| sites.borrow_mut().push(Site { size, stack }));
    let _ = CAPTURING.try_with(|c| c.set(false));
}

fn note_free(ptr: *mut u8, size: usize) {
    if counted(size) {
        let _ = FREES.try_with(|c| c.set(c.get() + 1));
    }
    let watched = WATCHED.try_with(Cell::get).unwrap_or(0);
    if watched != 0 && (ptr as usize..ptr as usize + size.max(1)).contains(&watched) {
        let _ = WATCHED_FREED.try_with(|f| f.set(true));
    }
}

// SAFETY: every method forwards to `System` with the caller's arguments. The counting only reads
// and writes thread-local cells, which never allocate (const-initialized, no destructor). A sampled
// capture allocates through this allocator again, before the block it samples is allocated, with
// `CAPTURING` set so that the nested calls neither count nor capture.
unsafe impl GlobalAlloc for Counting {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        note_alloc(layout.size());
        // SAFETY: forwarded as received.
        unsafe { System.alloc(layout) }
    }

    unsafe fn alloc_zeroed(&self, layout: Layout) -> *mut u8 {
        note_alloc(layout.size());
        // SAFETY: forwarded as received.
        unsafe { System.alloc_zeroed(layout) }
    }

    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        note_free(ptr, layout.size());
        // SAFETY: forwarded as received.
        unsafe { System.dealloc(ptr, layout) }
    }

    unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
        note_free(ptr, layout.size());
        note_alloc(new_size);
        // SAFETY: forwarded as received.
        unsafe { System.realloc(ptr, layout, new_size) }
    }
}
