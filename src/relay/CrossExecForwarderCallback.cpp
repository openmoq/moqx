/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "CrossExecForwarderCallback.h"

namespace openmoq::moqx {

void CrossExecForwarderCallback::onEmpty(moxygen::MoQForwarder* forwarder) {
  targetExec_->add([ftn = forwarder->fullTrackName(),
                    forwarder,
                    downstream = downstream_,
                    pin = source_]() mutable { downstream->onEmpty(ftn, forwarder); });
}

void CrossExecForwarderCallback::onPublishDone(moxygen::MoQForwarder* forwarder) {
  targetExec_->add([ftn = forwarder->fullTrackName(), downstream = downstream_]() mutable {
    downstream->onPublishDone(ftn);
  });
}

void CrossExecForwarderCallback::forwardChanged(
    moxygen::MoQForwarder* forwarder,
    bool forward,
    moxygen::MoQForwarder::LargestPromise largest
) {
  targetExec_->add([ftn = forwarder->fullTrackName(),
                    downstream = downstream_,
                    pin = source_,
                    source = forwarder,
                    forward,
                    largest = std::move(largest)]() mutable {
    downstream->forwardChanged(ftn, source, forward, std::move(largest));
  });
}

void CrossExecForwarderCallback::newGroupRequested(
    moxygen::MoQForwarder* forwarder,
    uint64_t group
) {
  targetExec_->add([ftn = forwarder->fullTrackName(),
                    downstream = downstream_,
                    pin = source_,
                    source = forwarder,
                    group]() mutable { downstream->newGroupRequested(ftn, source, group); });
}

} // namespace openmoq::moqx
