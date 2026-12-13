// Copyright (c) OpenMOQ contributors.
// This source code is licensed under the Apache 2.0 license found in the
// LICENSE file in the root directory of this source tree.

//! Adopted egress payloads: each `Payload` of a pump becomes one `Bytes` whose owner returns
//! the C++ `IOBuf` through `iobuf_release` when mvfstr drops the last clone.

use std::ffi::c_void;
use std::ptr::NonNull;

use bytes::Bytes;

use crate::ffi::PumpView;

/// Frees an adopted payload owner on the owner thread (`HostCallbacks::iobuf_release`).
pub type ReleaseFn = unsafe extern "C" fn(owner: *mut c_void);

/// One adopted `IOBuf`: its bytes, and the owner handed back once.
struct IoBufOwner {
    data: NonNull<u8>,
    len: usize,
    owner: *mut c_void,
    release: ReleaseFn,
}

// SAFETY: `Bytes::from_owner` needs `Send`. The crate keeps every egress payload clone on the
// worker's thread (its ports and mvfstr's send buffers), so the owner drops, and `release` runs,
// on the owner thread, as `iobuf_release` requires; the bytes are immutable while the owner lives.
unsafe impl Send for IoBufOwner {}

impl AsRef<[u8]> for IoBufOwner {
    fn as_ref(&self) -> &[u8] {
        // SAFETY: C++ keeps `len` bytes at `data` readable until the owner is released, which
        // happens only when this value drops (`PumpView::new`'s contract).
        unsafe { std::slice::from_raw_parts(self.data.as_ptr(), self.len) }
    }
}

impl Drop for IoBufOwner {
    fn drop(&mut self) {
        // SAFETY: the owner transferred to the crate with the pump and is released once, here.
        unsafe { (self.release)(self.owner) }
    }
}

/// Adopts payload `index` of `input`: the returned `Bytes` views its data and releases its owner
/// through `release` when its last clone drops. Without a release callback the bytes are copied
/// and the owner is not returned. The crate adopts each payload of a pump at most once, which is
/// what makes the single release below hold.
pub(crate) fn adopt(input: &PumpView<'_>, index: usize, release: Option<ReleaseFn>) -> Bytes {
    let payload = input.payloads()[index];
    input.mark_adopted(index);
    let len = payload.len as usize;
    let Some(data) = NonNull::new(payload.data.cast_mut()) else {
        if let Some(release) = release.filter(|_| !payload.owner.is_null()) {
            // SAFETY: the owner transferred with the pump (`PumpView::new`) and is released once.
            unsafe { release(payload.owner) };
        }
        return Bytes::new();
    };
    match release {
        Some(release) => Bytes::from_owner(IoBufOwner {
            data,
            len,
            owner: payload.owner,
            release,
        }),
        None => {
            // SAFETY: `PumpView::new`'s contract keeps the bytes readable during the pump.
            let bytes = unsafe { std::slice::from_raw_parts(data.as_ptr(), len) };
            Bytes::copy_from_slice(bytes)
        }
    }
}
