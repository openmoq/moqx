/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricRequests.h"

#include <folly/String.h>
#include <folly/coro/Invoke.h>
#include <folly/coro/Timeout.h>
#include <folly/futures/Future.h>
#include <folly/io/IOBufQueue.h>
#include <folly/logging/xlog.h>
#include <moxygen/MoQCodec.h>
#include <moxygen/MoQFramer.h>

#include <utility>

namespace openmoq::moqx {
namespace {

// Control channels go ahead of fetched objects on every hop.
constexpr uint8_t kControlPriority = 1;

constexpr uint64_t kMaxVarint = (uint64_t(1) << 62) - 1;

void appendVarint(std::vector<uint8_t>& out, uint64_t value) {
  XCHECK_LE(value, kMaxVarint);
  size_t length = 8;
  uint8_t prefix = 0xc0;
  if (value < (uint64_t(1) << 6)) {
    length = 1;
    prefix = 0x00;
  } else if (value < (uint64_t(1) << 14)) {
    length = 2;
    prefix = 0x40;
  } else if (value < (uint64_t(1) << 30)) {
    length = 4;
    prefix = 0x80;
  }
  for (size_t i = 0; i < length; ++i) {
    out.push_back(static_cast<uint8_t>(value >> (8 * (length - 1 - i))));
  }
  out[out.size() - length] |= prefix;
}

// The number of bytes read, or 0 when more are needed.
size_t readVarint(const uint8_t* data, size_t size, uint64_t& value) {
  if (size == 0) {
    return 0;
  }
  const size_t length = size_t(1) << (data[0] >> 6);
  if (size < length) {
    return 0;
  }
  value = data[0] & 0x3f;
  for (size_t i = 1; i < length; ++i) {
    value = (value << 8) | data[i];
  }
  return length;
}

std::shared_ptr<const std::vector<uint8_t>>
withPrefix(std::vector<uint8_t> prefix, const folly::IOBuf* data) {
  if (data) {
    for (const auto range : *data) {
      prefix.insert(prefix.end(), range.begin(), range.end());
    }
  }
  return std::make_shared<const std::vector<uint8_t>>(std::move(prefix));
}

std::vector<uint8_t> toBytes(std::unique_ptr<folly::IOBuf> data) {
  std::vector<uint8_t> bytes;
  if (data) {
    bytes.reserve(data->computeChainDataLength());
    for (const auto range : *data) {
      bytes.insert(bytes.end(), range.begin(), range.end());
    }
  }
  return bytes;
}

std::string draftList() {
  std::vector<uint64_t> drafts;
  for (const auto version : moxygen::kSupportedVersions) {
    drafts.push_back(moxygen::getDraftMajorVersion(version));
  }
  return folly::join(", ", drafts);
}

// The one MoQT message in a control frame's payload.
class MessageParser : public moxygen::MoQControlCodec::ControlCallback {
public:
  using Message = std::variant<
      std::monostate,
      moxygen::Fetch,
      moxygen::FetchOk,
      moxygen::TrackStatus,
      moxygen::RequestOk,
      moxygen::RequestError>;

  // allowed lists the request frames a payload can hold. okType expects the reply to the
  // request with Request ID requestID instead.
  static Message parse(
      uint64_t version,
      std::unique_ptr<folly::IOBuf> payload,
      std::vector<moxygen::FrameType> allowed,
      std::optional<moxygen::RequestID> requestID = std::nullopt,
      std::optional<moxygen::FrameType> okType = std::nullopt
  ) {
    MessageParser parser;
    moxygen::MoQBidiStreamCodec codec(version, &parser, std::move(allowed), requestID, okType);
    codec.onIngress(std::move(payload), true);
    if (parser.failed_) {
      return std::monostate{};
    }
    return std::move(parser.message_);
  }

  void onConnectionError(moxygen::ErrorCode /*error*/) override { failed_ = true; }
  void onFetch(moxygen::Fetch fetch) override { set(std::move(fetch)); }
  void onFetchOk(moxygen::FetchOk ok) override { set(std::move(ok)); }
  void onTrackStatus(moxygen::TrackStatus trackStatus) override { set(std::move(trackStatus)); }
  // TRACK_STATUS_OK arrives as REQUEST_OK.
  void onRequestOk(moxygen::RequestOk ok, moxygen::FrameType /*type*/) override {
    set(std::move(ok));
  }
  void onRequestError(moxygen::RequestError error, moxygen::FrameType /*type*/) override {
    set(std::move(error));
  }

private:
  template <typename T> void set(T value) {
    // One message per frame.
    failed_ = failed_ || !std::holds_alternative<std::monostate>(message_);
    message_ = std::move(value);
  }

  Message message_;
  bool failed_{false};
};

moxygen::MoQPublishError cancelled(std::string reason) {
  return moxygen::MoQPublishError(moxygen::MoQPublishError::CANCELLED, std::move(reason));
}

} // namespace

std::vector<uint8_t> FabricChannelPreamble::encode() const {
  std::vector<uint8_t> out;
  out.reserve(kMaxBytes);
  out.push_back(kVersion);
  out.push_back(folly::to_underlying(kind));
  appendVarint(out, scope);
  appendVarint(out, moqtVersion);
  if (kind == Kind::kFetchResponse) {
    appendVarint(out, transaction);
  }
  return out;
}

DecodedChannelPreamble decodeChannelPreamble(const uint8_t* data, size_t size) {
  using Status = DecodedChannelPreamble::Status;
  using Kind = FabricChannelPreamble::Kind;
  DecodedChannelPreamble out;
  if (size >= 1 && data[0] != FabricChannelPreamble::kVersion) {
    out.status = Status::Invalid;
    return out;
  }
  if (size < 2) {
    return out;
  }
  if (data[1] > folly::to_underlying(Kind::kFetchResponse)) {
    out.status = Status::Invalid;
    return out;
  }
  out.preamble.kind = Kind(data[1]);
  size_t offset = 2;
  for (uint64_t* field : {&out.preamble.scope, &out.preamble.moqtVersion}) {
    const auto bytes = readVarint(data + offset, size - offset, *field);
    if (bytes == 0) {
      return out;
    }
    offset += bytes;
  }
  if (out.preamble.kind == Kind::kFetchResponse) {
    const auto bytes = readVarint(data + offset, size - offset, out.preamble.transaction);
    if (bytes == 0) {
      return out;
    }
    offset += bytes;
  }
  out.status = Status::Ok;
  out.length = offset;
  return out;
}

std::vector<uint8_t> FabricControlFrame::encode() const {
  std::vector<uint8_t> out;
  out.reserve(24 + payload.size());
  appendVarint(out, transaction);
  appendVarint(out, folly::to_underlying(type));
  appendVarint(out, payload.size());
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

DecodedControlFrame decodeControlFrame(const uint8_t* data, size_t size) {
  using Status = DecodedControlFrame::Status;
  using Type = FabricControlFrame::Type;
  DecodedControlFrame out;
  uint64_t fields[3] = {0, 0, 0};
  size_t offset = 0;
  for (auto& field : fields) {
    const auto bytes = readVarint(data + offset, size - offset, field);
    if (bytes == 0) {
      return out;
    }
    offset += bytes;
  }
  const auto [transaction, type, length] = fields;
  if (type > folly::to_underlying(Type::kAbandon) || length > FabricControlFrame::kMaxPayload) {
    out.status = Status::Invalid;
    return out;
  }
  if (size - offset < length) {
    return out;
  }
  out.frame.transaction = transaction;
  out.frame.type = Type(type);
  out.frame.payload.assign(data + offset, data + offset + length);
  out.status = Status::Ok;
  out.length = offset + length;
  return out;
}

// Reads one FETCH response channel into the requester's consumer.
class FabricRequests::ResponseReader : public moxygen::MoQObjectStreamCodec::ObjectCallback {
public:
  using ParseResult = moxygen::MoQCodec::ParseResult;

  ResponseReader(
      uint64_t version,
      uint64_t transaction,
      moxygen::GroupOrder groupOrder,
      std::shared_ptr<moxygen::FetchConsumer> consumer
  )
      : codec_(version, this), transaction_(transaction), consumer_(std::move(consumer)) {
    codec_.setFetchGroupOrder(groupOrder);
  }

  using Ingest = FabricRequests::Ingest;

  // Bytes that arrive while the consumer is blocked are held, in order, until resume().
  Ingest ingest(std::unique_ptr<folly::IOBuf> data, bool eom) {
    if (failed_) {
      return Ingest::kFailed;
    }
    if (blocked_) {
      held_.append(std::move(data));
      fin_ = fin_ || eom;
      return Ingest::kBlocked;
    }
    return parse(std::move(data), eom);
  }
  // The consumer is ready again: parses what the codec and this reader held.
  Ingest resume() {
    blocked_ = false;
    auto held = held_.move();
    if (!held) {
      held = folly::IOBuf::create(0);
    }
    return parse(std::move(held), fin_);
  }
  bool finished() const { return finished_; }
  bool malformed() const { return malformed_; }
  bool blocked() const { return blocked_; }
  size_t heldBytes() const { return held_.chainLength(); }

  ParseResult onFetchHeader(moxygen::RequestID requestID) override {
    return requestID.value == transaction_ ? ParseResult::CONTINUE : fail(true);
  }
  ParseResult onSubgroup(
      moxygen::TrackAlias /*alias*/,
      uint64_t /*group*/,
      uint64_t /*subgroup*/,
      std::optional<uint8_t> /*priority*/,
      const moxygen::SubgroupOptions& /*options*/
  ) override {
    return fail(true);
  }
  ParseResult onObjectBegin(
      uint64_t group,
      uint64_t subgroup,
      uint64_t objectID,
      moxygen::Extensions extensions,
      uint64_t length,
      moxygen::Payload initialPayload,
      bool objectComplete,
      bool streamComplete,
      bool forwardingPreferenceIsDatagram
  ) override {
    if (objectComplete) {
      finished_ = streamComplete;
      return result(consumer_->object(
          group,
          subgroup,
          objectID,
          std::move(initialPayload),
          std::move(extensions),
          streamComplete,
          forwardingPreferenceIsDatagram
      ));
    }
    return result(consumer_->beginObject(
        group,
        subgroup,
        objectID,
        length,
        std::move(initialPayload),
        std::move(extensions)
    ));
  }
  ParseResult onObjectStatus(
      uint64_t group,
      uint64_t subgroup,
      uint64_t objectID,
      std::optional<uint8_t> /*priority*/,
      moxygen::ObjectStatus status
  ) override {
    switch (status) {
    case moxygen::ObjectStatus::END_OF_GROUP:
      return result(consumer_->endOfGroup(group, subgroup, objectID));
    case moxygen::ObjectStatus::END_OF_TRACK:
      // Implies the end of the FETCH.
      finished_ = true;
      return result(consumer_->endOfTrackAndGroup(group, subgroup, objectID));
    default:
      return ParseResult::CONTINUE;
    }
  }
  ParseResult onObjectPayload(moxygen::Payload payload, bool /*objectComplete*/) override {
    auto written = consumer_->objectPayload(std::move(payload));
    if (written.hasError()) {
      return result(folly::makeUnexpected(std::move(written.error())));
    }
    return ParseResult::CONTINUE;
  }
  ParseResult
  onEndOfRange(uint64_t groupId, uint64_t objectId, bool isUnknownOrNonexistent) override {
    // A nonexistent range needs no callback: the next object tells where the response is.
    if (!isUnknownOrNonexistent) {
      return ParseResult::CONTINUE;
    }
    return result(consumer_->endOfUnknownRange(groupId, objectId));
  }
  void onEndOfStream() override {
    if (!finished_) {
      finished_ = true;
      consumer_->endOfFetch();
    }
  }
  void onConnectionError(moxygen::ErrorCode /*error*/) override { fail(true); }

private:
  ParseResult fail(bool malformed) {
    failed_ = true;
    malformed_ = malformed_ || malformed;
    return ParseResult::ERROR_TERMINATE;
  }
  ParseResult result(const folly::Expected<folly::Unit, moxygen::MoQPublishError>& written) {
    if (written.hasError()) {
      // The codec keeps the rest of its input across a BLOCKED parse.
      return written.error().code == moxygen::MoQPublishError::BLOCKED ? ParseResult::BLOCKED
                                                                       : fail(false);
    }
    return ParseResult::CONTINUE;
  }
  Ingest parse(std::unique_ptr<folly::IOBuf> data, bool eom) {
    // The codec forgets the end of the stream when it stops for BLOCKED.
    fin_ = fin_ || eom;
    const auto parsed = codec_.onIngress(std::move(data), fin_);
    if (failed_) {
      return Ingest::kFailed;
    }
    blocked_ = parsed == ParseResult::BLOCKED;
    return blocked_ ? Ingest::kBlocked : Ingest::kOk;
  }

  moxygen::MoQObjectStreamCodec codec_;
  const uint64_t transaction_;
  std::shared_ptr<moxygen::FetchConsumer> consumer_;
  folly::IOBufQueue held_{folly::IOBufQueue::cacheChainLength()};
  bool fin_{false};
  bool failed_{false};
  bool malformed_{false};
  bool blocked_{false};
  bool finished_{false};
};

// The serving node's consumer for a peer's FETCH. Writes a MoQT FETCH stream on a response
// channel, opened with the first write. Called on the worker.
class FabricRequests::ResponseWriter : public moxygen::FetchConsumer {
public:
  ResponseWriter(
      std::weak_ptr<FabricRequests> owner,
      PeerKey key,
      uint64_t transaction,
      uint64_t version,
      uint8_t priority,
      moxygen::GroupOrder groupOrder
  )
      : owner_(std::move(owner)), key_(key), transaction_(transaction), version_(version),
        priority_(priority), writer_(version) {
    writer_.setFetchGroupOrder(groupOrder);
    (void)writer_.writeFetchHeader(buf_, moxygen::RequestID(transaction));
  }

  bool done() const { return done_; }

  folly::Expected<folly::Unit, moxygen::MoQPublishError> object(
      uint64_t groupID,
      uint64_t subgroupID,
      uint64_t objectID,
      moxygen::Payload payload,
      moxygen::Extensions extensions,
      bool finFetch,
      bool forwardingPreferenceIsDatagram
  ) override {
    if (done_ || remaining_) {
      return folly::makeUnexpected(cancelled("moq-fabric FETCH response ended"));
    }
    const uint64_t length = payload ? payload->computeChainDataLength() : 0;
    moxygen::ObjectHeader header(
        groupID,
        subgroupID,
        objectID,
        moxygen::kDefaultPriority,
        length,
        std::move(extensions)
    );
    header.forwardingPreferenceIsDatagram = forwardingPreferenceIsDatagram;
    (void)writer_.writeStreamObject(
        buf_,
        moxygen::StreamType::FETCH_HEADER,
        header,
        std::move(payload),
        forwardingPreferenceIsDatagram
    );
    return flush(finFetch);
  }

  folly::Expected<folly::Unit, moxygen::MoQPublishError> beginObject(
      uint64_t groupID,
      uint64_t subgroupID,
      uint64_t objectID,
      uint64_t length,
      moxygen::Payload initialPayload,
      moxygen::Extensions extensions
  ) override {
    const uint64_t initial = initialPayload ? initialPayload->computeChainDataLength() : 0;
    if (done_ || remaining_ || initial > length) {
      return folly::makeUnexpected(cancelled("moq-fabric FETCH response ended"));
    }
    remaining_ = length - initial;
    moxygen::ObjectHeader header(
        groupID,
        subgroupID,
        objectID,
        moxygen::kDefaultPriority,
        length,
        std::move(extensions)
    );
    (void)writer_.writeStreamObject(
        buf_,
        moxygen::StreamType::FETCH_HEADER,
        header,
        std::move(initialPayload)
    );
    if (*remaining_ == 0) {
      remaining_.reset();
    }
    return flush(false);
  }

  folly::Expected<moxygen::ObjectPublishStatus, moxygen::MoQPublishError>
  objectPayload(moxygen::Payload payload, bool finFetch) override {
    const uint64_t length = payload ? payload->computeChainDataLength() : 0;
    if (done_ || !remaining_ || length > *remaining_) {
      return folly::makeUnexpected(cancelled("moq-fabric FETCH response ended"));
    }
    *remaining_ -= length;
    const bool complete = *remaining_ == 0;
    if (complete) {
      remaining_.reset();
    }
    buf_.append(std::move(payload));
    auto written = flush(finFetch && complete);
    if (written.hasError()) {
      return folly::makeUnexpected(std::move(written.error()));
    }
    return complete ? moxygen::ObjectPublishStatus::DONE
                    : moxygen::ObjectPublishStatus::IN_PROGRESS;
  }

  // A FETCH response leaves an end of group out, as MoQSession does.
  folly::Expected<folly::Unit, moxygen::MoQPublishError>
  endOfGroup(uint64_t /*groupID*/, uint64_t /*subgroupID*/, uint64_t /*objectID*/, bool finFetch)
      override {
    return finFetch ? endOfFetch() : folly::unit;
  }
  folly::Expected<folly::Unit, moxygen::MoQPublishError>
  endOfTrackAndGroup(uint64_t /*groupID*/, uint64_t /*subgroupID*/, uint64_t /*objectID*/)
      override {
    return endOfFetch();
  }
  folly::Expected<folly::Unit, moxygen::MoQPublishError> endOfFetch() override {
    if (done_ || remaining_) {
      return folly::makeUnexpected(cancelled("moq-fabric FETCH response ended"));
    }
    return flush(true);
  }

  void reset(moxygen::ResetStreamErrorCode /*error*/) override {
    if (auto owner = owner_.lock(); owner && !done_) {
      owner->abandonResponse(*this, true);
    }
    done_ = true;
  }

  folly::Expected<folly::SemiFuture<uint64_t>, moxygen::MoQPublishError>
  awaitReadyToConsume() override {
    auto owner = owner_.lock();
    if (!owner || done_) {
      return folly::makeUnexpected(cancelled("moq-fabric FETCH response ended"));
    }
    return owner->awaitWritable();
  }

private:
  friend class FabricRequests;

  folly::Expected<folly::Unit, moxygen::MoQPublishError> flush(bool fin) {
    auto owner = owner_.lock();
    if (!owner || done_) {
      return folly::makeUnexpected(cancelled("moq-fabric FETCH response ended"));
    }
    return owner->writeResponse(*this, fin);
  }

  std::weak_ptr<FabricRequests> owner_;
  const PeerKey key_;
  const uint64_t transaction_;
  const uint64_t version_;
  const uint8_t priority_;
  moxygen::MoQFrameWriter writer_;
  folly::IOBufQueue buf_{folly::IOBufQueue::cacheChainLength()};
  std::optional<uint64_t> handle_;
  // The bytes of the current object that are still to come.
  std::optional<uint64_t> remaining_;
  bool done_{false};
};

// The requester's handle on a FETCH a peer answered. The relay can call it on any executor.
class FabricRequests::RemoteFetchHandle : public moxygen::Publisher::FetchHandle {
public:
  RemoteFetchHandle(
      moxygen::FetchOk ok,
      std::weak_ptr<FabricRequests> owner,
      PeerKey key,
      uint64_t transaction
  )
      : FetchHandle(std::move(ok)), owner_(std::move(owner)), key_(key), transaction_(transaction) {
  }

  void fetchCancel(moxygen::ResetStreamErrorCode /*code*/) override {
    if (auto owner = owner_.lock()) {
      owner->exec_->add([weak = owner_, key = key_, transaction = transaction_] {
        if (auto self = weak.lock()) {
          self->cancelRequest(key, transaction);
        }
      });
    }
  }

  folly::coro::Task<RequestUpdateResult> requestUpdate(moxygen::RequestUpdate update) override {
    co_return folly::makeUnexpected(moxygen::RequestError{
        update.requestID,
        moxygen::RequestErrorCode::NOT_SUPPORTED,
        "moq-fabric FETCH takes no REQUEST_UPDATE"
    });
  }

private:
  std::weak_ptr<FabricRequests> owner_;
  const PeerKey key_;
  const uint64_t transaction_;
};

FabricRequests::FabricRequests(
    std::weak_ptr<FabricChannelIo> io,
    std::weak_ptr<FabricRequestServer> server,
    std::shared_ptr<folly::Executor> exec,
    uint64_t requestVersion,
    std::chrono::milliseconds replyTimeout,
    size_t maxHeldBytes
)
    : io_(std::move(io)), server_(std::move(server)), exec_(std::move(exec)),
      requestVersion_(requestVersion), replyTimeout_(replyTimeout), maxHeldBytes_(maxHeldBytes) {}

FabricRequests::~FabricRequests() = default;

size_t FabricRequests::pendingCount() const {
  size_t count = 0;
  for (const auto& [_, peer] : peers_) {
    count += peer.pending.size();
  }
  return count;
}

size_t FabricRequests::servingCount() const {
  size_t count = 0;
  for (const auto& [_, peer] : peers_) {
    count += peer.serving.size() + peer.statusing.size();
  }
  return count;
}

FabricRequests::Peer* FabricRequests::findPeer(const PeerKey& key) {
  auto it = peers_.find(key);
  return it == peers_.end() ? nullptr : &it->second;
}

FabricRequests::Pending* FabricRequests::findPending(const PeerKey& key, uint64_t transaction) {
  auto* peer = findPeer(key);
  if (!peer) {
    return nullptr;
  }
  auto it = peer->pending.find(transaction);
  return it == peer->pending.end() ? nullptr : &it->second;
}

FabricRequests::Serving* FabricRequests::findServing(const PeerKey& key, uint64_t transaction) {
  auto* peer = findPeer(key);
  if (!peer) {
    return nullptr;
  }
  auto it = peer->serving.find(transaction);
  return it == peer->serving.end() ? nullptr : &it->second;
}

bool FabricRequests::ensureOutbound(const PeerKey& key, Peer& peer) {
  if (peer.outHandle) {
    return true;
  }
  auto io = io_.lock();
  if (!io) {
    return false;
  }
  // A node that answers a peer's channel first writes in the peer's draft.
  peer.outVersion = peer.inChannel ? peer.inVersion : requestVersion_;
  peer.outConfirmed = false;
  const auto handle =
      io->openChannel(key.node, moq::fabric::DataType::kControlSignaling, kControlPriority);
  peer.outHandle = handle;
  controlHandles_.insert_or_assign(handle, key);
  const FabricChannelPreamble preamble{
      .kind = FabricChannelPreamble::Kind::kControl,
      .scope = key.scope,
      .moqtVersion = peer.outVersion
  };
  io->sendChannel(handle, std::make_shared<const std::vector<uint8_t>>(preamble.encode()));
  XLOG(DBG1) << "moq-fabric opened a control channel to node " << key.node << " scope " << key.scope
             << " in MoQT draft " << moxygen::getDraftMajorVersion(peer.outVersion);
  return true;
}

bool FabricRequests::sendControl(
    const PeerKey& key,
    uint64_t transaction,
    FabricControlFrame::Type type,
    std::unique_ptr<folly::IOBuf> payload
) {
  auto* peer = findPeer(key);
  auto io = io_.lock();
  if (!peer || !io || !ensureOutbound(key, *peer)) {
    return false;
  }
  FabricControlFrame frame{.transaction = transaction, .type = type};
  frame.payload = toBytes(std::move(payload));
  io->sendChannel(*peer->outHandle, std::make_shared<const std::vector<uint8_t>>(frame.encode()));
  return true;
}

void FabricRequests::sendFetchReply(
    const PeerKey& key,
    uint64_t transaction,
    const moxygen::FetchOk& ok
) {
  auto* peer = findPeer(key);
  if (!peer || !ensureOutbound(key, *peer)) {
    return;
  }
  moxygen::MoQFrameWriter writer(peer->outVersion);
  folly::IOBufQueue buf{folly::IOBufQueue::cacheChainLength()};
  if (writer.writeFetchOk(buf, ok).hasError()) {
    XLOG(ERR) << "moq-fabric could not encode a FETCH_OK for node " << key.node;
    sendErrorReply(
        key,
        transaction,
        moxygen::RequestError{
            ok.requestID,
            moxygen::RequestErrorCode::INTERNAL_ERROR,
            "moq-fabric could not encode FETCH_OK"
        }
    );
    return;
  }
  sendControl(key, transaction, FabricControlFrame::Type::kReply, buf.move());
}

void FabricRequests::sendTrackStatusReply(
    const PeerKey& key,
    uint64_t transaction,
    const moxygen::TrackStatusOk& ok
) {
  auto* peer = findPeer(key);
  if (!peer || !ensureOutbound(key, *peer)) {
    return;
  }
  moxygen::MoQFrameWriter writer(peer->outVersion);
  folly::IOBufQueue buf{folly::IOBufQueue::cacheChainLength()};
  if (writer.writeTrackStatusOk(buf, ok).hasError()) {
    XLOG(ERR) << "moq-fabric could not encode a TRACK_STATUS_OK for node " << key.node;
    sendErrorReply(
        key,
        transaction,
        moxygen::RequestError{
            ok.requestID,
            moxygen::RequestErrorCode::INTERNAL_ERROR,
            "moq-fabric could not encode TRACK_STATUS_OK"
        }
    );
    return;
  }
  sendControl(key, transaction, FabricControlFrame::Type::kReply, buf.move());
}

void FabricRequests::sendErrorReply(
    const PeerKey& key,
    uint64_t transaction,
    const moxygen::RequestError& error
) {
  auto* peer = findPeer(key);
  if (!peer || !ensureOutbound(key, *peer)) {
    return;
  }
  moxygen::MoQFrameWriter writer(peer->outVersion);
  folly::IOBufQueue buf{folly::IOBufQueue::cacheChainLength()};
  auto sent = error;
  // REDIRECT needs a target this node does not have.
  if (sent.errorCode == moxygen::RequestErrorCode::REDIRECT) {
    sent.errorCode = moxygen::RequestErrorCode::INTERNAL_ERROR;
    sent.redirect.reset();
  }
  if (writer.writeRequestError(buf, sent, moxygen::FrameType::REQUEST_ERROR).hasError()) {
    XLOG(ERR) << "moq-fabric could not encode a REQUEST_ERROR for node " << key.node;
    resetPeer(key, "could not encode a reply");
    return;
  }
  sendControl(key, transaction, FabricControlFrame::Type::kReply, buf.move());
}

void FabricRequests::stopInbound(uint64_t channelId) {
  if (auto io = io_.lock()) {
    io->stopInboundChannel(channelId);
  }
}

void FabricRequests::resetPeer(const PeerKey& key, std::string_view reason) {
  auto it = peers_.find(key);
  if (it == peers_.end()) {
    return;
  }
  // Out of the map first: the promises and consumers below can start a new request.
  Peer peer = std::move(it->second);
  peers_.erase(it);
  XLOG(DBG1) << "moq-fabric closed the control channels with node " << key.node << " scope "
             << key.scope << ": " << reason;
  auto io = io_.lock();
  if (peer.outHandle) {
    controlHandles_.erase(*peer.outHandle);
    if (io) {
      io->closeChannel(*peer.outHandle, false);
    }
  }
  if (peer.inChannel) {
    routes_.erase(*peer.inChannel);
    stopInbound(*peer.inChannel);
  }
  for (auto& [transaction, serving] : peer.serving) {
    if (auto& writer = *serving.writer; writer.handle_) {
      responseHandles_.erase(*writer.handle_);
      if (io) {
        io->closeChannel(*writer.handle_, true);
      }
      writer.handle_.reset();
    }
    serving.writer->done_ = true;
    if (serving.handle) {
      serving.handle->fetchCancel(moxygen::ResetStreamErrorCode::SESSION_CLOSED);
    }
  }
  for (auto& [transaction, pending] : peer.pending) {
    if (pending.responseChannel && !pending.responseDone) {
      routes_.erase(*pending.responseChannel);
      stopInbound(*pending.responseChannel);
    }
    if (pending.promise) {
      pending.promise->setValue(Unanswered{
          .tryAnotherNode = !peer.outConfirmed,
          .reason = "moq-fabric control channel closed: " + std::string(reason)
      });
    } else if (!(pending.response && pending.response->finished())) {
      pending.consumer->reset(moxygen::ResetStreamErrorCode::SESSION_CLOSED);
    }
  }
}

void FabricRequests::eraseIfIdle(const PeerKey& key) {
  auto it = peers_.find(key);
  if (it != peers_.end() && !it->second.outHandle && !it->second.inChannel &&
      it->second.pending.empty() && it->second.serving.empty()) {
    peers_.erase(it);
  }
}

folly::coro::Future<FabricRequests::Outcome> FabricRequests::startRequest(
    const PeerKey& key,
    uint64_t transaction,
    std::unique_ptr<folly::IOBuf> message,
    Pending pending
) {
  auto [promise, future] = folly::coro::makePromiseContract<Outcome>();
  pending.promise.emplace(std::move(promise));
  peers_[key].pending.emplace(transaction, std::move(pending));
  sendControl(key, transaction, FabricControlFrame::Type::kRequest, std::move(message));
  return std::move(future);
}

folly::coro::Task<std::optional<FabricRequests::Outcome>>
FabricRequests::awaitReply(PeerKey key, uint64_t transaction, folly::coro::Future<Outcome> reply) {
  auto self = shared_from_this();
  auto timed = folly::coro::timeout(std::move(reply), replyTimeout_);
  auto outcome = co_await folly::coro::co_awaitTry(std::move(timed));
  if (outcome.hasValue()) {
    co_return std::move(outcome.value());
  }
  if (!outcome.exception().is_compatible_with<folly::FutureTimeout>()) {
    cancelRequest(key, transaction);
    co_return std::nullopt;
  }
  // The node took the request if anything came back from it: a reply on this control channel,
  // or the start of this FETCH's response.
  auto* peer = findPeer(key);
  auto* pending = findPending(key, transaction);
  const bool heard = (peer && peer->outConfirmed) || (pending && pending->response);
  XLOG(DBG1) << "moq-fabric request to node " << key.node << " got no reply in "
             << replyTimeout_.count() << "ms";
  cancelRequest(key, transaction);
  co_return Unanswered{
      .tryAnotherNode = !heard,
      .reason =
          "moq-fabric node did not reply within " + std::to_string(replyTimeout_.count()) + "ms"
  };
}

folly::coro::Task<std::optional<moxygen::Publisher::FetchResult>> FabricRequests::fetch(
    uint64_t node,
    uint64_t scope,
    moxygen::Fetch fetch,
    std::shared_ptr<moxygen::FetchConsumer> consumer
) {
  auto self = shared_from_this();
  const PeerKey key{node, scope};
  const auto requestID = fetch.requestID;
  auto& peer = peers_[key];
  if (!ensureOutbound(key, peer)) {
    eraseIfIdle(key);
    co_return std::nullopt;
  }
  const auto transaction = ++nextTransaction_;
  moxygen::MoQFrameWriter writer(peer.outVersion);
  folly::IOBufQueue buf{folly::IOBufQueue::cacheChainLength()};
  auto wire = fetch;
  wire.requestID = moxygen::RequestID(transaction);
  if (writer.writeFetch(buf, wire).hasError()) {
    co_return folly::makeUnexpected(moxygen::FetchError{
        requestID,
        moxygen::FetchErrorCode::INTERNAL_ERROR,
        "moq-fabric could not encode the FETCH"
    });
  }
  Pending pending;
  pending.consumer = std::move(consumer);
  pending.groupOrder = fetch.groupOrder;
  auto future = startRequest(key, transaction, buf.move(), std::move(pending));

  auto outcome = co_await awaitReply(key, transaction, std::move(future));
  if (!outcome) {
    co_return folly::makeUnexpected(moxygen::FetchError{
        requestID,
        moxygen::FetchErrorCode::CANCELLED,
        "moq-fabric FETCH cancelled"
    });
  }
  if (auto* unanswered = std::get_if<Unanswered>(&*outcome)) {
    if (unanswered->tryAnotherNode) {
      XLOG(DBG1) << "moq-fabric FETCH to node " << node << " not taken: " << unanswered->reason;
      co_return std::nullopt;
    }
    XLOG(DBG1) << "moq-fabric FETCH to node " << node << " failed: " << unanswered->reason;
    co_return folly::makeUnexpected(moxygen::FetchError{
        requestID,
        moxygen::FetchErrorCode::INTERNAL_ERROR,
        std::move(unanswered->reason)
    });
  }
  if (auto* error = std::get_if<moxygen::RequestError>(&*outcome)) {
    error->requestID = requestID;
    co_return folly::makeUnexpected(std::move(*error));
  }
  auto ok = std::get<moxygen::FetchOk>(std::move(*outcome));
  ok.requestID = requestID;
  co_return std::make_shared<RemoteFetchHandle>(std::move(ok), weak_from_this(), key, transaction);
}

folly::coro::Task<std::optional<moxygen::Publisher::TrackStatusResult>>
FabricRequests::trackStatus(uint64_t node, uint64_t scope, moxygen::TrackStatus trackStatus) {
  auto self = shared_from_this();
  const PeerKey key{node, scope};
  const auto requestID = trackStatus.requestID;
  auto& peer = peers_[key];
  if (!ensureOutbound(key, peer)) {
    eraseIfIdle(key);
    co_return std::nullopt;
  }
  const auto transaction = ++nextTransaction_;
  moxygen::MoQFrameWriter writer(peer.outVersion);
  folly::IOBufQueue buf{folly::IOBufQueue::cacheChainLength()};
  auto wire = std::move(trackStatus);
  wire.requestID = moxygen::RequestID(transaction);
  if (writer.writeTrackStatus(buf, wire).hasError()) {
    co_return folly::makeUnexpected(moxygen::TrackStatusError{
        requestID,
        moxygen::TrackStatusErrorCode::INTERNAL_ERROR,
        "moq-fabric could not encode the TRACK_STATUS"
    });
  }
  Pending pending;
  pending.trackStatus = true;
  auto future = startRequest(key, transaction, buf.move(), std::move(pending));

  auto outcome = co_await awaitReply(key, transaction, std::move(future));
  if (!outcome) {
    co_return folly::makeUnexpected(moxygen::TrackStatusError{
        requestID,
        moxygen::TrackStatusErrorCode::CANCELLED,
        "moq-fabric TRACK_STATUS cancelled"
    });
  }
  if (auto* unanswered = std::get_if<Unanswered>(&*outcome)) {
    if (unanswered->tryAnotherNode) {
      XLOG(DBG1) << "moq-fabric TRACK_STATUS to node " << node
                 << " not taken: " << unanswered->reason;
      co_return std::nullopt;
    }
    XLOG(DBG1) << "moq-fabric TRACK_STATUS to node " << node << " failed: " << unanswered->reason;
    co_return folly::makeUnexpected(moxygen::TrackStatusError{
        requestID,
        moxygen::TrackStatusErrorCode::INTERNAL_ERROR,
        std::move(unanswered->reason)
    });
  }
  if (auto* error = std::get_if<moxygen::RequestError>(&*outcome)) {
    error->requestID = requestID;
    co_return folly::makeUnexpected(std::move(*error));
  }
  auto ok = std::get<moxygen::TrackStatusOk>(std::move(*outcome));
  ok.requestID = requestID;
  co_return ok;
}

void FabricRequests::finishPending(const PeerKey& key, uint64_t transaction) {
  auto* peer = findPeer(key);
  if (!peer) {
    return;
  }
  auto it = peer->pending.find(transaction);
  if (it == peer->pending.end()) {
    return;
  }
  if (it->second.responseChannel && !it->second.responseDone) {
    routes_.erase(*it->second.responseChannel);
    stopInbound(*it->second.responseChannel);
  }
  peer->pending.erase(it);
}

void FabricRequests::cancelRequest(const PeerKey& key, uint64_t transaction) {
  if (!findPending(key, transaction)) {
    return;
  }
  finishPending(key, transaction);
  sendControl(key, transaction, FabricControlFrame::Type::kCancel, nullptr);
}

void FabricRequests::onChannelData(
    uint64_t node,
    uint64_t channelId,
    bool isNewChannel,
    std::shared_ptr<const std::vector<uint8_t>> data
) {
  if (auto r = routes_.find(channelId); r != routes_.end()) {
    if (!data || data->empty()) {
      return;
    }
    const auto route = r->second;
    if (route.control) {
      onControlData(route.key, channelId, data->data(), data->size());
    } else {
      onResponseData(route.key, route.transaction, data->data(), data->size());
    }
    return;
  }
  auto p = preambles_.find(channelId);
  if (p == preambles_.end()) {
    // The rest of a channel that was stopped or refused.
    if (!isNewChannel) {
      return;
    }
    p = preambles_.emplace(channelId, PendingChannel{node, {}}).first;
  }
  if (data) {
    p->second.bytes.insert(p->second.bytes.end(), data->begin(), data->end());
  }
  const auto decoded = decodeChannelPreamble(p->second.bytes.data(), p->second.bytes.size());
  if (decoded.status == DecodedChannelPreamble::Status::NeedMore) {
    return;
  }
  auto bytes = std::move(p->second.bytes);
  preambles_.erase(p);
  if (decoded.status == DecodedChannelPreamble::Status::Invalid) {
    XLOG(WARNING) << "moq-fabric stopped a channel from node " << node
                  << " with an unknown preamble";
    stopInbound(channelId);
    return;
  }
  const bool accepted = decoded.preamble.kind == FabricChannelPreamble::Kind::kControl
                            ? acceptControl(node, channelId, decoded.preamble)
                            : acceptResponse(node, channelId, decoded.preamble);
  if (!accepted) {
    stopInbound(channelId);
    return;
  }
  if (bytes.size() > decoded.length) {
    const PeerKey key{node, decoded.preamble.scope};
    if (decoded.preamble.kind == FabricChannelPreamble::Kind::kControl) {
      onControlData(key, channelId, bytes.data() + decoded.length, bytes.size() - decoded.length);
    } else {
      onResponseData(
          key,
          decoded.preamble.transaction,
          bytes.data() + decoded.length,
          bytes.size() - decoded.length
      );
    }
  }
}

bool FabricRequests::acceptControl(
    uint64_t node,
    uint64_t channelId,
    const FabricChannelPreamble& preamble
) {
  if (!moxygen::isSupportedVersion(preamble.moqtVersion)) {
    XLOG(WARNING) << "moq-fabric refused a control channel from node " << node
                  << " in unsupported MoQT draft "
                  << moxygen::getDraftMajorVersion(preamble.moqtVersion)
                  << "; this node supports drafts " << draftList();
    return false;
  }
  const PeerKey key{node, preamble.scope};
  // The channel carries replies to this node's requests, so it needs no service.
  auto* known = findPeer(key);
  const bool replies = known && known->outHandle;
  auto server = server_.lock();
  if (!replies && (!server || !server->servesScope(preamble.scope))) {
    XLOG(DBG1) << "moq-fabric refused a control channel from node " << node << " for scope "
               << preamble.scope << " with no service";
    return false;
  }
  auto& peer = peers_[key];
  if (peer.inChannel) {
    // The peer reopened before its close reached this node.
    routes_.erase(*peer.inChannel);
    stopInbound(*peer.inChannel);
  }
  peer.inChannel = channelId;
  peer.inVersion = preamble.moqtVersion;
  peer.inBuffer.clear();
  routes_.insert_or_assign(channelId, Route{.key = key, .control = true});
  XLOG(DBG1) << "moq-fabric accepted a control channel from node " << node << " scope "
             << preamble.scope << " in MoQT draft "
             << moxygen::getDraftMajorVersion(preamble.moqtVersion);
  return true;
}

bool FabricRequests::acceptResponse(
    uint64_t node,
    uint64_t channelId,
    const FabricChannelPreamble& preamble
) {
  const PeerKey key{node, preamble.scope};
  auto* pending = findPending(key, preamble.transaction);
  if (!pending || pending->trackStatus || pending->response ||
      !moxygen::isSupportedVersion(preamble.moqtVersion)) {
    XLOG(DBG1) << "moq-fabric stopped a FETCH response from node " << node
               << " with no request waiting for it";
    return false;
  }
  pending->response = std::make_unique<ResponseReader>(
      preamble.moqtVersion,
      preamble.transaction,
      pending->groupOrder,
      pending->consumer
  );
  pending->responseChannel = channelId;
  routes_.insert_or_assign(
      channelId,
      Route{.key = key, .control = false, .transaction = preamble.transaction}
  );
  return true;
}

void FabricRequests::onControlData(
    const PeerKey& key,
    uint64_t channelId,
    const uint8_t* data,
    size_t size
) {
  auto* peer = findPeer(key);
  if (!peer || peer->inChannel != channelId) {
    return;
  }
  peer->inBuffer.insert(peer->inBuffer.end(), data, data + size);
  size_t offset = 0;
  while (true) {
    peer = findPeer(key);
    if (!peer || peer->inChannel != channelId) {
      return;
    }
    auto& buffer = peer->inBuffer;
    auto decoded = decodeControlFrame(buffer.data() + offset, buffer.size() - offset);
    if (decoded.status == DecodedControlFrame::Status::NeedMore) {
      buffer.erase(buffer.begin(), buffer.begin() + static_cast<ptrdiff_t>(offset));
      return;
    }
    if (decoded.status == DecodedControlFrame::Status::Invalid) {
      XLOG(WARNING) << "moq-fabric got a malformed control frame from node " << key.node;
      resetPeer(key, "malformed control frame");
      return;
    }
    offset += decoded.length;
    if (!onControlFrame(key, std::move(decoded.frame))) {
      return;
    }
  }
}

bool FabricRequests::onControlFrame(const PeerKey& key, FabricControlFrame frame) {
  auto payload = folly::IOBuf::copyBuffer(frame.payload.data(), frame.payload.size());
  switch (frame.type) {
  case FabricControlFrame::Type::kRequest:
    return onRequest(key, frame.transaction, std::move(payload));
  case FabricControlFrame::Type::kReply:
    onReply(key, frame.transaction, std::move(payload));
    return true;
  case FabricControlFrame::Type::kCancel:
    onCancel(key, frame.transaction);
    return true;
  case FabricControlFrame::Type::kAbandon:
    onAbandon(key, frame.transaction);
    return true;
  }
  return true;
}

bool FabricRequests::onRequest(
    const PeerKey& key,
    uint64_t transaction,
    std::unique_ptr<folly::IOBuf> payload
) {
  auto* peer = findPeer(key);
  if (!peer || peer->serving.contains(transaction) || peer->statusing.contains(transaction)) {
    XLOG(WARNING) << "moq-fabric got a request with a transaction in use from node " << key.node;
    resetPeer(key, "transaction in use");
    return false;
  }
  auto message = MessageParser::parse(
      peer->inVersion,
      std::move(payload),
      {moxygen::FrameType::FETCH, moxygen::FrameType::TRACK_STATUS}
  );
  if (auto* trackStatus = std::get_if<moxygen::TrackStatus>(&message)) {
    serveTrackStatus(key, transaction, std::move(*trackStatus));
    return true;
  }
  auto* fetch = std::get_if<moxygen::Fetch>(&message);
  if (!fetch) {
    XLOG(WARNING) << "moq-fabric got a malformed request from node " << key.node;
    resetPeer(key, "malformed request");
    return false;
  }
  if (std::holds_alternative<moxygen::JoiningFetch>(fetch->args)) {
    sendErrorReply(
        key,
        transaction,
        moxygen::RequestError{
            fetch->requestID,
            moxygen::RequestErrorCode::NOT_SUPPORTED,
            "moq-fabric serves standalone FETCH only"
        }
    );
    return findPeer(key) != nullptr;
  }
  serveFetch(key, transaction, std::move(*fetch));
  return findPeer(key) != nullptr;
}

void FabricRequests::onReply(
    const PeerKey& key,
    uint64_t transaction,
    std::unique_ptr<folly::IOBuf> payload
) {
  auto* peer = findPeer(key);
  if (!peer) {
    return;
  }
  auto it = peer->pending.find(transaction);
  if (it == peer->pending.end() || !it->second.promise) {
    // A reply to a request that was cancelled.
    return;
  }
  peer->outConfirmed = true;
  auto& pending = it->second;
  auto message = MessageParser::parse(
      peer->inVersion,
      std::move(payload),
      std::vector<moxygen::FrameType>{},
      moxygen::RequestID(transaction),
      pending.trackStatus ? moxygen::FrameType::REQUEST_OK : moxygen::FrameType::FETCH_OK
  );
  auto promise = std::move(*pending.promise);
  pending.promise.reset();
  if (auto* ok = std::get_if<moxygen::FetchOk>(&message)) {
    promise.setValue(std::move(*ok));
    // A response the consumer has not taken yet stays until it does.
    if (pending.responseDone && !(pending.response && pending.response->blocked())) {
      finishPending(key, transaction);
    }
    return;
  }
  if (auto* ok = std::get_if<moxygen::RequestOk>(&message)) {
    promise.setValue(ok->toTrackStatusOk());
  } else if (auto* error = std::get_if<moxygen::RequestError>(&message)) {
    promise.setValue(std::move(*error));
  } else {
    XLOG(WARNING) << "moq-fabric got a malformed reply from node " << key.node;
    promise.setValue(Unanswered{.reason = "moq-fabric got a malformed reply"});
    sendControl(key, transaction, FabricControlFrame::Type::kCancel, nullptr);
  }
  finishPending(key, transaction);
}

void FabricRequests::onCancel(const PeerKey& key, uint64_t transaction) {
  if (auto* peer = findPeer(key); peer && peer->statusing.erase(transaction) > 0) {
    // The relay's answer to the TRACK_STATUS is dropped.
    return;
  }
  auto* serving = findServing(key, transaction);
  if (!serving) {
    return;
  }
  if (serving->writer->handle_) {
    responseHandles_.erase(*serving->writer->handle_);
    if (auto io = io_.lock()) {
      io->closeChannel(*serving->writer->handle_, true);
    }
    serving->writer->handle_.reset();
  }
  serving->writer->done_ = true;
  auto handle = std::move(serving->handle);
  findPeer(key)->serving.erase(transaction);
  // A FETCH the relay has not answered yet is cancelled when it does.
  if (handle) {
    handle->fetchCancel(moxygen::ResetStreamErrorCode::CANCELLED);
  }
}

void FabricRequests::onAbandon(const PeerKey& key, uint64_t transaction) {
  auto* pending = findPending(key, transaction);
  if (!pending) {
    return;
  }
  if (pending->promise) {
    auto promise = std::move(*pending->promise);
    pending->promise.reset();
    promise.setValue(Unanswered{.reason = "moq-fabric node abandoned the FETCH"});
  } else if (!pending->response || !pending->response->finished()) {
    pending->consumer->reset(moxygen::ResetStreamErrorCode::INTERNAL_ERROR);
  }
  finishPending(key, transaction);
}

void FabricRequests::onResponseData(
    const PeerKey& key,
    uint64_t transaction,
    const uint8_t* data,
    size_t size
) {
  auto* pending = findPending(key, transaction);
  if (!pending || !pending->response) {
    return;
  }
  const auto ingested = pending->response->ingest(folly::IOBuf::copyBuffer(data, size), false);
  afterIngest(key, transaction, ingested);
}

void FabricRequests::afterIngest(const PeerKey& key, uint64_t transaction, Ingest ingested) {
  auto* pending = findPending(key, transaction);
  if (!pending || !pending->response) {
    return;
  }
  auto& reader = *pending->response;
  switch (ingested) {
  case Ingest::kFailed:
    if (reader.malformed()) {
      XLOG(WARNING) << "moq-fabric got a malformed FETCH response from node " << key.node;
      failResponse(
          key,
          transaction,
          "moq-fabric FETCH response failed",
          moxygen::ResetStreamErrorCode::INTERNAL_ERROR
      );
    } else {
      // The consumer refused the call and ended itself.
      failResponse(key, transaction, "moq-fabric FETCH response failed", std::nullopt);
    }
    return;
  case Ingest::kBlocked:
    if (reader.heldBytes() > maxHeldBytes_) {
      // A node channel cannot pause, so this is where backpressure ends.
      XLOG(DBG1) << "moq-fabric reset a FETCH from node " << key.node << " whose consumer stayed "
                 << "blocked past " << maxHeldBytes_ << " bytes";
      failResponse(
          key,
          transaction,
          "moq-fabric FETCH consumer could not keep up",
          moxygen::ResetStreamErrorCode::CANCELLED
      );
      return;
    }
    if (!pending->awaitingReady) {
      awaitConsumer(key, transaction, *pending);
    }
    return;
  case Ingest::kOk:
    break;
  }
  if (!pending->responseDone) {
    return;
  }
  if (!reader.finished()) {
    pending->consumer->reset(moxygen::ResetStreamErrorCode::MALFORMED_TRACK);
  }
  if (!pending->promise) {
    finishPending(key, transaction);
  }
}

void FabricRequests::awaitConsumer(const PeerKey& key, uint64_t transaction, Pending& pending) {
  auto ready = pending.consumer->awaitReadyToConsume();
  if (ready.hasError()) {
    failResponse(
        key,
        transaction,
        "moq-fabric FETCH consumer could not wait",
        moxygen::ResetStreamErrorCode::CANCELLED
    );
    return;
  }
  pending.awaitingReady = true;
  std::move(ready.value())
      .via(folly::getKeepAliveToken(exec_.get()))
      .thenTry([weak = weak_from_this(), key, transaction](folly::Try<uint64_t>&& readiness) {
        if (auto self = weak.lock()) {
          self->onConsumerReady(key, transaction, readiness.hasException());
        }
      });
}

void FabricRequests::onConsumerReady(const PeerKey& key, uint64_t transaction, bool failed) {
  // The FETCH may have ended while the consumer was blocked.
  auto* pending = findPending(key, transaction);
  if (!pending || !pending->response || !pending->awaitingReady) {
    return;
  }
  pending->awaitingReady = false;
  if (failed) {
    failResponse(
        key,
        transaction,
        "moq-fabric FETCH consumer could not wait",
        moxygen::ResetStreamErrorCode::CANCELLED
    );
    return;
  }
  const auto ingested = pending->response->resume();
  afterIngest(key, transaction, ingested);
}

void FabricRequests::failResponse(
    const PeerKey& key,
    uint64_t transaction,
    std::string reason,
    std::optional<moxygen::ResetStreamErrorCode> reset
) {
  auto* pending = findPending(key, transaction);
  if (!pending) {
    return;
  }
  if (reset) {
    pending->consumer->reset(*reset);
  }
  if (pending->promise) {
    auto promise = std::move(*pending->promise);
    pending->promise.reset();
    promise.setValue(Unanswered{.reason = std::move(reason)});
  }
  cancelRequest(key, transaction);
}

void FabricRequests::onResponseClosed(const PeerKey& key, uint64_t transaction, bool reset) {
  auto* pending = findPending(key, transaction);
  if (!pending || !pending->response) {
    return;
  }
  pending->responseDone = true;
  if (reset) {
    if (!pending->response->finished()) {
      pending->consumer->reset(moxygen::ResetStreamErrorCode::INTERNAL_ERROR);
    }
    if (!pending->promise) {
      finishPending(key, transaction);
    }
    return;
  }
  const auto ingested = pending->response->ingest(folly::IOBuf::create(0), true);
  afterIngest(key, transaction, ingested);
}

void FabricRequests::onInboundClosed(uint64_t channelId, bool reset) {
  preambles_.erase(channelId);
  auto r = routes_.find(channelId);
  if (r == routes_.end()) {
    return;
  }
  const auto route = r->second;
  routes_.erase(r);
  if (route.control) {
    if (auto* peer = findPeer(route.key); peer && peer->inChannel == channelId) {
      peer->inChannel.reset();
      resetPeer(route.key, "the peer closed its control channel");
    }
    return;
  }
  onResponseClosed(route.key, route.transaction, reset);
}

void FabricRequests::onOutboundClosed(uint64_t /*node*/, uint64_t handle) {
  if (auto c = controlHandles_.find(handle); c != controlHandles_.end()) {
    const auto key = c->second;
    controlHandles_.erase(c);
    if (auto* peer = findPeer(key); peer && peer->outHandle == handle) {
      peer->outHandle.reset();
      resetPeer(key, "this node's control channel was stopped or lost");
    }
    return;
  }
  auto r = responseHandles_.find(handle);
  if (r == responseHandles_.end()) {
    return;
  }
  const auto ref = r->second;
  responseHandles_.erase(r);
  auto* serving = findServing(ref.key, ref.transaction);
  if (!serving) {
    return;
  }
  serving->writer->handle_.reset();
  serving->writer->done_ = true;
  auto handleToCancel = std::move(serving->handle);
  findPeer(ref.key)->serving.erase(ref.transaction);
  if (handleToCancel) {
    handleToCancel->fetchCancel(moxygen::ResetStreamErrorCode::CANCELLED);
  }
}

void FabricRequests::onChannelsWritable() {
  auto waiters = std::move(writableWaiters_);
  writableWaiters_.clear();
  for (auto& waiter : waiters) {
    waiter.setValue(0);
  }
}

folly::Expected<folly::SemiFuture<uint64_t>, moxygen::MoQPublishError>
FabricRequests::awaitWritable() {
  auto io = io_.lock();
  if (!io) {
    return folly::makeUnexpected(cancelled("moq-fabric is not running"));
  }
  if (io->channelsWritable()) {
    return folly::makeSemiFuture<uint64_t>(0);
  }
  auto [promise, future] = folly::makePromiseContract<uint64_t>();
  writableWaiters_.push_back(std::move(promise));
  return std::move(future);
}

void FabricRequests::closeScope(uint64_t scope) {
  std::vector<PeerKey> keys;
  for (const auto& [key, _] : peers_) {
    if (key.scope == scope) {
      keys.push_back(key);
    }
  }
  for (const auto& key : keys) {
    resetPeer(key, "the service stopped");
  }
}

void FabricRequests::closeAll() {
  std::vector<PeerKey> keys;
  keys.reserve(peers_.size());
  for (const auto& [key, _] : peers_) {
    keys.push_back(key);
  }
  for (const auto& key : keys) {
    resetPeer(key, "moq-fabric stopped");
  }
  for (const auto& [channelId, _] : preambles_) {
    stopInbound(channelId);
  }
  preambles_.clear();
  onChannelsWritable();
}

void FabricRequests::serveFetch(const PeerKey& key, uint64_t transaction, moxygen::Fetch fetch) {
  auto* peer = findPeer(key);
  if (!peer || !ensureOutbound(key, *peer)) {
    return;
  }
  auto writer = std::make_shared<ResponseWriter>(
      weak_from_this(),
      key,
      transaction,
      peer->outVersion,
      fetch.priority,
      fetch.groupOrder
  );
  peer->serving[transaction].writer = writer;
  folly::coro::co_withExecutor(
      folly::getKeepAliveToken(exec_.get()),
      runServeFetch(key, transaction, std::move(fetch), std::move(writer))
  )
      .start();
}

void FabricRequests::serveTrackStatus(
    const PeerKey& key,
    uint64_t transaction,
    moxygen::TrackStatus trackStatus
) {
  auto* peer = findPeer(key);
  if (!peer || !ensureOutbound(key, *peer)) {
    return;
  }
  peer->statusing.insert(transaction);
  folly::coro::co_withExecutor(
      folly::getKeepAliveToken(exec_.get()),
      runServeTrackStatus(key, transaction, std::move(trackStatus))
  )
      .start();
}

folly::coro::Task<void> FabricRequests::runServeTrackStatus(
    PeerKey key,
    uint64_t transaction,
    moxygen::TrackStatus trackStatus
) {
  auto self = shared_from_this();
  const auto wireID = trackStatus.requestID;
  trackStatus.requestID = moxygen::RequestID(++nextServingId_);
  moxygen::Publisher::TrackStatusResult result = folly::makeUnexpected(moxygen::TrackStatusError{
      wireID,
      moxygen::TrackStatusErrorCode::INTERNAL_ERROR,
      "moq-fabric node is stopping"
  });
  if (auto server = server_.lock()) {
    result = co_await server->serveTrackStatus(key.scope, std::move(trackStatus));
  }
  auto* peer = findPeer(key);
  if (!peer || peer->statusing.erase(transaction) == 0) {
    // The control channels closed while the relay worked on it.
    co_return;
  }
  if (result.hasError()) {
    auto error = std::move(result.error());
    error.requestID = wireID;
    sendErrorReply(key, transaction, error);
    co_return;
  }
  auto ok = std::move(result.value());
  ok.requestID = wireID;
  sendTrackStatusReply(key, transaction, ok);
}

folly::coro::Task<void> FabricRequests::runServeFetch(
    PeerKey key,
    uint64_t transaction,
    moxygen::Fetch fetch,
    std::shared_ptr<ResponseWriter> writer
) {
  auto self = shared_from_this();
  const auto wireID = fetch.requestID;
  // The relay sees one participant for every peer, so the id is unique across them.
  fetch.requestID = moxygen::RequestID(++nextServingId_);
  moxygen::Publisher::FetchResult result = folly::makeUnexpected(moxygen::FetchError{
      wireID,
      moxygen::FetchErrorCode::INTERNAL_ERROR,
      "moq-fabric node is stopping"
  });
  if (auto server = server_.lock()) {
    // A named copy: GCC mishandles copies made inside a co_await expression.
    std::shared_ptr<moxygen::FetchConsumer> consumer = writer;
    result = co_await server->serveFetch(key.scope, std::move(fetch), std::move(consumer));
  }
  auto* serving = findServing(key, transaction);
  if (!serving || serving->writer != writer) {
    // Cancelled, or the control channels closed, while the relay worked on it.
    if (result.hasValue()) {
      result.value()->fetchCancel(moxygen::ResetStreamErrorCode::CANCELLED);
    }
    co_return;
  }
  if (result.hasError()) {
    auto error = std::move(result.error());
    error.requestID = wireID;
    abandonResponse(*writer, false);
    findPeer(key)->serving.erase(transaction);
    sendErrorReply(key, transaction, error);
    co_return;
  }
  auto ok = result.value()->fetchOk();
  ok.requestID = wireID;
  if (writer->done()) {
    findPeer(key)->serving.erase(transaction);
  } else {
    serving->handle = std::move(result.value());
  }
  sendFetchReply(key, transaction, ok);
}

folly::Expected<folly::Unit, moxygen::MoQPublishError>
FabricRequests::writeResponse(ResponseWriter& writer, bool fin) {
  auto io = io_.lock();
  if (!io || !findServing(writer.key_, writer.transaction_)) {
    writer.done_ = true;
    return folly::makeUnexpected(cancelled("moq-fabric FETCH response ended"));
  }
  if (!writer.handle_) {
    const auto handle =
        io->openChannel(writer.key_.node, moq::fabric::DataType::kFetchNewStream, writer.priority_);
    writer.handle_ = handle;
    responseHandles_.insert_or_assign(handle, ResponseRef{writer.key_, writer.transaction_});
    const FabricChannelPreamble preamble{
        .kind = FabricChannelPreamble::Kind::kFetchResponse,
        .scope = writer.key_.scope,
        .moqtVersion = writer.version_,
        .transaction = writer.transaction_
    };
    io->sendChannel(handle, withPrefix(preamble.encode(), writer.buf_.front()));
  } else if (!writer.buf_.empty()) {
    io->sendChannel(*writer.handle_, withPrefix({}, writer.buf_.front()));
  }
  writer.buf_.move();
  if (fin) {
    responseHandles_.erase(*writer.handle_);
    io->closeChannel(*writer.handle_, false);
    writer.handle_.reset();
    writer.done_ = true;
    onResponseWritten(writer.key_, writer.transaction_);
    return folly::unit;
  }
  if (!io->channelsWritable()) {
    return folly::makeUnexpected(
        moxygen::MoQPublishError(moxygen::MoQPublishError::BLOCKED, "moq-fabric channels blocked")
    );
  }
  return folly::unit;
}

void FabricRequests::abandonResponse(ResponseWriter& writer, bool announce) {
  if (writer.handle_) {
    responseHandles_.erase(*writer.handle_);
    if (auto io = io_.lock()) {
      io->closeChannel(*writer.handle_, true);
    }
    writer.handle_.reset();
  }
  writer.done_ = true;
  auto* serving = findServing(writer.key_, writer.transaction_);
  if (!serving || serving->writer.get() != &writer || !announce) {
    return;
  }
  // The relay reset the response. The requester learns it on the control channel too, since
  // a response channel that never opened cannot carry the reset.
  findPeer(writer.key_)->serving.erase(writer.transaction_);
  sendControl(writer.key_, writer.transaction_, FabricControlFrame::Type::kAbandon, nullptr);
}

void FabricRequests::onResponseWritten(const PeerKey& key, uint64_t transaction) {
  auto* serving = findServing(key, transaction);
  // Before the relay answers, runServeFetch erases it after the reply.
  if (serving && serving->handle) {
    findPeer(key)->serving.erase(transaction);
  }
}

} // namespace openmoq::moqx
