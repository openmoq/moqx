/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "MoqxRelay.h"
#include "fabric/FabricBackend.h"
#include "fabric/FabricChannelSessions.h"
#include "fabric/FabricChannelTransport.h"
#include "relay/Participant.h"
#include "relay/PlainRouteCodec.h"

#include <folly/coro/BlockingWait.h>
#include <folly/coro/Task.h>
#include <folly/io/async/EventBase.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <moxygen/events/MoQFollyExecutorImpl.h>
#include <moxygen/test/Mocks.h>

#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace openmoq::moqx {
namespace {

using ::testing::_;
using ::testing::NiceMock;

TEST(FabricChannelPreamble, RoundTrips) {
  const FabricChannelPreamble preamble{
      .fromClient = true,
      .scope = 300,
      .moqtVersion = moxygen::kVersionDraft22,
      .streamId = 1u << 20
  };
  auto bytes = preamble.encode();
  bytes.push_back(0xaa);
  const auto decoded = decodeChannelPreamble(bytes.data(), bytes.size());
  ASSERT_EQ(decoded.status, DecodedChannelPreamble::Status::Ok);
  EXPECT_TRUE(decoded.preamble.fromClient);
  EXPECT_FALSE(decoded.preamble.control);
  EXPECT_EQ(decoded.preamble.scope, 300);
  EXPECT_EQ(decoded.preamble.moqtVersion, moxygen::kVersionDraft22);
  EXPECT_EQ(decoded.preamble.streamId, 1u << 20);
  EXPECT_EQ(decoded.length, bytes.size() - 1);
}

TEST(FabricChannelPreamble, ControlChannelHasNoStreamId) {
  const FabricChannelPreamble
      preamble{.control = true, .scope = 5, .moqtVersion = moxygen::kVersionDraft16, .streamId = 9};
  const auto bytes = preamble.encode();
  const auto decoded = decodeChannelPreamble(bytes.data(), bytes.size());
  ASSERT_EQ(decoded.status, DecodedChannelPreamble::Status::Ok);
  EXPECT_TRUE(decoded.preamble.control);
  EXPECT_FALSE(decoded.preamble.fromClient);
  EXPECT_EQ(decoded.preamble.moqtVersion, moxygen::kVersionDraft16);
  EXPECT_EQ(decoded.preamble.streamId, 0);
  EXPECT_EQ(decoded.length, bytes.size());
}

TEST(FabricChannelPreamble, WaitsForTheWholePreamble) {
  const auto bytes =
      FabricChannelPreamble{.scope = 1u << 16, .moqtVersion = kFabricChannelVersion, .streamId = 3}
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

TEST(FabricChannelVersion, IsTheNewestSupportedDraft) {
  for (const auto version : moxygen::kSupportedVersions) {
    EXPECT_LE(
        moxygen::getDraftMajorVersion(version),
        moxygen::getDraftMajorVersion(kFabricChannelVersion)
    );
  }
  EXPECT_TRUE(moxygen::isSupportedVersion(kFabricChannelVersion));
}

TEST(FabricChannelPreamble, RejectsUnknownVersionAndFlags) {
  auto bytes = FabricChannelPreamble{}.encode();
  bytes[0] = FabricChannelPreamble::kVersion + 1;
  EXPECT_EQ(decodeChannelPreamble(bytes.data(), 1).status, DecodedChannelPreamble::Status::Invalid);
  bytes = FabricChannelPreamble{}.encode();
  bytes[1] = 0x80;
  EXPECT_EQ(
      decodeChannelPreamble(bytes.data(), bytes.size()).status,
      DecodedChannelPreamble::Status::Invalid
  );
}

// Records what one transport asks of its channels.
class RecordingChannelIo : public FabricChannelIo {
public:
  uint64_t
  openChannel(uint64_t /*node*/, moq::fabric::DataType /*type*/, uint8_t /*priority*/) override {
    return ++nextHandle_;
  }
  void
  sendChannel(uint64_t /*handle*/, std::shared_ptr<const std::vector<uint8_t>> /*bytes*/) override {
  }
  void closeChannel(uint64_t /*handle*/, bool /*reset*/) override {}
  void stopInboundChannel(uint64_t channelId) override { stopped.push_back(channelId); }
  bool channelsWritable() override { return true; }

  std::vector<uint64_t> stopped;

private:
  uint64_t nextHandle_{0};
};

class UniStreamCatcher : public proxygen::WebTransportHandler {
public:
  void onNewUniStream(proxygen::WebTransport::StreamReadHandle* readHandle) noexcept override {
    uni.push_back(readHandle);
  }
  void onNewBidiStream(proxygen::WebTransport::BidiStreamHandle /*bidiHandle*/) noexcept override {}
  void onDatagrams(std::vector<std::unique_ptr<folly::IOBuf>> /*datagrams*/) noexcept override {}
  void onSessionEnd(folly::Optional<uint32_t> /*error*/) noexcept override {}
  void onSessionDrain() noexcept override {}

  std::vector<proxygen::WebTransport::StreamReadHandle*> uni;
};

// A FETCH response the requester stops is released at once. The peer's close of the stopped
// channel never reaches the stream, so waiting for it would keep the stream until the session
// ends.
TEST(FabricChannelTransport, StoppedResponseStreamIsReleased) {
  constexpr uint64_t kScope = 7;
  constexpr uint64_t kChannel = 41;
  // The server's first unidirectional stream.
  constexpr uint64_t kStream = 3;
  folly::EventBase evb;
  auto drain = [&evb] {
    for (int i = 0; i < 10; ++i) {
      evb.loopOnce(EVLOOP_NONBLOCK);
    }
  };
  auto io = std::make_shared<RecordingChannelIo>();
  auto handler = std::make_shared<UniStreamCatcher>();
  auto transport =
      std::make_shared<FabricChannelTransport>(io, &evb, 2, kScope, true, moxygen::kVersionDraft16);
  transport->setHandler(handler);
  const FabricChannelPreamble preamble{
      .scope = kScope,
      .moqtVersion = moxygen::kVersionDraft16,
      .streamId = kStream
  };
  ASSERT_TRUE(transport->onInboundChannel(kChannel, preamble));
  drain();
  ASSERT_EQ(handler->uni.size(), 1);

  handler->uni.front()->stopSending(0);
  drain();
  EXPECT_EQ(io->stopped, std::vector<uint64_t>{kChannel});
  auto read = transport->readStreamData(kStream);
  ASSERT_TRUE(read.hasError());
  EXPECT_EQ(read.error(), proxygen::WebTransport::ErrorCode::INVALID_STREAM_ID);

  transport->closeSession(folly::none);
  drain();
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
      const auto channelId = handles_.at(handle);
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
              .sessions
              ->onChannelData(channel.from, channelId, std::exchange(channel.isNew, false), chunk);
        });
      }
    }
    void closeChannel(uint64_t handle, bool reset) override {
      const auto channelId = handles_.at(handle);
      handles_.erase(handle);
      fabric_.evb_.runInEventBaseThread([&fabric = fabric_, channelId, reset] {
        auto it = fabric.channels_.find(channelId);
        if (it == fabric.channels_.end()) {
          return;
        }
        const auto to = it->second.to;
        fabric.channels_.erase(it);
        fabric.node(to).sessions->onInboundClosed(channelId, reset);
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
        fabric.node(channel.from).sessions->onOutboundClosed(stopper, channel.handle);
      });
    }
    bool channelsWritable() override { return writable; }

    std::shared_ptr<FabricChannelSessions> sessions;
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

// Answers each FETCH with three objects in group 0.
class ThreeObjectPublisher : public moxygen::Publisher {
public:
  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override {
    ++fetches;
    for (uint64_t id = 0; id < 3; ++id) {
      consumer->object(0, 0, id, folly::IOBuf::copyBuffer("object"));
    }
    consumer->endOfFetch();
    co_return std::make_shared<NiceMock<moxygen::MockFetchHandle>>(moxygen::FetchOk{
        fetch.requestID,
        moxygen::GroupOrder::OldestFirst,
        0,
        moxygen::AbsoluteLocation{0, 3},
        {}
    });
  }

  folly::coro::Task<TrackStatusResult> trackStatus(moxygen::TrackStatus trackStatus) override {
    ++trackStatuses;
    moxygen::TrackStatusOk ok;
    ok.requestID = trackStatus.requestID;
    ok.largest = moxygen::AbsoluteLocation{0, 2};
    co_return ok;
  }

  int fetches{0};
  int trackStatuses{0};
};

// Answers each FETCH at once, then writes objects in group 0, three by default, waiting each
// time the consumer reports it is blocked.
class PacedPublisher : public moxygen::Publisher {
public:
  explicit PacedPublisher(folly::Executor* exec, uint64_t objects = 3, size_t objectSize = 6)
      : exec_(exec), objects_(objects), objectSize_(objectSize) {}

  folly::coro::Task<FetchResult>
  fetch(moxygen::Fetch fetch, std::shared_ptr<moxygen::FetchConsumer> consumer) override {
    folly::coro::co_withExecutor(exec_, write(std::move(consumer), objects_, objectSize_, written))
        .start();
    co_return std::make_shared<NiceMock<moxygen::MockFetchHandle>>(moxygen::FetchOk{
        fetch.requestID,
        moxygen::GroupOrder::OldestFirst,
        0,
        moxygen::AbsoluteLocation{0, objects_},
        {}
    });
  }

  // The objects the serving relay has taken.
  std::shared_ptr<uint64_t> written = std::make_shared<uint64_t>(0);

private:
  static folly::coro::Task<void> write(
      std::shared_ptr<moxygen::FetchConsumer> consumer,
      uint64_t objects,
      size_t objectSize,
      std::shared_ptr<uint64_t> written
  ) {
    for (uint64_t id = 0; id < objects; ++id) {
      auto payload = folly::IOBuf::create(objectSize);
      payload->append(objectSize);
      std::memset(payload->writableData(), 'o', objectSize);
      auto result = consumer->object(0, 0, id, std::move(payload));
      if (result) {
        ++*written;
        continue;
      }
      if (result.error().code != moxygen::MoQPublishError::BLOCKED) {
        co_return;
      }
      ++*written;
      auto ready = consumer->awaitReadyToConsume();
      if (!ready) {
        co_return;
      }
      co_await std::move(*ready);
    }
    consumer->endOfFetch();
  }

  folly::Executor* exec_;
  uint64_t objects_;
  size_t objectSize_;
};

// Parameterized on the MoQT version the requesting node opens its session in.
class FabricChannelSessionsTest : public ::testing::TestWithParam<uint64_t> {
protected:
  static constexpr uint64_t kClientNode = 1;
  static constexpr uint64_t kServerNode = 2;
  static constexpr uint64_t kScope = 7;

  void SetUp() override {
    exec_ = std::make_shared<moxygen::MoQFollyExecutorImpl>(&evb_);
    relay_ = std::make_shared<MoqxRelay>(MoqxRelay::Config{}, "fabric-channel", nullptr);
    client_ = fabric_.addNode(kClientNode);
    server_ = fabric_.addNode(kServerNode);
    client_->sessions =
        std::make_shared<FabricChannelSessions>(client_, exec_, nullptr, GetParam());
    server_->sessions =
        std::make_shared<FabricChannelSessions>(server_, exec_, [this](uint64_t scope) {
          return scope == kScope ? relay_ : nullptr;
        });
  }

  void TearDown() override {
    client_->sessions->closeAll();
    server_->sessions->closeAll();
    drain();
  }

  template <typename T> T run(folly::coro::Task<T> task) {
    auto future = folly::coro::co_withExecutor(exec_.get(), std::move(task)).start();
    for (int i = 0; i < 10000 && !future.isReady(); ++i) {
      evb_.loopOnce(EVLOOP_NONBLOCK);
    }
    EXPECT_TRUE(future.isReady());
    return std::move(future).get();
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
    info->version = kFabricChannelVersion;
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

  folly::coro::Task<moxygen::Publisher::TrackStatusResult> trackStatusFromServer() {
    auto session = co_await client_->sessions->clientSession(kServerNode, kScope);
    moxygen::TrackStatus request;
    request.requestID = moxygen::RequestID(0);
    request.fullTrackName = kTrack;
    co_return co_await session->trackStatus(std::move(request));
  }

  folly::coro::Task<moxygen::Publisher::FetchResult> fetchFromServer(
      std::shared_ptr<moxygen::FetchConsumer> consumer,
      uint8_t priority = moxygen::kDefaultPriority
  ) {
    auto session = co_await client_->sessions->clientSession(kServerNode, kScope);
    moxygen::Fetch fetch(
        moxygen::RequestID(0),
        kTrack,
        moxygen::AbsoluteLocation{0, 0},
        moxygen::AbsoluteLocation{1, 0},
        priority
    );
    co_return co_await session->fetch(std::move(fetch), std::move(consumer));
  }

  using ObjectResult = folly::Expected<folly::Unit, moxygen::MoQPublishError>;

  // Counts whole objects, including those that arrive in pieces. onObject sets the result of
  // each completed object.
  std::shared_ptr<NiceMock<moxygen::MockFetchConsumer>> countingConsumer(
      int& objects,
      bool& ended,
      std::function<ObjectResult(int)> onObject = [](int) -> ObjectResult { return folly::unit; }
  ) {
    auto consumer = std::make_shared<NiceMock<moxygen::MockFetchConsumer>>();
    auto completed = [&objects, onObject = std::move(onObject)] { return onObject(++objects); };
    auto remaining = std::make_shared<uint64_t>(0);
    // A FIN read with the last object ends the FETCH through finFetch instead of endOfFetch.
    ON_CALL(*consumer, object(_, _, _, _, _, _, _))
        .WillByDefault([&ended, completed](
                           uint64_t,
                           uint64_t,
                           uint64_t,
                           moxygen::Payload,
                           moxygen::Extensions,
                           bool finFetch,
                           bool
                       ) {
          ended = ended || finFetch;
          return completed();
        });
    ON_CALL(*consumer, beginObject(_, _, _, _, _, _))
        .WillByDefault(
            [remaining](
                uint64_t,
                uint64_t,
                uint64_t,
                uint64_t length,
                moxygen::Payload initial,
                moxygen::Extensions
            ) -> ObjectResult {
              *remaining = length - (initial ? initial->computeChainDataLength() : 0);
              return folly::unit;
            }
        );
    ON_CALL(*consumer, objectPayload(_, _))
        .WillByDefault(
            [&ended, completed, remaining](moxygen::Payload payload, bool finFetch)
                -> folly::Expected<moxygen::ObjectPublishStatus, moxygen::MoQPublishError> {
              ended = ended || finFetch;
              *remaining -= payload ? payload->computeChainDataLength() : 0;
              if (*remaining > 0) {
                return moxygen::ObjectPublishStatus::IN_PROGRESS;
              }
              if (auto result = completed(); !result) {
                return folly::makeUnexpected(result.error());
              }
              return moxygen::ObjectPublishStatus::DONE;
            }
        );
    ON_CALL(*consumer, endOfFetch()).WillByDefault([&ended]() -> ObjectResult {
      ended = true;
      return folly::unit;
    });
    return consumer;
  }

  const moxygen::FullTrackName kTrack{
      moxygen::TrackNamespace(std::vector<std::string>{"fabric", "channel"}),
      "track"
  };
  folly::EventBase evb_;
  std::shared_ptr<moxygen::MoQFollyExecutorImpl> exec_;
  std::shared_ptr<MoqxRelay> relay_;
  LoopbackFabric fabric_{evb_};
  std::shared_ptr<LoopbackFabric::Node> client_;
  std::shared_ptr<LoopbackFabric::Node> server_;
  std::vector<std::shared_ptr<moxygen::Subscriber::PublishNamespaceHandle>> publishHandles_;
};

// Two FETCHes share the client's control channel. The serving relay answers each as it would
// any client session, opening its control channel back once and one channel per response.
TEST_P(FabricChannelSessionsTest, FetchesShareTheControlChannel) {
  auto publisher = std::make_shared<ThreeObjectPublisher>();
  publishOnServer(publisher);

  int objects1 = 0;
  int objects2 = 0;
  bool ended1 = false;
  bool ended2 = false;
  auto first = run(fetchFromServer(countingConsumer(objects1, ended1)));
  ASSERT_TRUE(first.hasValue()) << first.error().reasonPhrase;
  auto second = run(fetchFromServer(countingConsumer(objects2, ended2)));
  ASSERT_TRUE(second.hasValue()) << second.error().reasonPhrase;
  drain();

  EXPECT_EQ(publisher->fetches, 2);
  EXPECT_EQ(objects1, 3);
  EXPECT_EQ(objects2, 3);
  EXPECT_TRUE(ended1);
  EXPECT_TRUE(ended2);
  EXPECT_EQ(client_->sessions->sessionCount(), 1);
  EXPECT_EQ(server_->sessions->sessionCount(), 1);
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
}

// TRACK_STATUS and its reply ride the control channels alone.
TEST_P(FabricChannelSessionsTest, TrackStatusSharesTheControlChannel) {
  auto publisher = std::make_shared<ThreeObjectPublisher>();
  publishOnServer(publisher);

  for (int i = 0; i < 2; ++i) {
    auto result = run(trackStatusFromServer());
    ASSERT_TRUE(result.hasValue()) << result.error().reasonPhrase;
    ASSERT_TRUE(result->largest.has_value());
    EXPECT_EQ(*result->largest, (moxygen::AbsoluteLocation{0, 2}));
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
}

// Control frames and preambles split at every byte still parse.
TEST_P(FabricChannelSessionsTest, OneByteChunksStillCarryTheSession) {
  fabric_.oneByteChunks = true;
  auto publisher = std::make_shared<ThreeObjectPublisher>();
  publishOnServer(publisher);

  auto status = run(trackStatusFromServer());
  ASSERT_TRUE(status.hasValue()) << status.error().reasonPhrase;
  int objects = 0;
  bool ended = false;
  auto fetch = run(fetchFromServer(countingConsumer(objects, ended)));
  ASSERT_TRUE(fetch.hasValue()) << fetch.error().reasonPhrase;
  drain();
  EXPECT_EQ(objects, 3);
  EXPECT_TRUE(ended);
}

TEST_P(FabricChannelSessionsTest, FetchOfAnUnknownTrackGetsTheRelaysError) {
  int objects = 0;
  bool ended = false;
  auto result = run(fetchFromServer(countingConsumer(objects, ended)));
  ASSERT_FALSE(result.hasValue());
  EXPECT_EQ(objects, 0);
  EXPECT_EQ(server_->sessions->sessionCount(), 1);
}

TEST_P(FabricChannelSessionsTest, ScopeWithoutServiceRefusesTheSession) {
  auto session = run(folly::coro::co_invoke([&]() -> folly::coro::Task<bool> {
    auto attempt =
        co_await folly::coro::co_awaitTry(client_->sessions->clientSession(kServerNode, kScope + 1)
        );
    co_return attempt.hasValue();
  }));
  EXPECT_FALSE(session);
  drain();
  EXPECT_EQ(server_->sessions->sessionCount(), 0);
  EXPECT_EQ(client_->sessions->sessionCount(), 0);
}

TEST_P(FabricChannelSessionsTest, ClosingTheSessionsReleasesEveryChannel) {
  auto publisher = std::make_shared<ThreeObjectPublisher>();
  publishOnServer(publisher);
  int objects = 0;
  bool ended = false;
  ASSERT_TRUE(run(fetchFromServer(countingConsumer(objects, ended))).hasValue());
  drain();

  client_->sessions->closeAll();
  drain();
  EXPECT_EQ(client_->sessions->sessionCount(), 0);
  EXPECT_EQ(server_->sessions->sessionCount(), 0);
  EXPECT_EQ(fabric_.openChannels(), 0);
}

// A node that restarts opens a new session before this node sees the old one end. Its control
// channel replaces the stale session instead of being refused.
TEST_P(FabricChannelSessionsTest, RestartedNodeReplacesItsStaleSession) {
  auto publisher = std::make_shared<ThreeObjectPublisher>();
  publishOnServer(publisher);
  int objects1 = 0;
  bool ended1 = false;
  ASSERT_TRUE(run(fetchFromServer(countingConsumer(objects1, ended1))).hasValue());
  drain();

  // The old process sends nothing more, as after a crash, and its channels stay open.
  auto crashed = std::exchange(
      client_->sessions,
      std::make_shared<FabricChannelSessions>(client_, exec_, nullptr, GetParam())
  );
  int objects2 = 0;
  bool ended2 = false;
  auto second = run(fetchFromServer(countingConsumer(objects2, ended2)));
  ASSERT_TRUE(second.hasValue()) << second.error().reasonPhrase;
  drain();
  EXPECT_EQ(objects2, 3);
  EXPECT_TRUE(ended2);
  EXPECT_EQ(publisher->fetches, 2);
  EXPECT_EQ(server_->sessions->sessionCount(), 1);

  crashed->closeAll();
  drain();
}

// A response channel carries the FETCH's priority, so it competes with object streams as an
// object of that priority does. The control channel goes ahead of it.
TEST_P(FabricChannelSessionsTest, ResponseChannelTakesTheFetchPriority) {
  publishOnServer(std::make_shared<ThreeObjectPublisher>());
  constexpr uint8_t kPriority = 64;
  int objects = 0;
  bool ended = false;
  auto fetch = run(fetchFromServer(countingConsumer(objects, ended), kPriority));
  ASSERT_TRUE(fetch.hasValue()) << fetch.error().reasonPhrase;
  drain();
  ASSERT_EQ(server_->opened.size(), 2);
  EXPECT_EQ(server_->opened[1], moq::fabric::DataType::kFetchNewStream);
  EXPECT_EQ(server_->priorities[1], kPriority);
  EXPECT_LT(server_->priorities[0], kPriority);
}

// A FETCH response stops writing while the queued channel bytes are over the budget, and
// resumes once they drain.
TEST_P(FabricChannelSessionsTest, ResponseWaitsForTheChannelBudget) {
  publishOnServer(std::make_shared<PacedPublisher>(exec_.get()));
  server_->writable = false;
  int objects = 0;
  bool ended = false;
  auto fetch = run(fetchFromServer(countingConsumer(objects, ended)));
  ASSERT_TRUE(fetch.hasValue()) << fetch.error().reasonPhrase;
  drain();
  // The serving node holds the objects until the budget drains.
  EXPECT_EQ(objects, 0);
  EXPECT_FALSE(ended);

  server_->writable = true;
  server_->sessions->onChannelsWritable();
  drain();
  EXPECT_EQ(objects, 3);
  EXPECT_TRUE(ended);
}

// A requesting consumer that reports BLOCKED stops the serving node once the stream's window
// is full. The rest of the FETCH arrives when the consumer is ready.
TEST_P(FabricChannelSessionsTest, BlockedRequesterStallsTheServingNode) {
  constexpr uint64_t kObjects = 32;
  auto publisher = std::make_shared<PacedPublisher>(exec_.get(), kObjects, 512 * 1024);
  publishOnServer(publisher);
  int objects = 0;
  bool ended = false;
  // The consumer reports BLOCKED when the first object completes.
  auto consumer = countingConsumer(objects, ended, [](int count) -> ObjectResult {
    if (count == 1) {
      return folly::makeUnexpected(moxygen::MoQPublishError(moxygen::MoQPublishError::BLOCKED));
    }
    return folly::unit;
  });
  folly::Promise<uint64_t> ready;
  ON_CALL(*consumer, awaitReadyToConsume())
      .WillByDefault(
          [&ready]() -> folly::Expected<folly::SemiFuture<uint64_t>, moxygen::MoQPublishError> {
            return ready.getSemiFuture();
          }
      );
  auto fetch = run(fetchFromServer(consumer));
  ASSERT_TRUE(fetch.hasValue()) << fetch.error().reasonPhrase;
  drain();
  EXPECT_EQ(objects, 1);
  EXPECT_LT(*publisher->written, kObjects);
  EXPECT_FALSE(ended);

  ready.setValue(0);
  for (int i = 0; i < 20 && !ended; ++i) {
    drain();
  }
  EXPECT_EQ(objects, kObjects);
  EXPECT_TRUE(ended);
}

// The serving relay does not send a peer node's FETCH back out to the fabric, even with a
// fabric route for the track: the FETCH fails there.
TEST_P(FabricChannelSessionsTest, PeerFetchIsNotSentBackToTheFabric) {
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

  // A local client's FETCH is sent to the fabric, which has no node for it in this test.
  auto local =
      run(folly::coro::co_invoke([&]() -> folly::coro::Task<moxygen::Publisher::FetchResult> {
        auto info = std::make_shared<ParticipantInfo>();
        info->sessionId = makeSessionId();
        info->version = kFabricChannelVersion;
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
  ASSERT_FALSE(peer.hasValue());
  EXPECT_EQ(peer.error().errorCode, moxygen::FetchErrorCode::DOES_NOT_EXIST);
  EXPECT_EQ(peer.error().reasonPhrase, "no upstream for fetch");
  EXPECT_EQ(objects, 0);

  relay_->setPeering(nullptr);
  core->disarm();
  drain();
}

INSTANTIATE_TEST_SUITE_P(
    SupportedDrafts,
    FabricChannelSessionsTest,
    ::testing::ValuesIn(moxygen::kSupportedVersions),
    [](const ::testing::TestParamInfo<uint64_t>& info) {
      return "Draft" + std::to_string(moxygen::getDraftMajorVersion(info.param));
    }
);

// A requesting node on a draft the serving node does not support.
using FabricChannelUnsupportedDraftTest = FabricChannelSessionsTest;

TEST_P(FabricChannelUnsupportedDraftTest, RefusesTheSession) {
  auto publisher = std::make_shared<ThreeObjectPublisher>();
  publishOnServer(publisher);
  auto session = run(folly::coro::co_invoke([&]() -> folly::coro::Task<bool> {
    auto attempt =
        co_await folly::coro::co_awaitTry(client_->sessions->clientSession(kServerNode, kScope));
    co_return attempt.hasValue();
  }));
  EXPECT_FALSE(session);
  drain();
  EXPECT_EQ(server_->sessions->sessionCount(), 0);
  EXPECT_EQ(client_->sessions->sessionCount(), 0);
  EXPECT_EQ(fabric_.openChannels(), 0);
}

INSTANTIATE_TEST_SUITE_P(
    NewerDraft,
    FabricChannelUnsupportedDraftTest,
    ::testing::Values(kFabricChannelVersion + 1)
);

} // namespace
} // namespace openmoq::moqx
