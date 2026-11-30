// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! One pump's staging arrays, built as C++ stages them, and the payload owners the worker releases
//! through `iobuf_release`.

use std::ffi::c_void;
use std::sync::Mutex;
use std::sync::atomic::AtomicU64;
use std::sync::atomic::Ordering;
use std::thread;
use std::thread::ThreadId;

use moqx_mvfstr::ffi;
use moqx_mvfstr::ffi::*;

/// A connection in the worker's slab, from its `NEW_CONN`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub struct Key {
    /// Slot index.
    pub index: u32,
    /// Slot generation.
    pub generation: u32,
}

impl Key {
    /// The key of `event`.
    pub fn of(event: &Event) -> Self {
        Self {
            index: event.conn_index,
            generation: event.conn_gen,
        }
    }
}

/// A heap payload standing in for a `folly::IOBuf`: the worker gets `data`, and the owner pointer
/// back through `iobuf_release`, which frees it.
pub struct Owner {
    /// Unique over the test binary's life, unlike the address, which a later owner may reuse.
    id: u64,
    #[allow(dead_code)]
    data: Vec<u8>,
}

/// The id of the next owner [`Stage::payload`] makes.
static NEXT_OWNER: AtomicU64 = AtomicU64::new(1);

/// Every `iobuf_release` call: the owner's id and the calling thread.
static RELEASES: Mutex<Vec<(u64, ThreadId)>> = Mutex::new(Vec::new());

/// The host's `iobuf_release`: records the call and frees the owner, as C++ frees the `IOBuf`.
///
/// # Safety
///
/// `owner` must come from [`Stage::payload`] and be released once.
pub unsafe extern "C" fn record_release(owner: *mut c_void) {
    // SAFETY: the owner is a `Box<Owner>` that `Stage::payload` leaked, released once.
    let owner = unsafe { Box::from_raw(owner.cast::<Owner>()) };
    RELEASES
        .lock()
        .unwrap_or_else(|p| p.into_inner())
        .push((owner.id, thread::current().id()));
}

/// The threads of the `iobuf_release` calls for the owner with id `owner`, in order.
#[allow(dead_code)]
pub fn releases_of(owner: u64) -> Vec<ThreadId> {
    RELEASES
        .lock()
        .unwrap_or_else(|p| p.into_inner())
        .iter()
        .filter(|(o, _)| *o == owner)
        .map(|(_, t)| *t)
        .collect()
}

/// The bytes of the test pattern at stream offsets `from..from + len`.
pub fn pattern(from: u64, len: usize) -> Vec<u8> {
    (0..len as u64).map(|i| pattern_byte(from + i)).collect()
}

/// The pattern's byte at stream offset `at`.
pub fn pattern_byte(at: u64) -> u8 {
    (at % 251) as u8
}

/// A part of a write.
#[derive(Clone, Copy, Debug)]
#[allow(dead_code)]
pub enum Part<'a> {
    /// Bytes copied into the inline arena.
    Inline(&'a [u8]),
    /// A payload of this pump, by the index [`Stage::payload`] returned.
    Payload(u32),
}

/// One pump's staging arrays.
#[derive(Default)]
pub struct Stage {
    /// The operations, in staging order.
    pub ops: Vec<Op>,
    /// The parts the WRITE operations reference.
    pub parts: Vec<ffi::Part>,
    /// The payloads; their owners transfer to the worker with the pump.
    pub payloads: Vec<Payload>,
    /// The inline arena.
    pub inline: Vec<u8>,
}

fn op(kind: u8, conn: Key) -> Op {
    Op {
        kind,
        conn_index: conn.index,
        conn_gen: conn.generation,
        ..Op::default()
    }
}

impl Stage {
    /// An empty stage.
    pub fn new() -> Self {
        Self::default()
    }

    /// Adds a payload holding `data` and returns its index and its owner's id.
    #[allow(dead_code)]
    pub fn payload(&mut self, data: Vec<u8>) -> (u32, u64) {
        let id = NEXT_OWNER.fetch_add(1, Ordering::Relaxed);
        let owner = Box::into_raw(Box::new(Owner { id, data }));
        // SAFETY: `owner` was just leaked and lives until `record_release` frees it.
        let (ptr, len) = unsafe { ((*owner).data.as_ptr(), (*owner).data.len()) };
        self.payloads.push(Payload {
            data: ptr,
            len: u32::try_from(len).expect("a payload under 4 GiB"),
            _pad: 0,
            owner: owner.cast(),
        });
        (
            u32::try_from(self.payloads.len() - 1).expect("payload index"),
            id,
        )
    }

    /// OPEN of the local stream `stream` (its predicted ID) on `conn`.
    #[allow(dead_code)]
    pub fn open(&mut self, conn: Key, stream: u64, bidi: bool) {
        let mut o = op(MOQX_MVFSTR_OP_OPEN, conn);
        o.stream = stream;
        o.urgency = 3;
        if bidi {
            o.flags |= MOQX_MVFSTR_OP_FLAG_BIDI;
        }
        self.ops.push(o);
    }

    /// WRITE of `parts` to `stream`, with FIN and TRACK as given.
    #[allow(dead_code)]
    pub fn write(&mut self, conn: Key, stream: u64, parts: &[Part<'_>], fin: bool, track: bool) {
        let first = self.parts.len();
        self.push_parts(parts);
        let mut o = op(MOQX_MVFSTR_OP_WRITE, conn);
        o.stream = stream;
        o.parts_first = u32::try_from(first).expect("parts index");
        o.parts_count = u32::try_from(parts.len()).expect("parts count");
        if fin {
            o.flags |= MOQX_MVFSTR_OP_FLAG_FIN;
        }
        if track {
            o.flags |= MOQX_MVFSTR_OP_FLAG_TRACK;
        }
        self.ops.push(o);
    }

    /// Appends `parts` to the part array, inline bytes to the arena.
    #[allow(dead_code)]
    fn push_parts(&mut self, parts: &[Part<'_>]) {
        for part in parts {
            let (kind, len, at) = match *part {
                Part::Inline(bytes) => {
                    let at = self.inline.len();
                    self.inline.extend_from_slice(bytes);
                    (MOQX_MVFSTR_PART_INLINE, bytes.len(), at)
                }
                Part::Payload(index) => (
                    MOQX_MVFSTR_PART_PAYLOAD,
                    self.payloads[index as usize].len as usize,
                    index as usize,
                ),
            };
            let len = u32::try_from(len).expect("a part under 4 GiB");
            assert_eq!(len & !MOQX_MVFSTR_PART_LEN_MASK, 0, "a part over 28 bits");
            self.parts.push(ffi::Part {
                kind_and_len: (kind << MOQX_MVFSTR_PART_KIND_SHIFT) | len,
                offset_or_index: u32::try_from(at).expect("part offset"),
            });
        }
    }

    /// DATAGRAM of `parts` on `conn`.
    #[allow(dead_code)]
    pub fn datagram(&mut self, conn: Key, parts: &[Part<'_>]) {
        let first = self.parts.len();
        self.push_parts(parts);
        let mut o = op(MOQX_MVFSTR_OP_DATAGRAM, conn);
        o.parts_first = u32::try_from(first).expect("parts index");
        o.parts_count = u32::try_from(parts.len()).expect("parts count");
        self.ops.push(o);
    }

    /// CONSUME of `n` bytes of `stream`.
    #[allow(dead_code)]
    pub fn consume(&mut self, conn: Key, stream: u64, n: u64) {
        let mut o = op(MOQX_MVFSTR_OP_CONSUME, conn);
        o.stream = stream;
        o.value = n;
        self.ops.push(o);
    }

    /// ARM_CREDIT of `stream` at the absolute limit `limit`.
    #[allow(dead_code)]
    pub fn arm_credit(&mut self, conn: Key, stream: u64, limit: u64) {
        let mut o = op(MOQX_MVFSTR_OP_ARM_CREDIT, conn);
        o.stream = stream;
        o.value = limit;
        self.ops.push(o);
    }

    /// ARM_STREAMS of direction `bidi` at the mirrored peer limit `limit`.
    #[allow(dead_code)]
    pub fn arm_streams(&mut self, conn: Key, bidi: bool, limit: u64) {
        let mut o = op(MOQX_MVFSTR_OP_ARM_STREAMS, conn);
        if bidi {
            o.flags |= MOQX_MVFSTR_OP_FLAG_BIDI;
        }
        o.value = limit;
        self.ops.push(o);
    }

    /// RELEASE_CONN of `conn`.
    #[allow(dead_code)]
    pub fn release_conn(&mut self, conn: Key) {
        self.ops.push(op(MOQX_MVFSTR_OP_RELEASE_CONN, conn));
    }

    /// The pump input that views these arrays, at EventBase iteration `iteration`. Only
    /// `Lab::pump` takes it, once per stage, since the owners transfer with the view.
    pub(super) fn pump_in(&self, iteration: u64) -> PumpView<'_> {
        // SAFETY: every payload's data lives in its `Owner` until the worker hands the owner to
        // `record_release`, once.
        unsafe {
            PumpView::new(
                iteration,
                0,
                &self.ops,
                &self.parts,
                &self.payloads,
                &self.inline,
            )
        }
    }
}
