/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "relay/SubgroupSplice.h"

#include <folly/io/IOBufQueue.h>
#include <folly/logging/xlog.h>

#include <algorithm>
#include <ostream>
#include <string>

using namespace moxygen;

namespace openmoq::moqx {

namespace {

// Charged per held event on top of its payload, so empty events count too.
constexpr size_t kHeldEventOverhead = 64;

uint64_t payloadLength(const Payload& payload) {
  return payload ? payload->computeChainDataLength() : 0;
}

Payload trimFront(Payload payload, uint64_t n) {
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  queue.append(std::move(payload));
  queue.trimStart(n);
  return queue.move();
}

MoQPublishError cancelled(const char* msg) {
  return MoQPublishError(MoQPublishError::CANCELLED, msg);
}

} // namespace

// Marks the subgroup busy for the length of a call, so that a reset arriving
// from downstream during the call runs only after it returns.
class SubgroupSplice::CallGuard {
public:
  explicit CallGuard(SubgroupSplice& subgroup) : subgroup_(subgroup) { ++subgroup_.callDepth_; }

  ~CallGuard() {
    if (--subgroup_.callDepth_ > 0) {
      return;
    }
    for (auto [ref, code] : std::exchange(subgroup_.deferredResets_, {})) {
      (void)subgroup_.onEvent(ref, ResetEvent{code});
    }
    subgroup_.reportIfRemovable();
  }

  CallGuard(const CallGuard&) = delete;
  CallGuard& operator=(const CallGuard&) = delete;

private:
  SubgroupSplice& subgroup_;
};

void SubgroupSplice::HoldTimer::timeoutExpired() noexcept {
  subgroup_.onHoldTimeout();
}

SubgroupSplice::SubgroupSplice(
    Owner& owner,
    MoQExecutor& timerExec,
    std::chrono::milliseconds holdTimeout,
    Key key,
    Priority priority,
    TrackConsumer::BeginSubgroupOptions options
)
    : owner_(owner), timerExec_(timerExec), holdTimeout_(holdTimeout), key_(key),
      priority_(priority), options_(options) {}

folly::Expected<SubgroupSplice::InputStreamRef, MoQPublishError> SubgroupSplice::open(InputId input
) {
  auto opened = owner_.openDownstream(*this, options_);
  if (opened.hasError()) {
    error_ = opened.error();
    endSubgroup(State::Ended);
    return folly::makeUnexpected(opened.error());
  }
  downstream_ = std::move(opened.value());
  inputStreams_.push_back(InputStream{.input = input});
  openInputStreams_ = 1;
  return InputStreamRef{0, 0};
}

folly::Expected<SubgroupSplice::InputStreamRef, MoQPublishError>
SubgroupSplice::addInputStream(InputId input) {
  if (state_ == State::Ended) {
    return folly::makeUnexpected(endedError());
  }
  // A new input stream could reallocate inputStreams_ under a running call.
  if (callDepth_ > 0) {
    XLOG(DFATAL) << "SubgroupSplice: stream added during a call on the subgroup";
    return folly::makeUnexpected(cancelled("subgroup busy"));
  }
  InputStreamRef ref{static_cast<uint32_t>(inputStreams_.size()), 0};
  if (auto* stream = findInputStream(input)) {
    // The input began this subgroup again, so its new stream replaces the old one in its slot.
    closeInputStream(*stream, ResetStreamErrorCode::CANCELLED);
    ref = InputStreamRef{refOf(*stream).index, stream->generation + 1};
    *stream = InputStream{.input = input, .generation = ref.generation};
  } else {
    // Another input joins this subgroup.
    inputStreams_.push_back(InputStream{.input = input});
  }
  ++openInputStreams_;
  // Every earlier stream of this subgroup ended early, so this one carries it on.
  if (state_ == State::Reset && !reopen(ref.index, "a late stream after every stream ended")) {
    return folly::makeUnexpected(endedError());
  }
  return ref;
}

template <typename E>
folly::Expected<folly::Unit, MoQPublishError>
SubgroupSplice::onEvent(InputStreamRef ref, E&& event) {
  constexpr bool kIsReset = std::is_same_v<std::decay_t<E>, ResetEvent>;
  if (callDepth_ > 0) {
    XLOG_IF(DFATAL, !kIsReset) << "SubgroupSplice: event during a call on its subgroup";
    if constexpr (kIsReset) {
      deferredResets_.emplace_back(ref, event.code);
    }
    return folly::unit;
  }
  if (state_ == State::Ended) {
    return folly::makeUnexpected(endedError());
  }
  auto& stream = inputStreams_[ref.index];
  if (state_ != State::Open || stream.generation != ref.generation || !stream.open) {
    return folly::makeUnexpected(cancelled("stream no longer read"));
  }
  CallGuard guard(*this);
  // A stream with held events queues the rest behind them, so its order holds.
  if (!stream.held.empty()) {
    if constexpr (kIsReset) {
      clearHeld(stream);
    } else {
      if (!pushHeld(stream, Event{std::move(event)})) {
        return folly::makeUnexpected(cancelled("held too much"));
      }
      return folly::unit;
    }
  }
  auto outcome = processEvent(stream, event);
  if constexpr (!kIsReset) {
    if (outcome.hasValue() && *outcome == Processing::Held &&
        !pushHeld(stream, Event{std::move(event)})) {
      return folly::makeUnexpected(cancelled("held too much"));
    }
  }
  if (heldInputStreams_ > 0) {
    drainHeld();
  }
  if (outcome.hasError()) {
    return folly::makeUnexpected(outcome.error());
  }
  return folly::unit;
}

template folly::Expected<folly::Unit, MoQPublishError>
SubgroupSplice::onEvent<SubgroupSplice::ObjectEvent>(InputStreamRef, ObjectEvent&&);
template folly::Expected<folly::Unit, MoQPublishError>
SubgroupSplice::onEvent<SubgroupSplice::BeginObjectEvent>(InputStreamRef, BeginObjectEvent&&);
template folly::Expected<folly::Unit, MoQPublishError>
SubgroupSplice::onEvent<SubgroupSplice::PayloadEvent>(InputStreamRef, PayloadEvent&&);
template folly::Expected<folly::Unit, MoQPublishError>
SubgroupSplice::onEvent<SubgroupSplice::StatusEvent>(InputStreamRef, StatusEvent&&);
template folly::Expected<folly::Unit, MoQPublishError>
SubgroupSplice::onEvent<SubgroupSplice::EndEvent>(InputStreamRef, EndEvent&&);
template folly::Expected<folly::Unit, MoQPublishError>
SubgroupSplice::onEvent<SubgroupSplice::ResetEvent>(InputStreamRef, ResetEvent&&);

bool SubgroupSplice::hasOpenInputStream(InputId input) {
  auto* stream = findInputStream(input);
  return stream && stream->open;
}

void SubgroupSplice::resetInputStream(InputId input) {
  if (auto* stream = findInputStream(input); stream && stream->open) {
    (void)onEvent(refOf(*stream), ResetEvent{ResetStreamErrorCode::CANCELLED});
  }
}

void SubgroupSplice::freeHeldBytes() {
  const auto before = heldBytes_;
  XLOG(DBG1) << "SubgroupSplice " << *this << ": over the held-byte budget, holding " << before;
  if (!draining_) {
    CallGuard guard(*this);
    reopenOnLowestHeld("the held-byte budget");
    drainHeld();
  }
  if (heldBytes_ < before) {
    return;
  }
  XLOG(DBG1) << "SubgroupSplice " << *this << ": closing the input streams that hold bytes";
  for (auto& stream : inputStreams_) {
    if (!stream.held.empty()) {
      closeInputStream(stream, ResetStreamErrorCode::CANCELLED);
    }
  }
}

void SubgroupSplice::checkpoint(InputStreamRef ref) {
  if (downstream_ && followedStream_ == ref) {
    downstream_->checkpoint();
  }
}

folly::Expected<folly::SemiFuture<uint64_t>, MoQPublishError>
SubgroupSplice::awaitReadyToConsume() {
  if (downstream_) {
    return downstream_->awaitReadyToConsume();
  }
  return folly::makeSemiFuture<uint64_t>(0);
}

void SubgroupSplice::detach() {
  --consumers_;
  reportIfRemovable();
}

void SubgroupSplice::setOutsideWindow() {
  outsideWindow_ = true;
}

void SubgroupSplice::reportIfRemovable() {
  if (outsideWindow_ && removable()) {
    owner_.becameRemovable(*this);
  }
}

// Compares an object a source sends with what already went downstream.
SubgroupSplice::Disposition
SubgroupSplice::inputObjectDisposition(const InputStream& stream, uint64_t objectId) const {
  if (downstreamPartial_) {
    if (objectId == downstreamPartial_->id) {
      return Disposition::Continue;
    }
    return objectId < downstreamPartial_->id ? Disposition::Duplicate : Disposition::Hold;
  }
  // The input stream that a reopen follows goes first.
  if (!lastForwarded_) {
    return !followedStream_ || *followedStream_ == refOf(stream) ? Disposition::Forward
                                                                 : Disposition::Hold;
  }
  if (objectId <= *lastForwarded_) {
    return Disposition::Duplicate;
  }
  // A stream whose previous object is the last one forwarded shows nothing lies between.
  if (objectId == *lastForwarded_ + 1 || stream.lastObjectId == lastForwarded_) {
    return Disposition::Forward;
  }
  return Disposition::Hold;
}

// A whole object. It may also finish an object another input stream sent part of.
SubgroupSplice::Result SubgroupSplice::processEvent(InputStream& stream, ObjectEvent& object) {
  switch (inputObjectDisposition(stream, object.id)) {
  case Disposition::Hold:
    return Processing::Held;
  case Disposition::Duplicate:
    stream.lastObjectId = object.id;
    return object.fin ? inputStreamEnded(stream) : Processing::Processed;
  case Disposition::Continue: {
    auto length = payloadLength(object.payload);
    if (length != downstreamPartial_->length) {
      return malformed(stream, "object length differs between sources");
    }
    stream.partialObject = PartialObject{object.id, length, 0};
    return processObjectBytes(stream, std::move(object.payload), length, object.fin);
  }
  case Disposition::Forward:
    break;
  }
  if (lastForwarded_ && object.id > *lastForwarded_ + 1) {
    XLOG(DBG4) << "SubgroupSplice " << *this << ": input " << stream.input << " jumps from "
               << *lastForwarded_ << " to " << object.id << " in place";
  }
  if (auto result = downstream_->object(
          object.id,
          std::move(object.payload),
          std::move(object.extensions),
          object.fin
      );
      result.hasError()) {
    return failed(result.error());
  }
  lastForwarded_ = object.id;
  followedStream_ = refOf(stream);
  stream.lastObjectId = object.id;
  if (object.fin) {
    endSubgroup(State::Ended);
  }
  return Processing::Processed;
}

// The first bytes of an object that arrives in pieces.
SubgroupSplice::Result SubgroupSplice::processEvent(InputStream& stream, BeginObjectEvent& begin) {
  if (begin.initialLength > begin.length) {
    return malformed(stream, "initial payload exceeds object length");
  }
  auto disposition = inputObjectDisposition(stream, begin.id);
  if (disposition == Disposition::Hold) {
    return Processing::Held;
  }
  if (disposition == Disposition::Continue && begin.length != downstreamPartial_->length) {
    return malformed(stream, "object length differs between sources");
  }
  if (disposition != Disposition::Forward) {
    stream.partialObject = PartialObject{begin.id, begin.length, 0};
    return processObjectBytes(stream, std::move(begin.initial), begin.initialLength, /*fin=*/false);
  }
  if (auto result = downstream_->beginObject(
          begin.id,
          begin.length,
          std::move(begin.initial),
          std::move(begin.extensions)
      );
      result.hasError()) {
    return failed(result.error());
  }
  followedStream_ = refOf(stream);
  if (begin.initialLength == begin.length) {
    lastForwarded_ = begin.id;
    stream.lastObjectId = begin.id;
  } else {
    downstreamPartial_ = PartialObject{begin.id, begin.length, begin.initialLength};
    stream.partialObject = PartialObject{begin.id, begin.length, begin.initialLength};
  }
  return Processing::Processed;
}

// More bytes of the object this input stream began.
SubgroupSplice::Result SubgroupSplice::processEvent(InputStream& stream, PayloadEvent& payload) {
  if (!stream.partialObject) {
    return malformed(stream, "payload outside an object");
  }
  return processObjectBytes(stream, std::move(payload.payload), payload.length, payload.fin);
}

// End of group or end of track. Forwarding it ends the subgroup.
SubgroupSplice::Result SubgroupSplice::processEvent(InputStream& stream, StatusEvent& status) {
  switch (inputObjectDisposition(stream, status.id)) {
  case Disposition::Hold:
    return Processing::Held;
  // While the subgroup is open, every forwarded ID is an object, so a status
  // at or below lastForwarded_ disagrees with another source.
  case Disposition::Duplicate:
  case Disposition::Continue:
    return malformed(stream, "status where another source has an object");
  case Disposition::Forward:
    break;
  }
  if (auto result = status.endOfTrack ? downstream_->endOfTrackAndGroup(status.id)
                                      : downstream_->endOfGroup(status.id);
      result.hasError()) {
    return failed(result.error());
  }
  lastForwarded_ = status.id;
  stream.lastObjectId = status.id;
  endSubgroup(State::Ended);
  return Processing::Processed;
}

// The input stream ended without a status.
SubgroupSplice::Result SubgroupSplice::processEvent(InputStream& stream, EndEvent&) {
  return inputStreamEnded(stream);
}

// The input stream was reset.
SubgroupSplice::Result SubgroupSplice::processEvent(InputStream& stream, ResetEvent& reset) {
  closeInputStream(stream, reset.code);
  return Processing::Processed;
}

// Forwards only the bytes of a partial object past what already went downstream.
SubgroupSplice::Result SubgroupSplice::processObjectBytes(
    InputStream& stream,
    Payload payload,
    uint64_t length,
    bool fin
) {
  auto& received = *stream.partialObject;
  uint64_t start = received.offset;
  uint64_t end = start + length;
  if (end > received.length) {
    return malformed(stream, "payload exceeded length");
  }
  received.offset = end;
  const bool complete = end == received.length;
  const uint64_t objectId = received.id;
  if (complete) {
    stream.lastObjectId = objectId;
    stream.partialObject.reset();
  }

  // Bytes at or below the forwarded offset repeat what went downstream. A
  // stream that starts above it cannot fill the bytes in between.
  auto& forwarded = downstreamPartial_;
  if (!forwarded || forwarded->id != objectId || start > forwarded->offset ||
      end <= forwarded->offset) {
    return (complete && fin) ? inputStreamEnded(stream) : Processing::Processed;
  }
  if (start < forwarded->offset) {
    payload = trimFront(std::move(payload), forwarded->offset - start);
  }
  if (followedStream_ != refOf(stream)) {
    XLOG(DBG4) << "SubgroupSplice " << *this << ": input " << stream.input << " continues object "
               << objectId << " at byte " << forwarded->offset;
  }
  const bool outFin = fin && complete;
  if (auto result = downstream_->objectPayload(std::move(payload), outFin); result.hasError()) {
    return failed(result.error());
  }
  followedStream_ = refOf(stream);
  forwarded->offset = end;
  if (end == forwarded->length) {
    lastForwarded_ = objectId;
    forwarded.reset();
  }
  if (outFin) {
    endSubgroup(State::Ended);
  }
  return Processing::Processed;
}

SubgroupSplice::Result SubgroupSplice::inputStreamEnded(InputStream& stream) {
  // The stream ended right after the last object forwarded, so the subgroup ends there. That
  // includes an empty stream when nothing has been forwarded.
  if (!downstreamPartial_ && stream.lastObjectId == lastForwarded_) {
    stream.open = false;
    --openInputStreams_;
    if (auto result = downstream_->endOfSubgroup(); result.hasError()) {
      return failed(result.error());
    }
    endSubgroup(State::Ended);
    return Processing::Processed;
  }
  closeInputStream(stream, ResetStreamErrorCode::CANCELLED);
  return Processing::Processed;
}

SubgroupSplice::Result SubgroupSplice::malformed(InputStream& stream, const char* msg) {
  XLOG_EVERY_MS(ERR, 1000) << "SubgroupSplice " << *this << ": input " << stream.input << ": "
                           << msg;
  closeInputStream(stream, ResetStreamErrorCode::MALFORMED_TRACK);
  return folly::makeUnexpected(MoQPublishError(MoQPublishError::MALFORMED_TRACK, msg));
}

SubgroupSplice::Result SubgroupSplice::failed(MoQPublishError err) {
  XLOG(DBG1) << "SubgroupSplice " << *this << ": downstream failed: " << err.msg;
  error_ = err;
  endSubgroup(State::Ended);
  return folly::makeUnexpected(std::move(err));
}

MoQPublishError SubgroupSplice::endedError() const {
  return error_ ? *error_ : cancelled("subgroup already ended");
}

void SubgroupSplice::endSubgroup(State state) {
  if (state == State::Ended && !error_) {
    XLOG(DBG4) << "SubgroupSplice " << *this << ": ended cleanly";
  }
  state_ = state;
  downstream_.reset();
  downstreamPartial_.reset();
  holdTimer_.cancelTimerCallback();
  if (heldInputStreams_ > 0) {
    for (auto& stream : inputStreams_) {
      clearHeld(stream);
    }
  }
  reportIfRemovable();
}

// Resets the downstream stream once no input stream is left to continue it.
void SubgroupSplice::closeInputStream(InputStream& stream, ResetStreamErrorCode code) {
  if (stream.open) {
    XLOG(DBG1) << "SubgroupSplice " << *this << ": input " << stream.input
               << " stream closed, code=" << static_cast<uint32_t>(code);
    stream.open = false;
    --openInputStreams_;
  }
  clearHeld(stream);
  stream.partialObject.reset();
  if (state_ != State::Open || openInputStreams_ > 0) {
    return;
  }
  XLOG(DBG1) << "SubgroupSplice " << *this << ": no input stream left, resetting";
  downstream_->reset(code);
  endSubgroup(State::Reset);
}

// Replays held events until one still has to wait. Then it reopens on the
// lowest held object if no open stream could fill the gap, or arms the timer.
void SubgroupSplice::drainHeld() {
  if (draining_) {
    return;
  }
  draining_ = true;
  while (state_ == State::Open && heldInputStreams_ > 0) {
    bool madeProgress = false;
    for (auto& stream : inputStreams_) {
      while (state_ == State::Open && stream.open && !stream.held.empty()) {
        Event event = popHeld(stream);
        auto outcome = std::visit([&](auto& held) { return processEvent(stream, held); }, event);
        if (outcome.hasValue() && *outcome == Processing::Held) {
          pushHeld(stream, std::move(event), /*front=*/true);
          break;
        }
        madeProgress = true;
      }
    }
    if (madeProgress || heldInputStreams_ == 0) {
      continue;
    }
    const bool canFill =
        std::any_of(inputStreams_.begin(), inputStreams_.end(), [](const InputStream& stream) {
          return stream.open && stream.held.empty();
        });
    if (canFill) {
      if (!holdTimer_.isTimerCallbackScheduled()) {
        timerExec_.scheduleTimeout(&holdTimer_, holdTimeout_);
      }
      break;
    }
    reopenOnLowestHeld("no open input stream can fill the gap");
  }
  if (heldInputStreams_ == 0) {
    holdTimer_.cancelTimerCallback();
  }
  draining_ = false;
}

void SubgroupSplice::reopenOnLowestHeld(const char* reason) {
  InputStream* lowest = nullptr;
  for (auto& stream : inputStreams_) {
    if (stream.open && !stream.held.empty() &&
        (!lowest || stream.held.frontObjectId() < lowest->held.frontObjectId())) {
      lowest = &stream;
    }
  }
  if (lowest) {
    reopen(refOf(*lowest).index, reason);
  }
}

// Resets the downstream stream and opens the subgroup again, following one input stream.
bool SubgroupSplice::reopen(uint32_t index, const char* reason) {
  XLOG(DBG1) << "SubgroupSplice " << *this << ": reopening on input " << inputStreams_[index].input
             << " after " << reason;
  if (downstream_) {
    downstream_->reset(ResetStreamErrorCode::CANCELLED);
    downstream_.reset();
  }
  auto options = options_;
  options.beginsWithFirstObject = false;
  auto opened = owner_.openDownstream(*this, options);
  if (opened.hasError()) {
    (void)failed(opened.error());
    return false;
  }
  downstream_ = std::move(opened.value());
  state_ = State::Open;
  lastForwarded_.reset();
  downstreamPartial_.reset();
  followedStream_ = refOf(inputStreams_[index]);
  return true;
}

void SubgroupSplice::onHoldTimeout() {
  if (state_ != State::Open || draining_ || heldInputStreams_ == 0) {
    return;
  }
  CallGuard guard(*this);
  reopenOnLowestHeld("the hold timeout");
  drainHeld();
}

bool SubgroupSplice::pushHeld(InputStream& stream, Event event, bool front) {
  const bool starts = stream.held.empty();
  if (starts) {
    ++heldInputStreams_;
  }
  auto size = stream.held.push(std::move(event), front);
  if (starts && !front) {
    XLOG(DBG1) << "SubgroupSplice " << *this << ": holding input " << stream.input << " at object "
               << stream.held.frontObjectId() << ", last forwarded "
               << (lastForwarded_ ? std::to_string(*lastForwarded_) : "none");
  }
  heldBytes_ += size;
  owner_.heldBytesChanged(*this, static_cast<int64_t>(size), /*growing=*/!front);
  return stream.open;
}

SubgroupSplice::Event SubgroupSplice::popHeld(InputStream& stream) {
  auto [event, size] = stream.held.pop();
  heldBytes_ -= size;
  if (stream.held.empty()) {
    --heldInputStreams_;
  }
  owner_.heldBytesChanged(*this, -static_cast<int64_t>(size), /*growing=*/false);
  return std::move(event);
}

void SubgroupSplice::clearHeld(InputStream& stream) {
  if (stream.held.empty()) {
    return;
  }
  auto size = stream.held.clear();
  heldBytes_ -= size;
  --heldInputStreams_;
  owner_.heldBytesChanged(*this, -static_cast<int64_t>(size), /*growing=*/false);
}

size_t SubgroupSplice::HeldQueue::push(Event event, bool front) {
  auto size = sizeOf(event);
  bytes_ += size;
  if (front) {
    events_.push_front(std::move(event));
  } else {
    events_.push_back(std::move(event));
  }
  return size;
}

std::pair<SubgroupSplice::Event, size_t> SubgroupSplice::HeldQueue::pop() {
  Event event = std::move(events_.front());
  events_.pop_front();
  auto size = sizeOf(event);
  bytes_ -= size;
  return {std::move(event), size};
}

size_t SubgroupSplice::HeldQueue::clear() {
  events_.clear();
  return std::exchange(bytes_, 0);
}

uint64_t SubgroupSplice::HeldQueue::frontObjectId() const {
  return std::visit(
      [](const auto& held) -> uint64_t {
        if constexpr (requires { held.id; }) {
          return held.id;
        } else {
          return UINT64_MAX;
        }
      },
      events_.front()
  );
}

size_t SubgroupSplice::HeldQueue::sizeOf(const Event& event) {
  auto payloadBytes = std::visit(
      [](const auto& held) -> uint64_t {
        if constexpr (requires { held.initialLength; }) {
          return held.initialLength;
        } else if constexpr (requires { held.length; }) {
          return held.length;
        } else if constexpr (requires { held.payload; }) {
          return payloadLength(held.payload);
        } else {
          return 0;
        }
      },
      event
  );
  return kHeldEventOverhead + payloadBytes;
}

SubgroupSplice::InputStream* SubgroupSplice::findInputStream(InputId input) {
  for (auto& stream : inputStreams_) {
    if (stream.input == input) {
      return &stream;
    }
  }
  return nullptr;
}

SubgroupSplice::InputStreamRef SubgroupSplice::refOf(const InputStream& stream) const {
  return InputStreamRef{static_cast<uint32_t>(&stream - inputStreams_.data()), stream.generation};
}

std::ostream& operator<<(std::ostream& os, const SubgroupSplice& subgroup) {
  return os << subgroup.owner_.trackName() << " group=" << subgroup.key_.first
            << " subgroup=" << subgroup.key_.second;
}

} // namespace openmoq::moqx
