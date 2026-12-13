// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! The mvfstr QUIC stack for moqx: a staticlib behind the C ABI of `include/moqx_mvfstr.h`.
//!
//! `unsafe` is denied crate-wide and allowed only on the modules that cross the C ABI or wrap
//! raw file descriptors, each `unsafe` block with a `SAFETY:` comment.

#![deny(unsafe_code)]
#![deny(unsafe_op_in_unsafe_fn)]
#![deny(clippy::undocumented_unsafe_blocks)]

mod app;
mod events;
#[allow(unsafe_code)]
pub mod ffi;
pub mod host;
#[allow(unsafe_code)]
mod payload;
mod port;
#[allow(unsafe_code)]
pub mod rtnetlink;
mod session;
pub mod settings;
pub mod stats;
pub mod tls;
pub mod worker;

#[cfg(test)]
mod layout_tests;
