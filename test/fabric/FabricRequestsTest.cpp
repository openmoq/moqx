/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "fabric/FabricRequests.h"
#include "MoqxRelay.h"
#include "fabric/FabricBackend.h"
#include "relay/Participant.h"
#include "relay/PlainRouteCodec.h"

#include <folly/coro/Baton.h>
#include <folly/coro/BlockingWait.h>
#include <folly/coro/Task.h>
#include <folly/futures/Promise.h>
#include <folly/io/async/EventBase.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/test/Mocks.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace openmoq::moqx {
namespace {

using ::testing::_;
using ::testing::NiceMock;
using FetchAttempt = std::optional<moxygen::Publisher::FetchResult>;

TEST(FabricChannelPreamble, RoundTrips) {
  const FabricChannelPreamble preamble{
      .kind = FabricChannelPreamble::Kind::kFetchResponse,
      .scope = 300,
      .moqtVersion = moxygen::kVersionDraft22,
      .transaction = 1u << 20
  };
  auto bytes = preamble.encode();
  bytes.push_back(0xaa);
  const auto decoded = decodeChannelPreamble(bytes.data(), bytes.size());
  ASSERT_EQ(decoded.status, DecodedChannelPreamble::Status::Ok);
  EXPECT_EQ(decoded.preamble.kind, FabricChannelPreamble::Kind::kFetchResponse);
  EXPECT_EQ(decoded.preamble.scope, 300);
  EXPECT_EQ(decoded.preamble.moqtVersion, moxygen::kVersionDraft22);
  EXPECT_EQ(decoded.preamble.transaction, 1u << 20);
  EXPECT_EQ(decoded.length, bytes.size() - 1);
}

TEST(FabricChannelPreamble, ControlChannelHasNoTransaction) {
  const FabricChannelPreamble preamble{
      .kind = FabricChannelPreamble::Kind::kControl,
      .scope = 5,
      .moqtVersion = moxygen::kVersionDraft16,
      .transaction = 9
  };
  const auto bytes = preamble.encode();
  const auto decoded = decodeChannelPreamble(bytes.data(), bytes.size());
  ASSERT_EQ(decoded.status, DecodedChannelPreamble::Status::Ok);
  EXPECT_EQ(decoded.preamble.kind, FabricChannelPreamble::Kind::kControl);
  EXPECT_EQ(decoded.preamble.moqtVersion, moxygen::kVersionDraft16);
  EXPECT_EQ(decoded.preamble.transaction, 0);
  EXPECT_EQ(decoded.length, bytes.size());
}

TEST(FabricChannelPreamble, WaitsForTheWholePreamble) {
  const auto bytes =
      FabricChannelPreamble{
          .kind = FabricChannelPreamble::Kind::kFetchResponse,
          .scope = 1u << 16,
          .moqtVersion = kFabricRequestVersion,
          .transaction = 3
      }
          .encode();
  for (size_t size = 0; size < bytes.size(); ++size) {
    EXPECT_EQ(
        decodeChannelPreamble(bytes.data(), size).status,
        DecodedChannelPreamble::Status::NeedMore
    );
  }
  EXPECT_EQ(
      decodeChannelPreamble(bytes.data(), bytes.size()).status,
      DecodedChannelPreamble::Status::Ok
  );
}

TEST(FabricChannelPreamble, RejectsUnknownVersionAndKind) {
  auto bytes = FabricChannelPreamble{}.encode();
  bytes[0] = FabricChannelPreamble::kVersion + 1;
  EXPECT_EQ(decodeChannelPreamble(bytes.data(), 1).status, DecodedChannelPreamble::Status::Invalid);
  bytes = FabricChannelPreamble{}.encode();
  bytes[1] = 7;
  EXPECT_EQ(
      decodeChannelPreamble(bytes.data(), bytes.size()).status,
      DecodedChannelPreamble::Status::Invalid
  );
}

TEST(FabricControlFrame, RoundTripsAndWaitsForThePayload) {
  const FabricControlFrame frame{
      .transaction = 1u << 30,
      .type = FabricControlFrame::Type::kReply,
      .payload = {1, 2, 3, 4}
  };
  const auto bytes = frame.encode();
  for (size_t size = 0; size < bytes.size(); ++size) {
    EXPECT_EQ(decodeControlFrame(bytes.data(), size).status, DecodedControlFrame::Status::NeedMore);
  }
  const auto decoded = decodeControlFrame(bytes.data(), bytes.size());
  ASSERT_EQ(decoded.status, DecodedControlFrame::Status::Ok);
  EXPECT_EQ(decoded.frame.transaction, 1u << 30);
  EXPECT_EQ(decoded.frame.type, FabricControlFrame::Type::kReply);
  EXPECT_EQ(decoded.frame.payload, (std::vector<uint8_t>{1, 2, 3, 4}));
  EXPECT_EQ(decoded.length, bytes.size());
}

TEST(FabricControlFrame, RejectsUnknownTypeAndOversizedPayload) {
  auto bytes = FabricControlFrame{.type = FabricControlFrame::Type::kCancel}.encode();
  bytes[1] = 9;
  EXPECT_EQ(
      decodeControlFrame(bytes.data(), bytes.size()).status,
      DecodedControlFrame::Status::Invalid
  );
  // Transaction 0, type kRequest, then a 4-byte varint length over the cap.
  const std::vector<uint8_t> oversized{0, 0, 0x80, 0x10, 0x00, 0x00};
  EXPECT_EQ(
      decodeControlFrame(oversized.data(), oversized.size()).status,
      DecodedControlFrame::Status::Invalid
  );
}

TEST(FabricRequestVersion, IsTheNewestSupportedDraft) {
  for (const auto version : moxygen::kSupportedVersions) {
    EXPECT_LE(
        moxygen::getDraftMajorVersion(version),
        moxygen::getDraftMajorVersion(kFabricRequestVersion)
    );
  }
  EXPECT_TRUE(moxygen::isSupportedVersion(kFabricRequestVersion));
}

// Node channels between nodes on one EventBase. Each callback is queued, as moq-fabric's are.
class LoopbackFabric {
public:
  explicit LoopbackFabric(folly::EventBase& evb) : evb_(evb) {}

  class Node : public FabricChannelIo {
  public:
    Node(LoopbackFabric& fabric, uint64_t id) : fabric_(fabric), id_(id) {}

    uint64_t openChannel(uint64_t node, moq::fabric::DataType type, uint8_t priority) override {
      const auto handle = ++nextHandle_;
      const auto channelId = ++fabric_.nextChannelId_;
      fabric_.channels_[channelId] = Channel{id_, handle, node, true};
      handles_[handle] = channelId;
      opened.push_back(type);
      priorities.push_back(priority);
      return handle;
    }
    void sendChannel(uint64_t handle, std::shared_ptr<const std::vector<uint8_t>> bytes) override {
      auto h = handles_.find(handle);
      if (h == handles_.end()) {
        return;
      }
      const auto channelId = h->second;
      std::vector<std::shared_ptr<const std::vector<uint8_t>>> chunks;
      if (fabric_.oneByteChunks) {
        for (const auto byte : *bytes) {
          chunks.push_back(std::make_shared<const std::vector<uint8_t>>(1, byte));
        }
      } else {
        chunks.push_back(std::move(bytes));
      }
      for (auto& chunk : chunks) {
        fabric_.evb_.runInEventBaseThread([&fabric = fabric_, channelId, chunk = std::move(chunk)] {
          auto it = fabric.channels_.find(channelId);
          if (it == fabric.channels_.end()) {
            return;
          }
          auto& channel = it->second;
          fabric.node(channel.to)
              .requests
              ->onChannelData(channel.from, channelId, std::exchange(channel.isNew, false), chunk);
        });
      }
    }
    void closeChannel(uint64_t handle, bool reset) override {
      auto h = handles_.find(handle);
      if (h == handles_.end()) {
        return;
      }
      const auto channelId = h->second;
      handles_.erase(h);
      fabric_.evb_.runInEventBaseThread([&fabric = fabric_, channelId, reset] {
        auto it = fabric.channels_.find(channelId);
        if (it == fabric.channels_.end()) {
          return;
        }
        const auto to = it->second.to;
        fabric.channels_.erase(it);
        fabric.node(to).requests->onInboundClosed(channelId, reset);
      });
    }
    void stopInboundChannel(uint64_t channelId) override {
      fabric_.evb_.runInEventBaseThread([&fabric = fabric_, channelId, stopper = id_] {
        auto it = fabric.channels_.find(channelId);
        if (it == fabric.channels_.end()) {
          return;
        }
        const auto channel = it->second;
        fabric.channels_.erase(it);
        fabric.node(channel.from).requests->onOutboundClosed(stopper, channel.handle);
      });
    }
    bool channelsWritable() override { return writable; }

    size_t openedOf(moq::fabric::DataType type) const {
      return std::count(opened.begin(), opened.end(), type);
    }

    std::shared_ptr<FabricRequests> requests;
    std::vector<moq::fabric::DataType> opened;
    std::vector<uint8_t> priorities;
    bool writable{true};

  private:
    LoopbackFabric& fabric_;
    uint64_t id_;
    uint64_t nextHandle_{0};
    std::map<uint64_t, uint64_t> handles_;
  };

  std::shared_ptr<Node> addNode(uint64_t id) {
    auto node = std::make_shared<Node>(*this, id);
    nodes_[id] = node;
    return node;
  }
  Node& node(uint64_t id) { return *nodes_.at(id); }
  size_t openChannels() const { return channels_.size(); }

  // The peering session between the nodes drops: every channel ends at both nodes.
  void loseEveryChannel() {
    auto channels = std::move(channels_);
    channels_.clear();
    for (const auto& [channelId, channel] : channels) {
      node(channel.from).requests->onOutboundClosed(channel.to, channel.handle);
      node(channel.to).requests->onInboundClosed(channelId, true);
    }
  }

  // Delivers each sent byte as its own channel data callback.
  bool oneByteChunks{false};

private:
  struct Channel {
    uint64_t from{0};
    uint64_t handle{0};
    uint64_t to{0};
    bool isNew{true};
  };
  folly::EventBase& evb_;
  uint64_t nextChannelId_{0};
  std::map<uint64_t, Channel> channels_;
  std::map<uint64_t, std::shared_ptr<Node>> nodes_;
};

moxygen::FetchOk fetchOk(moxygen::RequestID requestID) {
  return moxygen::FetchOk{
      requestID,
      moxygen::GroupOrder::OldestFirst,
      0,
      moxygen::AbsoluteLocation{0, 3},
      {}
  };
}

// Answers each FETCH with three objects in group 0, and each TRACK_STATUS with their largest.
class ThreeObjectPublisher : public moxygen::Publisher {
public:
  folly::coro::Task<TrackStatusResult> trackStatus(moxygen::TrackStatus trackStatus) override {
    ++trackStatuses;
    moxygen::TrackStatusOk ok;
    ok.requestID = trackStatus.requestID;
    ok.largest = moxygen::AbsoluteLocation{0, 2};
    co_return ok;
  }

  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override {
    ++fetches;
    for (uint64_t id = 0; id < 3; ++id) {
      consumer->object(0, 0, id, folly::IOBuf::copyBuffer("object"));
    }
    consumer->endOfFetch();
    co_return std::make_shared<NiceMock<moxygen::MockFetchHandle>>(fetchOk(fetch.requestID));
  }

  int fetches{0};
  int trackStatuses{0};
};

// Answers each FETCH at once, then writes three objects in group 0, waiting each time the
// consumer reports it is blocked.
class PacedPublisher : public moxygen::Publisher {
public:
  explicit PacedPublisher(folly::Executor* exec) : exec_(exec) {}

  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override {
    folly::coro::co_withExecutor(exec_, write(std::move(consumer))).start();
    co_return std::make_shared<NiceMock<moxygen::MockFetchHandle>>(fetchOk(fetch.requestID));
  }

private:
  static folly::coro::Task<void> write(std::shared_ptr<moxygen::FetchConsumer> consumer) {
    for (uint64_t id = 0; id < 3; ++id) {
      auto written = consumer->object(0, 0, id, folly::IOBuf::copyBuffer("object"));
      if (written) {
        continue;
      }
      if (written.error().code != moxygen::MoQPublishError::BLOCKED) {
        co_return;
      }
      auto ready = consumer->awaitReadyToConsume();
      if (!ready) {
        co_return;
      }
      co_await std::move(*ready);
    }
    consumer->endOfFetch();
  }

  folly::Executor* exec_;
};

// Answers each FETCH with one object and keeps the response open until cancelled.
class OpenEndedPublisher : public moxygen::Publisher {
public:
  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override {
    consumer->object(0, 0, 0, folly::IOBuf::copyBuffer("object"));
    consumer_ = std::move(consumer);
    auto handle = std::make_shared<NiceMock<moxygen::MockFetchHandle>>(fetchOk(fetch.requestID));
    ON_CALL(*handle, fetchCancel(_)).WillByDefault([this](moxygen::ResetStreamErrorCode) {
      ++cancels;
    });
    co_return handle;
  }

  std::shared_ptr<moxygen::FetchConsumer> consumer_;
  int cancels{0};
};

// Answers each FETCH with count objects of size bytes in group 0 and keeps the response open
// until cancelled.
class ManyObjectPublisher : public moxygen::Publisher {
public:
  ManyObjectPublisher(uint64_t count, size_t size) : count_(count), size_(size) {}

  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override {
    for (uint64_t id = 0; id < count_; ++id) {
      consumer->object(0, 0, id, folly::IOBuf::copyBuffer(std::string(size_, 'x')));
    }
    consumer_ = std::move(consumer);
    auto handle = std::make_shared<NiceMock<moxygen::MockFetchHandle>>(fetchOk(fetch.requestID));
    ON_CALL(*handle, fetchCancel(_)).WillByDefault([this](moxygen::ResetStreamErrorCode) {
      ++cancels;
    });
    co_return handle;
  }

  std::shared_ptr<moxygen::FetchConsumer> consumer_;
  int cancels{0};

private:
  const uint64_t count_;
  const size_t size_;
};

// A requesting consumer that reports BLOCKED on its first object, or on every object, and is
// ready once the test sets ready.
struct BlockingConsumer {
  explicit BlockingConsumer(bool blockAlways)
      : mock(std::make_shared<NiceMock<moxygen::MockFetchConsumer>>()) {
    ON_CALL(*mock, object(_, _, _, _, _, _, _))
        .WillByDefault(
            [this, blockAlways](
                uint64_t,
                uint64_t,
                uint64_t objectID,
                moxygen::Payload,
                moxygen::Extensions,
                bool finFetch,
                bool
            ) -> folly::Expected<folly::Unit, moxygen::MoQPublishError> {
              ids.push_back(objectID);
              ended = ended || finFetch;
              if (blockAlways || ids.size() == 1) {
                return folly::makeUnexpected(
                    moxygen::MoQPublishError(moxygen::MoQPublishError::BLOCKED, "slow")
                );
              }
              return folly::unit;
            }
        );
    ON_CALL(*mock, endOfFetch())
        .WillByDefault([this]() -> folly::Expected<folly::Unit, moxygen::MoQPublishError> {
          ended = true;
          return folly::unit;
        });
    ON_CALL(*mock, reset(_)).WillByDefault([this](moxygen::ResetStreamErrorCode) { reset = true; });
    ON_CALL(*mock, awaitReadyToConsume())
        .WillByDefault(
            [this]() -> folly::Expected<folly::SemiFuture<uint64_t>, moxygen::MoQPublishError> {
              ++awaits;
              return ready.getSemiFuture();
            }
        );
  }

  std::shared_ptr<NiceMock<moxygen::MockFetchConsumer>> mock;
  folly::Promise<uint64_t> ready;
  std::vector<uint64_t> ids;
  bool ended{false};
  bool reset{false};
  int awaits{0};
};

// Answers each FETCH and TRACK_STATUS only once released.
class SlowPublisher : public moxygen::Publisher {
public:
  folly::coro::Task<TrackStatusResult> trackStatus(moxygen::TrackStatus trackStatus) override {
    ++trackStatuses;
    co_await release;
    moxygen::TrackStatusOk ok;
    ok.requestID = trackStatus.requestID;
    co_return ok;
  }

  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override {
    ++fetches;
    co_await release;
    consumer->endOfFetch();
    co_return std::make_shared<NiceMock<moxygen::MockFetchHandle>>(fetchOk(fetch.requestID));
  }

  folly::coro::Baton release;
  int fetches{0};
  int trackStatuses{0};
};

// Serves a peer's requests from the relay as a plain client would, in one scope.
class RelayServer : public FabricRequestServer {
public:
  RelayServer(std::shared_ptr<MoqxRelay> relay, folly::Executor* exec, uint64_t scope)
      : relay_(std::move(relay)), exec_(exec), scope_(scope) {}

  bool servesScope(uint64_t scope) const override { return scope == scope_; }
  folly::coro::Task<moxygen::Publisher::FetchResult> serveFetch(
      uint64_t /*scope*/,
      moxygen::Fetch fetch,
      std::shared_ptr<moxygen::FetchConsumer> consumer
  ) override {
    ParticipantScope participant(Participant(clientInfo(), nullptr, nullptr));
    co_return co_await relay_->fetch(std::move(fetch), std::move(consumer));
  }
  folly::coro::Task<moxygen::Publisher::TrackStatusResult>
  serveTrackStatus(uint64_t /*scope*/, moxygen::TrackStatus trackStatus) override {
    ParticipantScope participant(Participant(clientInfo(), nullptr, nullptr));
    co_return co_await relay_->trackStatus(std::move(trackStatus));
  }

private:
  std::shared_ptr<ParticipantInfo> clientInfo() const {
    auto info = std::make_shared<ParticipantInfo>();
    info->sessionId = makeSessionId();
    info->version = kFabricRequestVersion;
    info->executor = exec_;
    info->address = "test-peer";
    info->routing = plainRouting({});
    return info;
  }

  std::shared_ptr<MoqxRelay> relay_;
  folly::Executor* exec_;
  uint64_t scope_;
};

// Parameterized on the MoQT version the requesting node opens its control channel in.
class FabricRequestsTest : public ::testing::TestWithParam<uint64_t> {
protected:
  static constexpr uint64_t kClientNode = 1;
  static constexpr uint64_t kServerNode = 2;
  static constexpr uint64_t kScope = 7;

  void SetUp() override {
    exec_ = std::make_shared<moxygen::MoQFollyExecutorImpl>(&evb_);
    relay_ = std::make_shared<MoqxRelay>(MoqxRelay::Config{}, "fabric-requests", nullptr);
    relayServer_ = std::make_shared<RelayServer>(relay_, exec_.get(), kScope);
    client_ = fabric_.addNode(kClientNode);
    server_ = fabric_.addNode(kServerNode);
    client_->requests = std::make_shared<FabricRequests>(
        client_,
        std::weak_ptr<FabricRequestServer>(),
        exec_,
        GetParam()
    );
    server_->requests = std::make_shared<FabricRequests>(server_, relayServer_, exec_);
  }

  void TearDown() override {
    client_->requests->closeAll();
    server_->requests->closeAll();
    drain();
  }

  template <typename T> T run(folly::coro::Task<T> task) {
    auto future = folly::coro::co_withExecutor(exec_.get(), std::move(task)).start();
    // Bounded by time too: a reply timeout fires on the timekeeper's thread.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (int i = 0; !future.isReady() && (i < 10000 || std::chrono::steady_clock::now() < deadline);
         ++i) {
      evb_.loopOnce(EVLOOP_NONBLOCK);
    }
    EXPECT_TRUE(future.isReady());
    return std::move(future).get();
  }

  void useReplyTimeout(std::chrono::milliseconds timeout) {
    useLimits(timeout, kFabricMaxHeldBytes);
  }
  void useLimits(std::chrono::milliseconds timeout, size_t maxHeldBytes) {
    client_->requests = std::make_shared<FabricRequests>(
        client_,
        std::weak_ptr<FabricRequestServer>(),
        exec_,
        GetParam(),
        timeout,
        maxHeldBytes
    );
  }

  void drain() {
    for (int i = 0; i < 100; ++i) {
      evb_.loopOnce(EVLOOP_NONBLOCK);
    }
  }

  // Publishes the namespace of kTrack into the serving node's relay.
  void publishOnServer(std::shared_ptr<moxygen::Publisher> publisher) {
    auto info = std::make_shared<ParticipantInfo>();
    info->sessionId = makeSessionId();
    info->version = kFabricRequestVersion;
    info->executor = exec_.get();
    info->address = "test-publisher";
    info->routing = plainRouting({});
    publishHandles_.push_back(run(
        [&]() -> folly::coro::Task<std::shared_ptr<moxygen::Subscriber::PublishNamespaceHandle>> {
          ParticipantScope scope(Participant(info, std::move(publisher), nullptr));
          moxygen::PublishNamespace pub;
          pub.requestID = moxygen::RequestID(1);
          pub.trackNamespace = kTrack.trackNamespace;
          auto result =
              co_await relay_->createSubscriberFilter()->publishNamespace(std::move(pub), nullptr);
          EXPECT_TRUE(result.hasValue());
          co_return result.hasValue() ? result.value() : nullptr;
        }()
    ));
  }

  folly::coro::Task<FetchAttempt> fetchFromServer(
      std::shared_ptr<moxygen::FetchConsumer> consumer,
      uint8_t priority = moxygen::kDefaultPriority,
      uint64_t scope = kScope
  ) {
    moxygen::Fetch fetch(
        moxygen::RequestID(0),
        kTrack,
        moxygen::AbsoluteLocation{0, 0},
        moxygen::AbsoluteLocation{1, 0},
        priority
    );
    co_return co_await client_->requests
        ->fetch(kServerNode, scope, std::move(fetch), std::move(consumer));
  }

  folly::coro::Task<std::optional<moxygen::Publisher::TrackStatusResult>> trackStatusFromServer() {
    moxygen::TrackStatus request;
    request.requestID = moxygen::RequestID(0);
    request.fullTrackName = kTrack;
    co_return co_await client_->requests->trackStatus(kServerNode, kScope, std::move(request));
  }

  std::shared_ptr<NiceMock<moxygen::MockFetchConsumer>>
  countingConsumer(int& objects, bool& ended, bool* reset = nullptr) {
    auto consumer = std::make_shared<NiceMock<moxygen::MockFetchConsumer>>();
    // A FIN read with the last object ends the FETCH through finFetch instead of endOfFetch.
    ON_CALL(*consumer, object(_, _, _, _, _, _, _))
        .WillByDefault(
            [&objects, &ended](
                uint64_t,
                uint64_t,
                uint64_t,
                moxygen::Payload,
                moxygen::Extensions,
                bool finFetch,
                bool
            ) -> folly::Expected<folly::Unit, moxygen::MoQPublishError> {
              ++objects;
              ended = ended || finFetch;
              return folly::unit;
            }
        );
    // Small reads deliver an object in pieces.
    ON_CALL(*consumer, beginObject(_, _, _, _, _, _))
        .WillByDefault(
            [&objects](
                uint64_t,
                uint64_t,
                uint64_t,
                uint64_t,
                moxygen::Payload,
                moxygen::Extensions
            ) -> folly::Expected<folly::Unit, moxygen::MoQPublishError> {
              ++objects;
              return folly::unit;
            }
        );
    ON_CALL(*consumer, objectPayload(_, _))
        .WillByDefault(
            [&ended](moxygen::Payload, bool finFetch)
                -> folly::Expected<moxygen::ObjectPublishStatus, moxygen::MoQPublishError> {
              ended = ended || finFetch;
              return moxygen::ObjectPublishStatus::IN_PROGRESS;
            }
        );
    ON_CALL(*consumer, endOfGroup(_, _, _, _))
        .WillByDefault(
            [&ended](uint64_t, uint64_t, uint64_t, bool finFetch)
                -> folly::Expected<folly::Unit, moxygen::MoQPublishError> {
              ended = ended || finFetch;
              return folly::unit;
            }
        );
    ON_CALL(*consumer, endOfTrackAndGroup(_, _, _))
        .WillByDefault(
            [&ended](uint64_t, uint64_t, uint64_t)
                -> folly::Expected<folly::Unit, moxygen::MoQPublishError> {
              ended = true;
              return folly::unit;
            }
        );
    ON_CALL(*consumer, endOfFetch())
        .WillByDefault([&ended]() -> folly::Expected<folly::Unit, moxygen::MoQPublishError> {
          ended = true;
          return folly::unit;
        });
    if (reset) {
      ON_CALL(*consumer, reset(_)).WillByDefault([reset](moxygen::ResetStreamErrorCode) {
        *reset = true;
      });
    }
    return consumer;
  }

  const moxygen::FullTrackName kTrack{
      moxygen::TrackNamespace(std::vector<std::string>{"fabric", "requests"}),
      "track"
  };
  folly::EventBase evb_;
  std::shared_ptr<moxygen::MoQFollyExecutorImpl> exec_;
  std::shared_ptr<MoqxRelay> relay_;
  std::shared_ptr<RelayServer> relayServer_;
  LoopbackFabric fabric_{evb_};
  std::shared_ptr<LoopbackFabric::Node> client_;
  std::shared_ptr<LoopbackFabric::Node> server_;
  std::vector<std::shared_ptr<moxygen::Subscriber::PublishNamespaceHandle>> publishHandles_;
};

// Two FETCHes share the requester's control channel. The serving node opens its control
// channel back once, and one response channel per FETCH.
TEST_P(FabricRequestsTest, FetchesShareTheControlChannel) {
  auto publisher = std::make_shared<ThreeObjectPublisher>();
  publishOnServer(publisher);

  int objects1 = 0;
  int objects2 = 0;
  bool ended1 = false;
  bool ended2 = false;
  auto first = run(fetchFromServer(countingConsumer(objects1, ended1)));
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(first->hasValue()) << first->error().reasonPhrase;
  auto second = run(fetchFromServer(countingConsumer(objects2, ended2)));
  ASSERT_TRUE(second.has_value());
  ASSERT_TRUE(second->hasValue()) << second->error().reasonPhrase;
  drain();

  EXPECT_EQ(publisher->fetches, 2);
  EXPECT_EQ(objects1, 3);
  EXPECT_EQ(objects2, 3);
  EXPECT_TRUE(ended1);
  EXPECT_TRUE(ended2);
  EXPECT_EQ(client_->requests->peerCount(), 1);
  EXPECT_EQ(server_->requests->peerCount(), 1);
  EXPECT_EQ(client_->requests->pendingCount(), 0);
  EXPECT_EQ(server_->requests->servingCount(), 0);
  EXPECT_EQ(
      client_->opened,
      std::vector<moq::fabric::DataType>{moq::fabric::DataType::kControlSignaling}
  );
  EXPECT_EQ(
      server_->opened,
      (std::vector<moq::fabric::DataType>{
          moq::fabric::DataType::kControlSignaling,
          moq::fabric::DataType::kFetchNewStream,
          moq::fabric::DataType::kFetchNewStream
      })
  );
  // The two control channels stay open; the response channels finished.
  EXPECT_EQ(fabric_.openChannels(), 2);
}

// Control frames, preambles, and FETCH streams split at every byte still parse.
TEST_P(FabricRequestsTest, OneByteChunksStillCarryTheRequests) {
  fabric_.oneByteChunks = true;
  auto publisher = std::make_shared<ThreeObjectPublisher>();
  publishOnServer(publisher);

  auto status = run(trackStatusFromServer());
  ASSERT_TRUE(status.has_value());
  ASSERT_TRUE(status->hasValue()) << status->error().reasonPhrase;
  EXPECT_EQ(publisher->trackStatuses, 1);
  int objects = 0;
  bool ended = false;
  auto fetch = run(fetchFromServer(countingConsumer(objects, ended)));
  ASSERT_TRUE(fetch.has_value());
  ASSERT_TRUE(fetch->hasValue()) << fetch->error().reasonPhrase;
  drain();
  EXPECT_EQ(objects, 3);
  EXPECT_TRUE(ended);
}

// TRACK_STATUS and its reply ride the control channels alone.
TEST_P(FabricRequestsTest, TrackStatusSharesTheControlChannel) {
  auto publisher = std::make_shared<ThreeObjectPublisher>();
  publishOnServer(publisher);

  for (int i = 0; i < 2; ++i) {
    auto result = run(trackStatusFromServer());
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->hasValue()) << result->error().reasonPhrase;
    EXPECT_EQ(result->value().requestID, moxygen::RequestID(0));
    ASSERT_TRUE(result->value().largest.has_value());
    EXPECT_EQ(*result->value().largest, (moxygen::AbsoluteLocation{0, 2}));
  }
  drain();

  EXPECT_EQ(publisher->trackStatuses, 2);
  EXPECT_EQ(
      client_->opened,
      std::vector<moq::fabric::DataType>{moq::fabric::DataType::kControlSignaling}
  );
  EXPECT_EQ(
      server_->opened,
      std::vector<moq::fabric::DataType>{moq::fabric::DataType::kControlSignaling}
  );
  EXPECT_EQ(client_->requests->pendingCount(), 0);
  EXPECT_EQ(server_->requests->servingCount(), 0);
}

TEST_P(FabricRequestsTest, TrackStatusOfAnUnknownTrackGetsTheRelaysError) {
  auto result = run(trackStatusFromServer());
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(result->hasValue());
  EXPECT_EQ(result->error().errorCode, moxygen::TrackStatusErrorCode::DOES_NOT_EXIST);
  EXPECT_EQ(result->error().requestID, moxygen::RequestID(0));
  drain();
  EXPECT_EQ(server_->requests->servingCount(), 0);
}

TEST_P(FabricRequestsTest, FetchOfAnUnknownTrackGetsTheRelaysError) {
  int objects = 0;
  bool ended = false;
  auto result = run(fetchFromServer(countingConsumer(objects, ended)));
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(result->hasValue());
  EXPECT_EQ(result->error().errorCode, moxygen::FetchErrorCode::DOES_NOT_EXIST);
  EXPECT_EQ(result->error().reasonPhrase, "no upstream for fetch");
  EXPECT_EQ(result->error().requestID, moxygen::RequestID(0));
  EXPECT_EQ(objects, 0);
  drain();
  EXPECT_EQ(server_->requests->peerCount(), 1);
  EXPECT_EQ(server_->requests->servingCount(), 0);
  EXPECT_EQ(server_->openedOf(moq::fabric::DataType::kFetchNewStream), 0);
}

// The serving node stops a control channel for a scope it has no service in. The requester
// learns it before any reply, so the request reports that the node did not take it.
TEST_P(FabricRequestsTest, ScopeWithoutServiceRefusesTheChannel) {
  int objects = 0;
  bool ended = false;
  auto result =
      run(fetchFromServer(countingConsumer(objects, ended), moxygen::kDefaultPriority, kScope + 1));
  EXPECT_FALSE(result.has_value());
  drain();
  EXPECT_EQ(server_->requests->peerCount(), 0);
  EXPECT_EQ(client_->requests->peerCount(), 0);
  EXPECT_EQ(fabric_.openChannels(), 0);
}

TEST_P(FabricRequestsTest, ClosingReleasesEveryChannel) {
  publishOnServer(std::make_shared<ThreeObjectPublisher>());
  int objects = 0;
  bool ended = false;
  auto fetch = run(fetchFromServer(countingConsumer(objects, ended)));
  ASSERT_TRUE(fetch.has_value() && fetch->hasValue());
  drain();
  ASSERT_EQ(fabric_.openChannels(), 2);

  client_->requests->closeAll();
  drain();
  EXPECT_EQ(client_->requests->peerCount(), 0);
  EXPECT_EQ(server_->requests->peerCount(), 0);
  EXPECT_EQ(fabric_.openChannels(), 0);
}

// A response channel carries the FETCH's priority, so it competes with object streams as an
// object of that priority does. The control channel goes ahead of it.
TEST_P(FabricRequestsTest, ResponseChannelTakesTheFetchPriority) {
  publishOnServer(std::make_shared<ThreeObjectPublisher>());
  constexpr uint8_t kPriority = 64;
  int objects = 0;
  bool ended = false;
  auto fetch = run(fetchFromServer(countingConsumer(objects, ended), kPriority));
  ASSERT_TRUE(fetch.has_value() && fetch->hasValue());
  drain();
  ASSERT_EQ(server_->opened.size(), 2);
  EXPECT_EQ(server_->opened[1], moq::fabric::DataType::kFetchNewStream);
  EXPECT_EQ(server_->priorities[1], kPriority);
  EXPECT_LT(server_->priorities[0], kPriority);
  EXPECT_LT(client_->priorities[0], kPriority);
}

// A FETCH response stops writing while the queued channel bytes are over the budget, and
// resumes once they drain.
TEST_P(FabricRequestsTest, ResponseWaitsForTheChannelBudget) {
  publishOnServer(std::make_shared<PacedPublisher>(exec_.get()));
  server_->writable = false;
  int objects = 0;
  bool ended = false;
  auto fetch = run(fetchFromServer(countingConsumer(objects, ended)));
  ASSERT_TRUE(fetch.has_value() && fetch->hasValue());
  drain();
  EXPECT_EQ(objects, 1);
  EXPECT_FALSE(ended);

  server_->writable = true;
  server_->requests->onChannelsWritable();
  drain();
  EXPECT_EQ(objects, 3);
  EXPECT_TRUE(ended);
}

// Cancelling a FETCH stops its response and cancels it at the serving relay. The control
// channels stay open for the next request.
TEST_P(FabricRequestsTest, FetchCancelStopsTheResponse) {
  auto publisher = std::make_shared<OpenEndedPublisher>();
  publishOnServer(publisher);
  int objects = 0;
  bool ended = false;
  auto fetch = run(fetchFromServer(countingConsumer(objects, ended)));
  ASSERT_TRUE(fetch.has_value() && fetch->hasValue());
  drain();
  EXPECT_EQ(objects, 1);
  EXPECT_EQ(fabric_.openChannels(), 3);
  EXPECT_EQ(server_->requests->servingCount(), 1);

  fetch->value()->fetchCancel();
  drain();
  EXPECT_EQ(publisher->cancels, 1);
  EXPECT_FALSE(ended);
  EXPECT_EQ(client_->requests->pendingCount(), 0);
  EXPECT_EQ(server_->requests->servingCount(), 0);
  EXPECT_EQ(fabric_.openChannels(), 2);
  EXPECT_EQ(client_->requests->peerCount(), 1);
}

// When the channels to a node are lost, the requests waiting on it fail. A node that already
// answered on the channel took the request, so the failure is not a cue to try another node.
// The next request opens new channels.
TEST_P(FabricRequestsTest, ChannelLossFailsPendingRequests) {
  auto publisher = std::make_shared<SlowPublisher>();
  publishOnServer(publisher);
  publisher->release.post();
  int objects = 0;
  bool ended = false;
  auto first = run(fetchFromServer(countingConsumer(objects, ended)));
  ASSERT_TRUE(first.has_value() && first->hasValue());
  drain();
  publisher->release.reset();

  auto pending =
      folly::coro::co_withExecutor(exec_.get(), fetchFromServer(countingConsumer(objects, ended)))
          .start();
  drain();
  ASSERT_FALSE(pending.isReady());
  EXPECT_EQ(publisher->fetches, 2);
  EXPECT_EQ(server_->requests->servingCount(), 1);

  fabric_.loseEveryChannel();
  drain();
  ASSERT_TRUE(pending.isReady());
  auto lost = std::move(pending).get();
  ASSERT_TRUE(lost.has_value());
  ASSERT_FALSE(lost->hasValue());
  EXPECT_EQ(lost->error().errorCode, moxygen::FetchErrorCode::INTERNAL_ERROR);
  EXPECT_EQ(client_->requests->peerCount(), 0);
  EXPECT_EQ(server_->requests->peerCount(), 0);

  // The serving relay finishes after the loss, and its answer is dropped.
  publisher->release.post();
  drain();
  EXPECT_EQ(fabric_.openChannels(), 0);

  auto next = run(fetchFromServer(countingConsumer(objects, ended)));
  ASSERT_TRUE(next.has_value());
  EXPECT_TRUE(next->hasValue()) << next->error().reasonPhrase;
  EXPECT_EQ(client_->openedOf(moq::fabric::DataType::kControlSignaling), 2);
}

// A node that never answers anything on the channel did not take the request: after the reply
// timeout the FETCH is cancelled there and the caller can try another node.
TEST_P(FabricRequestsTest, ReplyTimeoutFromASilentNodeIsNotTaken) {
  useReplyTimeout(std::chrono::milliseconds(50));
  auto publisher = std::make_shared<SlowPublisher>();
  publishOnServer(publisher);
  int objects = 0;
  bool ended = false;
  auto result = run(fetchFromServer(countingConsumer(objects, ended)));
  EXPECT_FALSE(result.has_value());
  drain();
  EXPECT_EQ(publisher->fetches, 1);
  EXPECT_EQ(client_->requests->pendingCount(), 0);
  // The kCancel reached the serving node, which cancels the FETCH once its relay answers.
  EXPECT_EQ(server_->requests->servingCount(), 0);
  publisher->release.post();
  drain();
  EXPECT_EQ(server_->openedOf(moq::fabric::DataType::kFetchNewStream), 0);
  EXPECT_EQ(objects, 0);
}

// A node that already answered on the channel took the request, so a timeout fails it.
TEST_P(FabricRequestsTest, ReplyTimeoutAfterAnEarlierReplyFails) {
  useReplyTimeout(std::chrono::milliseconds(50));
  auto publisher = std::make_shared<SlowPublisher>();
  publishOnServer(publisher);
  publisher->release.post();
  int objects = 0;
  bool ended = false;
  auto first = run(fetchFromServer(countingConsumer(objects, ended)));
  ASSERT_TRUE(first.has_value() && first->hasValue());
  drain();
  publisher->release.reset();

  auto second = run(fetchFromServer(countingConsumer(objects, ended)));
  ASSERT_TRUE(second.has_value());
  ASSERT_FALSE(second->hasValue());
  EXPECT_EQ(second->error().errorCode, moxygen::FetchErrorCode::INTERNAL_ERROR);
  EXPECT_EQ(second->error().reasonPhrase, "moq-fabric node did not reply within 50ms");
  EXPECT_EQ(second->error().requestID, moxygen::RequestID(0));
  drain();
  EXPECT_EQ(client_->requests->pendingCount(), 0);
  EXPECT_EQ(server_->requests->servingCount(), 0);
  publisher->release.post();
  drain();
  // The control channels stay up for the next request.
  EXPECT_EQ(fabric_.openChannels(), 2);
}

// TRACK_STATUS waits for its reply as long as a FETCH does: a silent node did not take it, and
// one that answered before fails it.
TEST_P(FabricRequestsTest, TrackStatusReplyTimeout) {
  useReplyTimeout(std::chrono::milliseconds(50));
  auto publisher = std::make_shared<SlowPublisher>();
  publishOnServer(publisher);

  auto silent = run(trackStatusFromServer());
  EXPECT_FALSE(silent.has_value());
  drain();
  EXPECT_EQ(publisher->trackStatuses, 1);
  EXPECT_EQ(client_->requests->pendingCount(), 0);
  // The kCancel reached the serving node, which drops the relay's answer.
  EXPECT_EQ(server_->requests->servingCount(), 0);
  publisher->release.post();
  drain();

  auto answered = run(trackStatusFromServer());
  ASSERT_TRUE(answered.has_value());
  ASSERT_TRUE(answered->hasValue()) << answered->error().reasonPhrase;
  publisher->release.reset();

  auto late = run(trackStatusFromServer());
  ASSERT_TRUE(late.has_value());
  ASSERT_FALSE(late->hasValue());
  EXPECT_EQ(late->error().errorCode, moxygen::TrackStatusErrorCode::INTERNAL_ERROR);
  EXPECT_EQ(late->error().reasonPhrase, "moq-fabric node did not reply within 50ms");
  EXPECT_EQ(late->error().requestID, moxygen::RequestID(0));
  EXPECT_EQ(client_->requests->pendingCount(), 0);
  publisher->release.post();
  drain();
  EXPECT_EQ(server_->requests->servingCount(), 0);
  EXPECT_EQ(fabric_.openChannels(), 2);
}

// A requesting consumer that reports BLOCKED took the call and waits: the objects after it
// are held, and delivered in order with the end of the FETCH once the consumer is ready.
TEST_P(FabricRequestsTest, BlockedConsumerGetsEveryObjectInOrderOnceReady) {
  auto publisher = std::make_shared<ThreeObjectPublisher>();
  publishOnServer(publisher);
  BlockingConsumer consumer(/*blockAlways=*/false);

  auto result = run(fetchFromServer(consumer.mock));
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->hasValue()) << result->error().reasonPhrase;
  drain();
  EXPECT_EQ(consumer.ids, std::vector<uint64_t>{0});
  EXPECT_FALSE(consumer.ended);
  EXPECT_EQ(consumer.awaits, 1);
  EXPECT_EQ(client_->requests->pendingCount(), 1);

  consumer.ready.setValue(0);
  drain();
  EXPECT_EQ(consumer.ids, (std::vector<uint64_t>{0, 1, 2}));
  EXPECT_TRUE(consumer.ended);
  EXPECT_FALSE(consumer.reset);
  EXPECT_EQ(client_->requests->pendingCount(), 0);
  EXPECT_EQ(fabric_.openChannels(), 2);
}

// A consumer that stays blocked while more than the cap arrives gets the FETCH reset, and the
// serving node cancels it.
TEST_P(FabricRequestsTest, ConsumerBlockedPastTheCapResetsTheFetch) {
  useLimits(kFabricReplyTimeout, 256);
  auto publisher = std::make_shared<ManyObjectPublisher>(20, 100);
  publishOnServer(publisher);
  BlockingConsumer consumer(/*blockAlways=*/true);

  auto result = run(fetchFromServer(consumer.mock));
  ASSERT_TRUE(result.has_value());
  drain();
  EXPECT_EQ(consumer.ids, std::vector<uint64_t>{0});
  EXPECT_TRUE(consumer.reset);
  EXPECT_FALSE(consumer.ended);
  EXPECT_EQ(publisher->cancels, 1);
  EXPECT_EQ(client_->requests->pendingCount(), 0);
  EXPECT_EQ(server_->requests->servingCount(), 0);
  EXPECT_EQ(fabric_.openChannels(), 2);
}

// Cancelling a FETCH whose objects are held releases them and cancels at the serving node.
TEST_P(FabricRequestsTest, CancelWhileBlockedCleansUp) {
  auto publisher = std::make_shared<ManyObjectPublisher>(3, 100);
  publishOnServer(publisher);
  BlockingConsumer consumer(/*blockAlways=*/true);

  auto result = run(fetchFromServer(consumer.mock));
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->hasValue()) << result->error().reasonPhrase;
  drain();
  EXPECT_EQ(client_->requests->pendingCount(), 1);
  result->value()->fetchCancel(moxygen::ResetStreamErrorCode::CANCELLED);
  drain();
  EXPECT_EQ(publisher->cancels, 1);
  EXPECT_EQ(client_->requests->pendingCount(), 0);
  EXPECT_EQ(server_->requests->servingCount(), 0);
  EXPECT_EQ(fabric_.openChannels(), 2);

  // The consumer's late readiness finds nothing to resume.
  consumer.ready.setValue(0);
  drain();
  EXPECT_EQ(consumer.ids, std::vector<uint64_t>{0});
}

// Losing the channels while objects are held resets the consumer and releases them.
TEST_P(FabricRequestsTest, ChannelLossWhileBlockedResetsTheConsumer) {
  auto publisher = std::make_shared<ThreeObjectPublisher>();
  publishOnServer(publisher);
  BlockingConsumer consumer(/*blockAlways=*/true);

  auto result = run(fetchFromServer(consumer.mock));
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->hasValue()) << result->error().reasonPhrase;
  drain();
  // The response ended on the channel, but the consumer has not taken it.
  EXPECT_EQ(client_->requests->pendingCount(), 1);

  fabric_.loseEveryChannel();
  drain();
  EXPECT_TRUE(consumer.reset);
  EXPECT_FALSE(consumer.ended);
  EXPECT_EQ(client_->requests->pendingCount(), 0);
  EXPECT_EQ(client_->requests->peerCount(), 0);
  consumer.ready.setValue(0);
  drain();
  EXPECT_EQ(consumer.ids, std::vector<uint64_t>{0});
}

// The serving relay does not send a peer node's FETCH back out to the fabric, even with a
// fabric route for the track: the FETCH fails there.
TEST_P(FabricRequestsTest, PeerFetchIsNotSentBackToTheFabric) {
  const FabricAnnouncer::Scope scope{kScope};
  auto core = std::make_shared<FabricCore>();
  core->setWorker(exec_);
  core->addRelay(relay_, scope);
  core->arm();
  FabricBackend backend(relay_, core, scope);
  relay_->setPeering(&backend);
  drain();
  core->onNamespace(scope, kTrack.trackNamespace.trackNamespace, 16, false);
  drain();
  ASSERT_TRUE(relay_->findNamespacePublisher(kTrack.trackNamespace).has_value());
  // The serving node answers through the core, as in a running node.
  server_->requests = std::make_shared<FabricRequests>(server_, core, exec_);

  // A local client's FETCH is sent to the fabric, which has no node for it in this test.
  auto local =
      run(folly::coro::co_invoke([&]() -> folly::coro::Task<moxygen::Publisher::FetchResult> {
        auto info = std::make_shared<ParticipantInfo>();
        info->sessionId = makeSessionId();
        info->version = kFabricRequestVersion;
        info->executor = exec_.get();
        info->address = "test-subscriber";
        info->routing = plainRouting({});
        ParticipantScope participant(Participant(info, nullptr, nullptr));
        moxygen::Fetch fetch(
            moxygen::RequestID(0),
            kTrack,
            moxygen::AbsoluteLocation{0, 0},
            moxygen::AbsoluteLocation{1, 0}
        );
        auto consumer = std::make_shared<NiceMock<moxygen::MockFetchConsumer>>();
        co_return co_await relay_->fetch(std::move(fetch), std::move(consumer));
      }));
  ASSERT_FALSE(local.hasValue());
  EXPECT_EQ(local.error().reasonPhrase, "no moq-fabric node publishes it");

  int objects = 0;
  bool ended = false;
  auto peer = run(fetchFromServer(countingConsumer(objects, ended)));
  ASSERT_TRUE(peer.has_value());
  ASSERT_FALSE(peer->hasValue());
  EXPECT_EQ(peer->error().errorCode, moxygen::FetchErrorCode::DOES_NOT_EXIST);
  EXPECT_EQ(peer->error().reasonPhrase, "no upstream for fetch");
  EXPECT_EQ(objects, 0);

  // Sent back to the fabric, it would fail as the local client's request does.
  auto status = run(trackStatusFromServer());
  ASSERT_TRUE(status.has_value());
  ASSERT_FALSE(status->hasValue());
  EXPECT_NE(status->error().reasonPhrase, "no moq-fabric node publishes it");

  server_->requests->closeAll();
  relay_->setPeering(nullptr);
  core->disarm();
  drain();
}

INSTANTIATE_TEST_SUITE_P(
    SupportedDrafts,
    FabricRequestsTest,
    ::testing::ValuesIn(moxygen::kSupportedVersions),
    [](const ::testing::TestParamInfo<uint64_t>& info) {
      return "Draft" + std::to_string(moxygen::getDraftMajorVersion(info.param));
    }
);

// A requesting node on a draft the serving node does not support.
using FabricRequestsUnsupportedDraftTest = FabricRequestsTest;

TEST_P(FabricRequestsUnsupportedDraftTest, RefusesTheControlChannel) {
  auto publisher = std::make_shared<ThreeObjectPublisher>();
  publishOnServer(publisher);
  int objects = 0;
  bool ended = false;
  auto result = run(fetchFromServer(countingConsumer(objects, ended)));
  EXPECT_FALSE(result.has_value());
  drain();
  EXPECT_EQ(publisher->fetches, 0);
  EXPECT_EQ(server_->requests->peerCount(), 0);
  EXPECT_EQ(client_->requests->peerCount(), 0);
  EXPECT_EQ(fabric_.openChannels(), 0);
}

INSTANTIATE_TEST_SUITE_P(
    NewerDraft,
    FabricRequestsUnsupportedDraftTest,
    ::testing::Values(kFabricRequestVersion + 1)
);

} // namespace
} // namespace openmoq::moqx
