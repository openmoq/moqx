// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Shared support of the crate's integration tests: the worker and mvfstr client drivers on
//! test-only `LoopHost`s over loopback UDP, ACKs on, and a counting allocator.
//!
//! Every test binary includes this module, so each one runs on the counting allocator. Each binary
//! uses only part of it, so the items that some binaries leave unused carry their own
//! `allow(dead_code)`, and an item that no binary uses is reported.

pub mod alloc;
pub mod client;
pub mod lab;
pub mod loop_host;
pub mod ops;
pub mod relay;

#[global_allocator]
static ALLOCATOR: alloc::Counting = alloc::Counting;
