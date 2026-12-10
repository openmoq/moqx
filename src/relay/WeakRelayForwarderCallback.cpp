/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "WeakRelayForwarderCallback.h"

#include "MoqxRelay.h"

namespace openmoq::moqx {

void WeakRelayForwarderCallback::onEmpty(moxygen::MoQForwarder* forwarder) {
  onEmpty(forwarder->fullTrackName(), forwarder);
}

void WeakRelayForwarderCallback::onPublishDone(moxygen::MoQForwarder* forwarder) {
  onPublishDone(forwarder->fullTrackName());
}

void WeakRelayForwarderCallback::forwardChanged(
    moxygen::MoQForwarder* forwarder,
    bool forward,
    moxygen::MoQForwarder::LargestPromise largest
) {
  forwardChanged(forwarder->fullTrackName(), forwarder, forward, std::move(largest));
}

void WeakRelayForwarderCallback::newGroupRequested(
    moxygen::MoQForwarder* forwarder,
    uint64_t group
) {
  newGroupRequested(forwarder->fullTrackName(), forwarder, group);
}

void WeakRelayForwarderCallback::fillRequested(
    moxygen::MoQForwarder* forwarder,
    std::shared_ptr<moxygen::TrackConsumer> consumer,
    moxygen::Fetch fetch
) {
  if (auto r = relay_.lock()) {
    r->fillRequested(forwarder, std::move(consumer), std::move(fetch));
  }
}

void WeakRelayForwarderCallback::onEmpty(
    const moxygen::FullTrackName& ftn,
    const moxygen::MoQForwarder* source
) {
  if (auto r = relay_.lock()) {
    r->onEmptyImpl(ftn, source);
  }
}

void WeakRelayForwarderCallback::forwardChanged(
    const moxygen::FullTrackName& ftn,
    const moxygen::MoQForwarder* source,
    bool forward,
    moxygen::MoQForwarder::LargestPromise largest
) {
  if (auto r = relay_.lock()) {
    r->forwardChangedImpl(ftn, source, forward, std::move(largest));
  }
}

void WeakRelayForwarderCallback::newGroupRequested(
    const moxygen::FullTrackName& ftn,
    const moxygen::MoQForwarder* source,
    uint64_t group
) {
  if (auto r = relay_.lock()) {
    r->newGroupRequestedImpl(ftn, source, group);
  }
}

// TerminationFilter already drives MoqxRelay::onPublishDone; delegating here would double it.
void WeakRelayForwarderCallback::onPublishDone(const moxygen::FullTrackName& /*ftn*/) {}

} // namespace openmoq::moqx
