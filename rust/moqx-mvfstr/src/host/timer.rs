// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! The host's timerfds: timerfd W under the Roxygen wheel ([`WheelWake`]) and timerfd F under the
//! endpoint drivers' fine timers ([`FineTimers`], [`EvbFineTimer`]).
//!
//! mvfstr's own `TimerFd` takes its readiness from tokio (`mvfstr/io/src/timer.rs:22-39`); these
//! take theirs from the C++ host's folly handlers, as the fd's bit in `PumpIn::ready_mask`.
//! Every timer arms relative to a clock read made before the system call, so it never fires
//! before its deadline.

use std::cell::Cell;
use std::cell::RefCell;
use std::io;
use std::os::fd::AsRawFd;
use std::os::fd::FromRawFd;
use std::os::fd::OwnedFd;
use std::os::fd::RawFd;
use std::rc::Rc;
use std::task::Context;
use std::task::Poll;
use std::task::Waker;
use std::time::Duration;
use std::time::Instant;

use mvfstr_driver::FineTimer;
use roxygen_runtime::host::timer::WheelWakeup;

/// A non-blocking CLOCK_MONOTONIC timerfd, armed relative to the clock.
pub(crate) struct Timerfd(OwnedFd);

impl Timerfd {
    pub(crate) fn new() -> io::Result<Self> {
        // SAFETY: plain system call with constant flags; the result is checked.
        let fd = unsafe {
            libc::timerfd_create(
                libc::CLOCK_MONOTONIC,
                libc::TFD_NONBLOCK | libc::TFD_CLOEXEC,
            )
        };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: `fd` is a new descriptor that nothing else owns.
        Ok(Self(unsafe { OwnedFd::from_raw_fd(fd) }))
    }

    pub(crate) fn raw_fd(&self) -> RawFd {
        self.0.as_raw_fd()
    }

    /// Arms the timer for `deadline`. The delay runs from the system call, which follows this
    /// clock read, so the expiry is no earlier than `deadline`. A zero delay would disarm, so a
    /// deadline already past arms 1 ns.
    pub(crate) fn arm_at(&self, deadline: Instant) -> io::Result<()> {
        let delay = deadline
            .saturating_duration_since(Instant::now())
            .max(Duration::from_nanos(1));
        self.settime(delay)
    }

    pub(crate) fn disarm(&self) -> io::Result<()> {
        self.settime(Duration::ZERO)
    }

    /// Consumes a pending expiry, so the level-triggered handler stops reporting the fd.
    pub(crate) fn clear(&self) {
        let mut expirations = [0u8; 8];
        // SAFETY: the kernel writes at most 8 bytes, the size of `expirations`; EAGAIN (nothing
        // pending) is fine.
        let _ = unsafe {
            libc::read(
                self.0.as_raw_fd(),
                expirations.as_mut_ptr().cast(),
                expirations.len(),
            )
        };
    }

    fn settime(&self, delay: Duration) -> io::Result<()> {
        let value = libc::itimerspec {
            it_interval: libc::timespec {
                tv_sec: 0,
                tv_nsec: 0,
            },
            it_value: libc::timespec {
                tv_sec: libc::time_t::try_from(delay.as_secs()).unwrap_or(libc::time_t::MAX),
                tv_nsec: libc::c_long::from(delay.subsec_nanos()),
            },
        };
        // SAFETY: `value` is a live `itimerspec`; a null old value is allowed.
        let rc = unsafe {
            libc::timerfd_settime(
                self.0.as_raw_fd(),
                0,
                &raw const value,
                std::ptr::null_mut(),
            )
        };
        if rc == 0 {
            Ok(())
        } else {
            Err(io::Error::last_os_error())
        }
    }
}

/// The wheel's one wakeup, on timerfd W. The host calls `WheelTimer::expire` in the pump that sees
/// W's bit.
pub(crate) struct WheelWake(pub(crate) Rc<Timerfd>);

impl WheelWakeup for WheelWake {
    fn arm(&self, deadline: Instant) {
        // On a failure the wheel's timeouts wait for the next arm; settime fails only for a bad
        // descriptor or value, neither of which the host makes.
        let _ = self.0.arm_at(deadline);
    }

    fn disarm(&self) {
        let _ = self.0.disarm();
    }
}

/// The fine timers of one host, on timerfd F: each [`EvbFineTimer`] is a slot, and F is armed for
/// the earliest armed slot that has not fired.
pub(crate) struct FineTimers {
    fd: Rc<Timerfd>,
    slots: RefCell<Vec<Option<FineSlot>>>,
    /// The deadline F is armed for, if any.
    armed: Cell<Option<Instant>>,
}

#[derive(Default)]
struct FineSlot {
    /// Armed for this deadline, until the owner observes the expiry.
    deadline: Option<Instant>,
    fired: bool,
    waker: Option<Waker>,
}

impl FineTimers {
    pub(crate) fn new(fd: Rc<Timerfd>) -> Rc<Self> {
        Rc::new(Self {
            fd,
            slots: RefCell::new(Vec::new()),
            armed: Cell::new(None),
        })
    }

    pub(crate) fn raw_fd(&self) -> RawFd {
        self.fd.raw_fd()
    }

    /// A new fine timer on F, disarmed.
    pub(crate) fn timer(self: &Rc<Self>) -> EvbFineTimer {
        let mut slots = self.slots.borrow_mut();
        let index = match slots.iter().position(Option::is_none) {
            Some(index) => {
                slots[index] = Some(FineSlot::default());
                index
            }
            None => {
                slots.push(Some(FineSlot::default()));
                slots.len() - 1
            }
        };
        EvbFineTimer {
            timers: Rc::clone(self),
            index,
        }
    }

    /// F fired (its bit was set): fires every slot due at `now`, re-arms F for the rest, then
    /// wakes the fired slots' owners with no borrow held.
    pub(crate) fn expire(&self, now: Instant) {
        self.fd.clear();
        let wakers: Vec<Waker> = {
            let mut slots = self.slots.borrow_mut();
            slots
                .iter_mut()
                .flatten()
                .filter(|slot| !slot.fired && slot.deadline.is_some_and(|at| at <= now))
                .filter_map(|slot| {
                    slot.fired = true;
                    slot.waker.take()
                })
                .collect()
        };
        self.armed.set(None);
        let _ = self.reprogram();
        for waker in wakers {
            waker.wake();
        }
    }

    /// Arms F for the earliest armed slot that has not fired, or disarms it. A failed system call
    /// leaves F as it was.
    fn reprogram(&self) -> io::Result<()> {
        let next = self
            .slots
            .borrow()
            .iter()
            .flatten()
            .filter(|slot| !slot.fired)
            .filter_map(|slot| slot.deadline)
            .min();
        if next == self.armed.get() {
            return Ok(());
        }
        match next {
            Some(at) => self.fd.arm_at(at),
            None => self.fd.disarm(),
        }?;
        self.armed.set(next);
        Ok(())
    }

    fn with_slot<T>(&self, index: usize, f: impl FnOnce(&mut FineSlot) -> T) -> T {
        let mut slots = self.slots.borrow_mut();
        let slot = slots[index]
            .as_mut()
            .expect("a live fine timer keeps its slot");
        f(slot)
    }
}

/// An endpoint driver's fine timer (mvfstr `FineTimer`) on the host's timerfd F.
pub struct EvbFineTimer {
    timers: Rc<FineTimers>,
    index: usize,
}

impl FineTimer for EvbFineTimer {
    fn arm(&mut self, deadline: Instant) -> io::Result<()> {
        let earlier = self.timers.with_slot(self.index, |slot| {
            let earlier = (slot.deadline, slot.fired);
            slot.deadline = Some(deadline);
            slot.fired = false;
            earlier
        });
        let armed = self.timers.reprogram();
        if armed.is_err() {
            self.timers.with_slot(self.index, |slot| {
                (slot.deadline, slot.fired) = earlier;
            });
        }
        armed
    }

    fn disarm(&mut self) {
        let waker = self.timers.with_slot(self.index, |slot| {
            slot.deadline = None;
            slot.fired = false;
            slot.waker.take()
        });
        drop(waker);
        let _ = self.timers.reprogram();
    }

    fn deadline(&self) -> Option<Instant> {
        self.timers.with_slot(self.index, |slot| slot.deadline)
    }

    fn poll_expired(&mut self, cx: &mut Context<'_>) -> Poll<()> {
        let (ready, stale) = self.timers.with_slot(self.index, |slot| {
            if slot.fired {
                slot.fired = false;
                slot.deadline = None;
                (true, None)
            } else if slot.deadline.is_some() {
                let stale = match &slot.waker {
                    Some(kept) if kept.will_wake(cx.waker()) => None,
                    _ => slot.waker.replace(cx.waker().clone()),
                };
                (false, stale)
            } else {
                (false, None)
            }
        });
        drop(stale);
        if ready {
            Poll::Ready(())
        } else {
            Poll::Pending
        }
    }
}

impl Drop for EvbFineTimer {
    fn drop(&mut self) {
        let slot = self.timers.slots.borrow_mut()[self.index].take();
        drop(slot);
        let _ = self.timers.reprogram();
    }
}

#[cfg(test)]
mod tests {
    use std::fs::File;
    use std::rc::Rc;
    use std::time::Duration;
    use std::time::Instant;

    use mvfstr_driver::FineTimer;

    use super::FineTimers;
    use super::Timerfd;

    #[test]
    fn a_fine_timer_whose_arm_fails_reports_it_and_keeps_its_earlier_state() {
        // Not a timerfd, so timerfd_settime fails (EINVAL).
        let fd = Timerfd(File::open("/dev/null").expect("open /dev/null").into());
        let timers = FineTimers::new(Rc::new(fd));
        let mut timer = timers.timer();
        let deadline = Instant::now() + Duration::from_millis(1);
        assert!(
            timer.arm(deadline).is_err(),
            "arm reported success with no timer armed"
        );
        assert_eq!(timer.deadline(), None, "the failed arm left its deadline");
    }
}
