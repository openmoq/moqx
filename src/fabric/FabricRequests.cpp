/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricRequests.h"

#include <folly/coro/Invoke.h>
#include <folly/logging/xlog.h>

namespace openmoq::moqx {
namespace {

moq::fabric::RequestError fabricError(moxygen::RequestErrorCode code, std::string reason) {
  return moq::fabric::RequestError{static_cast<uint32_t>(code), std::move(reason)};
}

moxygen::RequestError
moqtError(moxygen::RequestID requestID, const moq::fabric::RequestError& error) {
  return moxygen::RequestError{
      requestID,
      static_cast<moxygen::RequestErrorCode>(error.code),
      error.reason
  };
}

moq::fabric::GroupOrder fabricOrder(moxygen::GroupOrder order) {
  return order == moxygen::GroupOrder::NewestFirst ? moq::fabric::GroupOrder::kDescending
                                                   : moq::fabric::GroupOrder::kAscending;
}

moxygen::GroupOrder moqtOrder(moq::fabric::GroupOrder order) {
  return order == moq::fabric::GroupOrder::kDescending ? moxygen::GroupOrder::NewestFirst
                                                       : moxygen::GroupOrder::OldestFirst;
}

std::vector<moq::fabric::TrackProperty> fabricProperties(const moxygen::Extensions& properties) {
  std::vector<moq::fabric::TrackProperty> out;
  auto add = [&](const moxygen::Extension& property, bool immutable) {
    moq::fabric::TrackProperty copy;
    copy.type = property.type;
    copy.value = property.intValue;
    copy.immutable = immutable;
    if (property.isOddType() && property.arrayValue) {
      for (const auto range : *property.arrayValue) {
        copy.bytes.insert(copy.bytes.end(), range.begin(), range.end());
      }
    }
    out.push_back(std::move(copy));
  };
  for (const auto& property : properties.getMutableExtensions()) {
    add(property, false);
  }
  for (const auto& property : properties.getImmutableExtensions()) {
    add(property, true);
  }
  return out;
}

moxygen::Extensions moqtProperties(const std::vector<moq::fabric::TrackProperty>& properties) {
  moxygen::Extensions out;
  for (const auto& property : properties) {
    auto copy = property.type % 2 == 1
                    ? moxygen::Extension(
                          property.type,
                          folly::IOBuf::copyBuffer(property.bytes.data(), property.bytes.size())
                      )
                    : moxygen::Extension(property.type, property.value);
    if (property.immutable) {
      out.insertImmutableExtension(std::move(copy));
    } else {
      out.insertMutableExtension(std::move(copy));
    }
  }
  return out;
}

moq::fabric::RequestError fromRelay(const moxygen::RequestError& error) {
  return fabricError(error.errorCode, error.reasonPhrase);
}

const auto kRelayFailed =
    fabricError(moxygen::RequestErrorCode::INTERNAL_ERROR, "relay request failed");

// The answer to a TRACK_STATUS that this relay sent.
class TrackStatusAnswer : public FabricRequest {
public:
  using Result = folly::Expected<moq::fabric::TrackStatusOk, moq::fabric::RequestError>;
  explicit TrackStatusAnswer(folly::coro::Promise<Result> promise) : promise_(std::move(promise)) {}

  void onTrackStatusOk(const moq::fabric::TrackStatusOk& ok) override { promise_.setValue(ok); }
  void onError(const moq::fabric::RequestError& error) override {
    promise_.setValue(folly::makeUnexpected(error));
  }

private:
  folly::coro::Promise<Result> promise_;
};

// The relay's handle on a fetch that this relay sent to a peer.
class FabricFetchHandle : public moxygen::Publisher::FetchHandle {
public:
  FabricFetchHandle(std::shared_ptr<FabricFetchReceiver> receiver, moxygen::FetchOk ok)
      : moxygen::Publisher::FetchHandle(std::move(ok)), receiver_(std::move(receiver)) {}

  void fetchCancel(moxygen::ResetStreamErrorCode /*code*/) override { receiver_->requestCancel(); }

  folly::coro::Task<RequestUpdateResult> requestUpdate(moxygen::RequestUpdate update) override {
    co_return folly::makeUnexpected(moxygen::RequestError{
        update.requestID,
        moxygen::RequestErrorCode::NOT_SUPPORTED,
        "moq-fabric does not update a fetch"
    });
  }

private:
  std::shared_ptr<FabricFetchReceiver> receiver_;
};

} // namespace

folly::coro::Task<moxygen::Publisher::TrackStatusResult> requestPeerTrackStatus(
    std::shared_ptr<FabricAnnouncer> announcer,
    FabricAnnouncer::Scope scope,
    moxygen::TrackStatus req
) {
  auto [promise, future] = folly::coro::makePromiseContract<TrackStatusAnswer::Result>();
  if (!announcer || !announcer->requestTrackStatus(
                        scope,
                        req.fullTrackName,
                        std::make_shared<TrackStatusAnswer>(std::move(promise))
                    )) {
    co_return folly::makeUnexpected(moxygen::TrackStatusError{
        req.requestID,
        moxygen::RequestErrorCode::DOES_NOT_EXIST,
        "moq-fabric did not send the track status request"
    });
  }
  auto answer = co_await folly::coro::co_awaitTry(std::move(future));
  if (answer.hasException()) {
    co_return folly::makeUnexpected(moxygen::TrackStatusError{
        req.requestID,
        moxygen::RequestErrorCode::INTERNAL_ERROR,
        "moq-fabric did not answer"
    });
  } else if (answer->hasError()) {
    co_return folly::makeUnexpected(moqtError(req.requestID, answer->error()));
  } else {
    const auto& ok = answer->value();
    moxygen::TrackStatusOk out;
    out.requestID = req.requestID;
    out.groupOrder = moqtOrder(ok.group_order);
    out.trackProperties = moqtProperties(ok.properties);
    if (ok.largest) {
      out.largest = moxygen::AbsoluteLocation{ok.largest->group, ok.largest->object};
    }
    co_return out;
  }
}

// A peer's requests are not checked against auth. The node that took the request from its client
// checked that client's token, as it does for a subscribe.
folly::coro::Task<void> answerPeerTrackStatus(
    std::shared_ptr<moxygen::Publisher> relay,
    Participant participant,
    std::shared_ptr<FabricAnnouncer> announcer,
    moq::fabric::PeerRequest request,
    moxygen::FullTrackName ftn
) {
  ParticipantScope scope(std::move(participant));
  moxygen::TrackStatus req;
  req.requestID = moxygen::RequestID(request.request_id);
  req.fullTrackName = std::move(ftn);
  auto tried = co_await folly::coro::co_awaitTry(relay->trackStatus(std::move(req)));
  if (tried.hasException()) {
    announcer->rejectRequest(request, kRelayFailed);
  } else if (tried->hasError()) {
    announcer->rejectRequest(request, fromRelay(tried->error()));
  } else {
    const auto& status = tried->value();
    moq::fabric::TrackStatusOk ok;
    ok.group_order = fabricOrder(status.groupOrder);
    ok.properties = fabricProperties(status.trackProperties);
    if (status.largest) {
      ok.largest = moq::fabric::Location{status.largest->group, status.largest->object};
    }
    announcer->answerTrackStatus(request, ok);
  }
}

folly::Expected<std::shared_ptr<FabricFetchReceiver>, moxygen::FetchError>
FabricFetchReceiver::send(
    const std::shared_ptr<FabricAnnouncer>& announcer,
    FabricAnnouncer::Scope scope,
    std::shared_ptr<folly::Executor> worker,
    const moxygen::Fetch& req,
    std::shared_ptr<moxygen::FetchConsumer> consumer
) {
  // The relay resolves a joining fetch against its subscription before it routes here.
  auto [standalone, joining] = moxygen::fetchType(req);
  if (!standalone) {
    return folly::makeUnexpected(moxygen::FetchError{
        req.requestID,
        moxygen::RequestErrorCode::NOT_SUPPORTED,
        "moq-fabric carries only a standalone fetch"
    });
  }
  moq::fabric::FetchParams params;
  params.priority = req.priority;
  params.group_order = fabricOrder(req.groupOrder);
  // moxygen keeps these ends half-open for every draft, and the fabric request carries them as
  // they are.
  params.start = moq::fabric::Location{standalone->start.group, standalone->start.object};
  params.end = moq::fabric::Location{standalone->end.group, standalone->end.object};
  auto receiver = std::make_shared<FabricFetchReceiver>(
      std::move(worker),
      announcer,
      req.requestID,
      std::move(consumer)
  );
  auto version =
      announcer ? announcer->fetch(scope, req.fullTrackName, params, receiver) : std::nullopt;
  if (!version) {
    return folly::makeUnexpected(moxygen::FetchError{
        req.requestID,
        moxygen::RequestErrorCode::DOES_NOT_EXIST,
        "moq-fabric did not send the fetch"
    });
  }
  // Callbacks reach the worker after this returns. The publisher writes the stream in the
  // group order of the request.
  receiver->reader_ =
      std::make_unique<FabricFetchReader>(*version, req.groupOrder, receiver->consumer_);
  return receiver;
}

FabricFetchReceiver::FabricFetchReceiver(
    std::shared_ptr<folly::Executor> worker,
    std::weak_ptr<FabricAnnouncer> announcer,
    moxygen::RequestID requestID,
    std::shared_ptr<moxygen::FetchConsumer> consumer
)
    : worker_(std::move(worker)), announcer_(std::move(announcer)), requestID_(requestID),
      consumer_(std::move(consumer)) {
  auto [promise, future] = folly::coro::makePromiseContract<moxygen::Publisher::FetchResult>();
  answer_ = std::move(promise);
  future_ = std::move(future);
}

folly::coro::Task<moxygen::Publisher::FetchResult> FabricFetchReceiver::answer() {
  auto self = shared_from_this();
  auto result = co_await folly::coro::co_awaitTry(std::move(*future_));
  if (result.hasException()) {
    cancel();
    co_return folly::makeUnexpected(moxygen::FetchError{
        requestID_,
        moxygen::RequestErrorCode::INTERNAL_ERROR,
        "moq-fabric fetch cancelled"
    });
  } else {
    co_return std::move(*result);
  }
}

void FabricFetchReceiver::onFetchOk(const moq::fabric::FetchOk& ok) {
  post([ok](FabricFetchReceiver& self) { self.handleOk(ok); });
}

void FabricFetchReceiver::onFetchData(std::shared_ptr<const std::vector<uint8_t>> data) {
  post([data = std::move(data)](FabricFetchReceiver& self) mutable {
    self.handleData(std::move(data));
  });
}

void FabricFetchReceiver::onFetchEnd(bool reset) {
  post([reset](FabricFetchReceiver& self) { self.handleEnd(reset); });
}

void FabricFetchReceiver::onError(const moq::fabric::RequestError& error) {
  post([error](FabricFetchReceiver& self) { self.fail(error, false); });
}

void FabricFetchReceiver::cancel() {
  if (std::exchange(state_, State::Done) != State::Done) {
    release();
    if (auto announcer = announcer_.lock()) {
      announcer->cancelFetch(shared_from_this());
    }
  }
}

void FabricFetchReceiver::requestCancel() {
  post([](FabricFetchReceiver& self) { self.cancel(); });
}

void FabricFetchReceiver::abort() {
  fail(
      fabricError(moxygen::RequestErrorCode::INTERNAL_ERROR, "moq-fabric participant detached"),
      true
  );
}

void FabricFetchReceiver::post(folly::Function<void(FabricFetchReceiver&)> fn) {
  worker_->add([self = shared_from_this(), fn = std::move(fn)]() mutable { fn(*self); });
}

void FabricFetchReceiver::handleOk(const moq::fabric::FetchOk& ok) {
  if (state_ != State::AwaitingOk) {
    return;
  }
  state_ = State::Streaming;
  moxygen::FetchOk out;
  out.requestID = requestID_;
  out.groupOrder = moqtOrder(ok.group_order);
  out.endOfTrack = ok.end_of_track ? 1 : 0;
  out.endLocation = moxygen::AbsoluteLocation{ok.end.group, ok.end.object};
  out.extensions = moqtProperties(ok.properties);
  std::exchange(answer_, std::nullopt)
      ->setValue(std::make_shared<FabricFetchHandle>(shared_from_this(), std::move(out)));
  for (auto& data : std::exchange(early_, {})) {
    ingest(std::move(data), false);
  }
  if (earlyEnd_) {
    handleEnd(*earlyEnd_);
  }
}

void FabricFetchReceiver::handleData(std::shared_ptr<const std::vector<uint8_t>> data) {
  switch (state_) {
  case State::AwaitingOk:
    if (earlyBytes_ + data->size() > kMaxQueuedFabricBytes) {
      fail(
          fabricError(moxygen::RequestErrorCode::EXCESSIVE_LOAD, "too much data before FETCH_OK"),
          true
      );
    } else {
      earlyBytes_ += data->size();
      early_.push_back(std::move(data));
    }
    break;
  case State::Streaming:
    ingest(std::move(data), false);
    break;
  case State::Done:
    break;
  }
}

void FabricFetchReceiver::handleEnd(bool reset) {
  switch (state_) {
  case State::AwaitingOk:
    // A reset stream still waits for FETCH_OK or its error.
    earlyEnd_ = reset;
    break;
  case State::Streaming:
    if (reset) {
      fail(fabricError(moxygen::RequestErrorCode::INTERNAL_ERROR, "fetch stream reset"), false);
    } else {
      // The end arrives alone, after the last data.
      ingest(nullptr, true);
    }
    break;
  case State::Done:
    break;
  }
}

void FabricFetchReceiver::ingest(std::shared_ptr<const std::vector<uint8_t>> data, bool end) {
  if (state_ != State::Streaming) {
    return;
  }
  if (!reader_->ingest(std::move(data), end)) {
    XLOG(WARNING) << "moq-fabric ended a fetch that could not be decoded or delivered";
    fail(fabricError(moxygen::RequestErrorCode::INTERNAL_ERROR, "fetch stream failed"), true);
  } else if (reader_->finished()) {
    state_ = State::Done;
    release();
  }
}

void FabricFetchReceiver::fail(const moq::fabric::RequestError& error, bool cancelAtPeer) {
  const auto previous = std::exchange(state_, State::Done);
  if (previous == State::AwaitingOk) {
    std::exchange(answer_, std::nullopt)
        ->setValue(folly::makeUnexpected(moqtError(requestID_, error)));
  } else if (previous == State::Streaming) {
    consumer_->reset(moxygen::ResetStreamErrorCode::INTERNAL_ERROR);
  }
  if (previous != State::Done) {
    release();
    if (auto announcer = announcer_.lock(); announcer && cancelAtPeer) {
      announcer->cancelFetch(shared_from_this());
    }
  }
}

void FabricFetchReceiver::release() {
  consumer_.reset();
  reader_.reset();
  answer_.reset();
  early_.clear();
}

std::shared_ptr<FabricFetchSink> FabricFetchSink::serve(
    std::shared_ptr<FabricAnnouncer> announcer,
    moq::fabric::PeerRequest request,
    moxygen::FullTrackName ftn,
    const moq::fabric::FetchParams& params,
    std::shared_ptr<moxygen::Publisher> relay,
    Participant participant,
    folly::Executor* worker
) {
  const auto order = moqtOrder(params.group_order);
  auto sink = std::make_shared<FabricFetchSink>(announcer, request, order);
  moxygen::Fetch req(
      moxygen::RequestID(request.request_id),
      std::move(ftn),
      moxygen::AbsoluteLocation{params.start.group, params.start.object},
      moxygen::AbsoluteLocation{params.end.group, params.end.object},
      params.priority,
      order
  );
  folly::coro::co_withExecutor(
      folly::getKeepAliveToken(worker),
      run(sink, std::move(req), std::move(relay), std::move(participant))
  )
      .start();
  return sink;
}

folly::coro::Task<void> FabricFetchSink::run(
    std::shared_ptr<FabricFetchSink> self,
    moxygen::Fetch req,
    std::shared_ptr<moxygen::Publisher> relay,
    Participant participant
) {
  ParticipantScope scope(std::move(participant));
  auto tried = co_await folly::coro::co_awaitTry(relay->fetch(std::move(req), self));
  std::shared_ptr<moxygen::Publisher::FetchHandle> handle;
  if (!tried.hasException() && tried->hasValue()) {
    handle = tried->value();
  }
  auto announcer = self->announcer_.lock();
  if (self->reply_ == Reply::Closed || !announcer) {
    // The peer cancelled it, or this node stopped, while the relay was answering.
    if (handle) {
      handle->fetchCancel();
    }
  } else if (!handle) {
    self->reply_ = Reply::Closed;
    announcer->rejectRequest(
        self->request_,
        tried.hasException() ? kRelayFailed : fromRelay(tried->error())
    );
  } else {
    const auto& fetchOk = handle->fetchOk();
    moq::fabric::FetchOk ok;
    ok.properties = fabricProperties(fetchOk.extensions);
    ok.group_order = fabricOrder(fetchOk.groupOrder);
    ok.end_of_track = fetchOk.endOfTrack != 0;
    ok.end = moq::fabric::Location{fetchOk.endLocation.group, fetchOk.endLocation.object};
    self->reply_ = Reply::Accepted;
    announcer->acceptFetch(self->request_, ok);
    if (!self->streamEnded_) {
      self->handle_ = std::move(handle);
    }
  }
}

FabricFetchSink::FabricFetchSink(
    std::weak_ptr<FabricAnnouncer> announcer,
    moq::fabric::PeerRequest request,
    moxygen::GroupOrder order
)
    : announcer_(std::move(announcer)), request_(request),
      writer_(request.request_id, order, kFabricVersion) {}

void FabricFetchSink::cancel() {
  reply_ = Reply::Closed;
  if (auto handle = std::exchange(handle_, nullptr)) {
    handle->fetchCancel();
  }
}

void FabricFetchSink::abort() {
  // The error also resets a stream that is still open.
  const bool open = reply_ == Reply::Pending || (reply_ == Reply::Accepted && !streamEnded_);
  cancel();
  if (auto announcer = announcer_.lock(); announcer && open) {
    announcer->rejectRequest(
        request_,
        fabricError(moxygen::RequestErrorCode::INTERNAL_ERROR, "moq-fabric participant detached")
    );
  }
}

folly::Expected<folly::Unit, moxygen::MoQPublishError> FabricFetchSink::object(
    uint64_t groupID,
    uint64_t subgroupID,
    uint64_t objectID,
    moxygen::Payload payload,
    moxygen::Extensions extensions,
    bool finFetch,
    bool forwardingPreferenceIsDatagram
) {
  auto bytes = copyPayload(payload);
  if (!bytes) {
    return oversized();
  }
  FabricObject object;
  object.datagram = forwardingPreferenceIsDatagram;
  object.group = groupID;
  object.subgroup = subgroupID;
  object.objectId = objectID;
  object.extensions = std::move(extensions);
  object.payload = std::move(*bytes);
  return emit(std::move(object), finFetch);
}

folly::Expected<folly::Unit, moxygen::MoQPublishError> FabricFetchSink::beginObject(
    uint64_t groupID,
    uint64_t subgroupID,
    uint64_t objectID,
    uint64_t length,
    moxygen::Payload initialPayload,
    moxygen::Extensions extensions
) {
  if (!pending_.begin(objectID, length, initialPayload, std::move(extensions))) {
    return oversized();
  }
  pending_.object.group = groupID;
  pending_.object.subgroup = subgroupID;
  if (pending_.complete()) {
    return emit(pending_.take(), false);
  } else {
    return folly::unit;
  }
}

folly::Expected<moxygen::ObjectPublishStatus, moxygen::MoQPublishError>
FabricFetchSink::objectPayload(moxygen::Payload payload, bool finFetch) {
  if (!pending_.active) {
    end(true);
    return folly::makeUnexpected(
        moxygen::MoQPublishError(moxygen::MoQPublishError::API_ERROR, "payload without an object")
    );
  } else if (!pending_.append(payload)) {
    return folly::makeUnexpected(oversized().error());
  } else if (pending_.complete()) {
    auto sent = emit(pending_.take(), finFetch);
    if (sent.hasError()) {
      return folly::makeUnexpected(sent.error());
    } else {
      return moxygen::ObjectPublishStatus::DONE;
    }
  } else if (finFetch) {
    // The fetch ended inside an object, so the peer gets a reset, not a short object.
    end(true);
    return folly::makeUnexpected(
        moxygen::MoQPublishError(moxygen::MoQPublishError::API_ERROR, "fetch ended mid-object")
    );
  } else {
    return moxygen::ObjectPublishStatus::IN_PROGRESS;
  }
}

// A fetch stream does not carry statuses. A group ends where its objects do.
folly::Expected<folly::Unit, moxygen::MoQPublishError>
FabricFetchSink::endOfGroup(uint64_t, uint64_t, uint64_t, bool finFetch) {
  if (finFetch) {
    return endOfFetch();
  } else {
    return folly::unit;
  }
}

folly::Expected<folly::Unit, moxygen::MoQPublishError>
FabricFetchSink::endOfTrackAndGroup(uint64_t, uint64_t, uint64_t) {
  return endOfFetch();
}

folly::Expected<folly::Unit, moxygen::MoQPublishError> FabricFetchSink::endOfFetch() {
  end(false);
  return folly::unit;
}

// moq-fabric does not carry a reset code, so the requester resets with INTERNAL_ERROR.
void FabricFetchSink::reset(moxygen::ResetStreamErrorCode) {
  end(true);
}

folly::Expected<folly::SemiFuture<uint64_t>, moxygen::MoQPublishError>
FabricFetchSink::awaitReadyToConsume() {
  return folly::makeSemiFuture<uint64_t>(0);
}

folly::Expected<folly::Unit, moxygen::MoQPublishError>
FabricFetchSink::emit(FabricObject object, bool finFetch) {
  auto announcer = announcer_.lock();
  if (reply_ == Reply::Closed || streamEnded_ || !announcer) {
    return folly::makeUnexpected(
        moxygen::MoQPublishError(moxygen::MoQPublishError::CANCELLED, "moq-fabric fetch ended")
    );
  }
  auto bytes = writer_.write(object);
  if (!bytes) {
    XLOG(WARNING) << "moq-fabric reset a fetch after an object failed to encode";
    end(true);
    return folly::makeUnexpected(
        moxygen::MoQPublishError(moxygen::MoQPublishError::API_ERROR, "object not encodable")
    );
  }
  announcer->sendFetchData(
      request_,
      std::make_shared<const std::vector<uint8_t>>(std::move(*bytes))
  );
  if (finFetch) {
    end(false);
  }
  return folly::unit;
}

// A peer cannot get the object whole, so the fetch ends with a reset.
folly::Expected<folly::Unit, moxygen::MoQPublishError> FabricFetchSink::oversized() {
  XLOG(WARNING) << "moq-fabric reset a fetch with an object larger than 1MiB";
  end(true);
  return folly::makeUnexpected(moxygen::MoQPublishError(
      moxygen::MoQPublishError::API_ERROR,
      "object larger than the moq-fabric payload cap"
  ));
}

void FabricFetchSink::end(bool reset) {
  if (reply_ == Reply::Closed || std::exchange(streamEnded_, true)) {
    return;
  }
  // The handle can hold this sink, so it is released after the last use of this.
  auto handle = std::exchange(handle_, nullptr);
  if (auto announcer = announcer_.lock()) {
    announcer->endFetch(request_, reset);
  }
  if (handle && reset) {
    handle->fetchCancel();
  }
}

} // namespace openmoq::moqx
