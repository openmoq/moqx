// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! The listener workers of one host: the tag each is known by in `Op.worker` and
//! `Event.worker`, and the merge of their pump outputs into the pump's one `ffi::PumpOut`.

use std::cell::RefCell;

use crate::ffi::Addr;
use crate::ffi::Event;
use crate::ffi::MOQX_MVFSTR_EVENT_DATAGRAM;
use crate::ffi::MOQX_MVFSTR_EVENT_NEW_CONN;
use crate::ffi::MOQX_MVFSTR_EVENT_PATH_MIGRATED;
use crate::ffi::MOQX_MVFSTR_EVENT_STREAM_DATA;
use crate::ffi::MOQX_MVFSTR_WORKER_NONE;
use crate::ffi::Segment;
use crate::worker::PumpOut;

/// The host's workers by tag. A tag is unique among the live workers of the host and is never
/// [`MOQX_MVFSTR_WORKER_NONE`]; a freed worker's tag is given out again.
pub(crate) struct Workers<W> {
    slots: RefCell<Vec<Option<W>>>,
    out: RefCell<Merged>,
}

impl<W> Default for Workers<W> {
    fn default() -> Self {
        Self {
            slots: RefCell::new(Vec::new()),
            out: RefCell::new(Merged::default()),
        }
    }
}

impl<W: Clone> Workers<W> {
    /// The smallest tag no live worker has, or `None` when every tag below
    /// [`MOQX_MVFSTR_WORKER_NONE`] is taken.
    pub(crate) fn free_tag(&self) -> Option<u8> {
        let slots = self.slots.borrow();
        let free = slots
            .iter()
            .position(Option::is_none)
            .unwrap_or(slots.len());
        u8::try_from(free)
            .ok()
            .filter(|tag| *tag != MOQX_MVFSTR_WORKER_NONE)
    }

    /// Puts `worker` at `tag`, which [`Workers::free_tag`] gave.
    pub(crate) fn insert(&self, tag: u8, worker: W) {
        let mut slots = self.slots.borrow_mut();
        let at = usize::from(tag);
        if slots.len() <= at {
            slots.resize_with(at + 1, || None);
        }
        slots[at] = Some(worker);
    }

    /// Takes the worker at `tag` out; its tag is free again.
    pub(crate) fn remove(&self, tag: u8) -> Option<W> {
        let mut slots = self.slots.borrow_mut();
        let worker = slots.get_mut(usize::from(tag)).and_then(Option::take);
        while slots.last().is_some_and(Option::is_none) {
            slots.pop();
        }
        worker
    }

    /// Takes every worker out, for the host's end.
    pub(crate) fn clear(&self) -> Vec<W> {
        self.slots.borrow_mut().drain(..).flatten().collect()
    }

    /// Calls `f` with each live worker, in tag order, outside the table's borrow.
    pub(crate) fn each(&self, mut f: impl FnMut(&W)) {
        let mut at = 0;
        loop {
            let worker = {
                let slots = self.slots.borrow();
                if at >= slots.len() {
                    break;
                }
                slots[at].clone()
            };
            if let Some(worker) = worker {
                f(&worker);
            }
            at += 1;
        }
    }

    /// The merged output of the pump in progress.
    pub(crate) fn out(&self) -> std::cell::RefMut<'_, Merged> {
        self.out.borrow_mut()
    }
}

/// The events, segments and addresses of every worker of one pump, in one set of arenas that the
/// host owns until its next pump.
#[derive(Default)]
pub(crate) struct Merged {
    pub(crate) events: Vec<Event>,
    pub(crate) segments: Vec<Segment>,
    pub(crate) addrs: Vec<Addr>,
}

impl Merged {
    pub(crate) fn clear(&mut self) {
        self.events.clear();
        self.segments.clear();
        self.addrs.clear();
    }

    /// Appends one worker's output, moving each event's segment and address indices past what is
    /// already there.
    pub(crate) fn append(&mut self, out: &PumpOut<'_>) {
        let segment_base = self.segments.len() as u64;
        let addr_base = self.addrs.len() as u64;
        self.segments.extend_from_slice(out.segments);
        self.addrs.extend_from_slice(out.addrs);
        self.events.extend(out.events.iter().map(|event| {
            let mut event = *event;
            match event.kind {
                MOQX_MVFSTR_EVENT_STREAM_DATA | MOQX_MVFSTR_EVENT_DATAGRAM => {
                    event.a += segment_base;
                }
                MOQX_MVFSTR_EVENT_NEW_CONN | MOQX_MVFSTR_EVENT_PATH_MIGRATED => {
                    event.b += addr_base;
                }
                _ => {}
            }
            event
        }));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ffi::MOQX_MVFSTR_EVENT_BYTES_ACKED;

    fn event(kind: u8, worker: u8, a: u64, b: u64) -> Event {
        Event {
            kind,
            worker,
            a,
            b,
            ..Event::default()
        }
    }

    fn segment(token: u64) -> Segment {
        Segment {
            data: std::ptr::null(),
            len: 0,
            token,
        }
    }

    fn addr(port: u16) -> Addr {
        Addr {
            port,
            family: 6,
            ..Addr::default()
        }
    }

    /// Tags start at 0, a freed tag is the next one given, and the table holds at most 255
    /// workers, so no worker ever gets the tag that names none.
    #[test]
    fn tags_are_the_smallest_free_and_never_the_no_worker_tag() {
        // Each worker here is its own tag.
        let workers = Workers::<u32>::default();
        assert_eq!(workers.free_tag(), Some(0));
        workers.insert(0, 0);
        workers.insert(1, 1);
        workers.insert(2, 2);
        assert_eq!(workers.free_tag(), Some(3));
        assert_eq!(workers.remove(1), Some(1));
        assert_eq!(workers.free_tag(), Some(1), "a freed tag comes back first");
        assert_eq!(workers.remove(1), None, "once");
        for tag in 0..MOQX_MVFSTR_WORKER_NONE {
            if workers.free_tag() == Some(tag) {
                workers.insert(tag, u32::from(tag));
            }
        }
        assert_eq!(workers.free_tag(), None, "255 workers fill the table");
        let mut seen = Vec::new();
        workers.each(|w| seen.push(*w));
        assert_eq!(
            seen,
            (0..255).collect::<Vec<u32>>(),
            "every tag, in tag order"
        );
        assert_eq!(workers.clear().len(), 255);
        assert_eq!(workers.free_tag(), Some(0));
    }

    /// The second worker's segment and address indices move past the first worker's, kind by
    /// kind; other fields are kept.
    #[test]
    fn merged_outputs_rebase_segment_and_address_indices() {
        let first_events = [
            event(MOQX_MVFSTR_EVENT_NEW_CONN, 0, 0x1000, 0),
            event(MOQX_MVFSTR_EVENT_STREAM_DATA, 0, 0, 1),
        ];
        let first_segments = [segment(1)];
        let first_addrs = [addr(1), addr(2)];
        let second_events = [
            event(MOQX_MVFSTR_EVENT_NEW_CONN, 1, 0x2000, 0),
            event(MOQX_MVFSTR_EVENT_STREAM_DATA, 1, 0, 2),
            event(MOQX_MVFSTR_EVENT_DATAGRAM, 1, 2, 0),
            event(MOQX_MVFSTR_EVENT_PATH_MIGRATED, 1, 0, 2),
            event(MOQX_MVFSTR_EVENT_BYTES_ACKED, 1, 99, 0),
        ];
        let second_segments = [segment(2), segment(3), segment(4)];
        let second_addrs = [addr(3), addr(4), addr(5)];
        let mut merged = Merged::default();
        for (events, segments, addrs) in [
            (&first_events[..], &first_segments[..], &first_addrs[..]),
            (&second_events[..], &second_segments[..], &second_addrs[..]),
        ] {
            merged.append(&PumpOut {
                events,
                segments,
                addrs,
                more: false,
            });
        }
        let got: Vec<(u8, u8, u64, u64)> = merged
            .events
            .iter()
            .map(|e| (e.kind, e.worker, e.a, e.b))
            .collect();
        assert_eq!(
            got,
            vec![
                (MOQX_MVFSTR_EVENT_NEW_CONN, 0, 0x1000, 0),
                (MOQX_MVFSTR_EVENT_STREAM_DATA, 0, 0, 1),
                (MOQX_MVFSTR_EVENT_NEW_CONN, 1, 0x2000, 2),
                (MOQX_MVFSTR_EVENT_STREAM_DATA, 1, 1, 2),
                (MOQX_MVFSTR_EVENT_DATAGRAM, 1, 3, 0),
                (MOQX_MVFSTR_EVENT_PATH_MIGRATED, 1, 0, 4),
                (MOQX_MVFSTR_EVENT_BYTES_ACKED, 1, 99, 0),
            ]
        );
        let tokens: Vec<u64> = merged.segments.iter().map(|s| s.token).collect();
        assert_eq!(tokens, vec![1, 2, 3, 4]);
        let ports: Vec<u16> = merged.addrs.iter().map(|a| a.port).collect();
        assert_eq!(ports, vec![1, 2, 3, 4, 5]);
        merged.clear();
        assert!(merged.events.is_empty() && merged.segments.is_empty() && merged.addrs.is_empty());
    }
}
