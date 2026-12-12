// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! A stream's port: the parts of the writes C++ staged that mvfstr has not taken yet, moved into
//! its send buffer by `poll_send` as the stream's allowance permits, without copying.

use std::collections::VecDeque;

use bytes::Bytes;
use mvfstr_driver::SendSink;

/// The unsent parts of one stream, in order, and its FIN.
#[derive(Debug, Default)]
pub(crate) struct Port {
    /// (header, payload) pairs, either possibly empty.
    chunks: VecDeque<(Bytes, Bytes)>,
    /// A write carried FIN.
    fin: bool,
    /// The FIN was handed to mvfstr.
    finished: bool,
}

impl Port {
    /// Appends a write's parts, two at a time, so a header and its payload move as one entry.
    pub(crate) fn append(&mut self, mut parts: impl Iterator<Item = Bytes>) {
        while let Some(first) = parts.next() {
            let second = parts.next().unwrap_or_default();
            if !first.is_empty() || !second.is_empty() {
                self.chunks.push_back((first, second));
            }
        }
    }

    /// Ends the stream after the parts appended so far.
    pub(crate) fn finish(&mut self) {
        self.fin = true;
    }

    /// Whether anything is left to hand to mvfstr.
    pub(crate) fn has_work(&self) -> bool {
        !self.chunks.is_empty() || (self.fin && !self.finished)
    }

    /// Drops everything unsent (the stream's send half is gone).
    pub(crate) fn clear(&mut self) {
        self.chunks.clear();
        self.finished = self.fin;
    }

    /// Moves parts into `sink` up to its allowance, splitting the last one there, then the FIN
    /// once every part is in. Returns whether anything moved.
    pub(crate) fn drain(&mut self, sink: &mut SendSink<'_>) -> bool {
        let mut progressed = false;
        while let Some((header, payload)) = self.chunks.front_mut() {
            let room = sink.allowance();
            if room == 0 {
                break;
            }
            let pushed = if header.len() + payload.len() <= room {
                let (header, payload) = self.chunks.pop_front().unwrap_or_default();
                sink.push_parts(header, payload)
            } else if header.len() >= room {
                sink.push(header.split_to(room))
            } else {
                let tail = payload.split_to(room - header.len());
                sink.push_parts(std::mem::take(header), tail)
            };
            if pushed.is_err() {
                return progressed;
            }
            progressed = true;
        }
        if self.chunks.is_empty() && self.fin && !self.finished && sink.finish().is_ok() {
            self.finished = true;
            progressed = true;
        }
        progressed
    }
}
