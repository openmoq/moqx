/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "SubscriptionRegistry.h"
#include "relay/TopNFilter.h"

#include <folly/coro/BlockingWait.h>
#include <folly/executors/InlineExecutor.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/io/async/EventBase.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <moxygen/relay/MoQForwarder.h>

using namespace testing;
using namespace moxygen;
using namespace openmoq::moqx;

namespace {

const TrackNamespace kTestNs{{"test", "namespace"}};
const FullTrackName kFtn{kTestNs, "track1"};

// Minimal chain for subscribe-path tests (no TopNFilter needed).
SubscriptionRegistry::FilterChainResult subscribeChain(std::shared_ptr<MoQForwarder> f) {
  return {std::static_pointer_cast<TrackConsumer>(f), nullptr};
}

// The upstream's facts. A release runs on the handle's own executor, not on this one.
std::shared_ptr<const ParticipantInfo> upstreamInfo() {
  return std::make_shared<const ParticipantInfo>(
      ParticipantInfo{.executor = &folly::InlineExecutor::instance()}
  );
}

Participant upstreamParticipant(std::shared_ptr<const ParticipantInfo> info = upstreamInfo()) {
  return Participant(std::move(info), nullptr, nullptr);
}

// The relay exec owns the forwarder in every non-LF mode; these tests model that.
std::optional<SubscriptionRegistry::FirstSource> ownedRef(const std::shared_ptr<MoQForwarder>& f) {
  return SubscriptionRegistry::FirstSource{ForwarderRef::owned(f), upstreamParticipant()};
}

std::optional<SubscriptionRegistry::FirstSource> noRef(const std::shared_ptr<MoQForwarder>&) {
  return std::nullopt;
}

// Owns the handle for the call, since complete() takes it by reference.
SubscriptionRegistry::PendingEntry::Completion complete(
    SubscriptionRegistry::PendingEntry& pending,
    ExecBound<std::shared_ptr<moxygen::Publisher::SubscriptionHandle>> handle,
    RequestID requestID
) {
  return pending.complete(handle, requestID);
}

constexpr auto kLive = SubscriptionRegistry::PendingEntry::Completion::Live;
constexpr auto kGone = SubscriptionRegistry::PendingEntry::Completion::Gone;

// A PUBLISH's entry, completed as the relay does once the publisher's forwarder is installed.
SubscriptionRegistry::PublishEntry publishEntry(
    SubscriptionRegistry& registry,
    ForwarderRef forwarder,
    Participant publisher,
    RequestID requestID,
    folly::FunctionRef<SubscriptionRegistry::FilterChainResult()> chain
) {
  auto entry =
      registry.createFromPublish(kFtn, {std::move(forwarder), std::move(publisher)}, chain);
  EXPECT_EQ(complete(entry.pending, {}, requestID), kLive);
  return entry;
}

// LF mode: the entry holds only a weak ref, and the publisher exec's registry is what
// keeps the forwarder alive. Nothing here plays that part, so the forwarder can die
// while the entry is still present.
std::optional<SubscriptionRegistry::FirstSource> remoteRef(const std::shared_ptr<MoQForwarder>& f) {
  return SubscriptionRegistry::FirstSource{
      ForwarderRef::remote(f, folly::getKeepAliveToken(&folly::InlineExecutor::instance())),
      upstreamParticipant()
  };
}

// Chain for publish-path tests: createFromPublish dereferences topNFilter.
SubscriptionRegistry::FilterChainResult publishChain() {
  auto filter = std::make_shared<TopNFilter>(kFtn, nullptr);
  return {nullptr, filter};
}

} // namespace

// === Subscribe path ===

TEST(SubscriptionRegistryTest, AwaitSubsequentSucceeds) {
  SubscriptionRegistry registry;
  auto first = std::get<SubscriptionRegistry::FirstSubscriber>(
      registry.getOrCreateFromSubscribe(kFtn, nullptr, subscribeChain, ownedRef)
  );
  auto task = std::get<folly::coro::Task<SubscriptionRegistry::SubsequentSubscriber>>(
      registry.getOrCreateFromSubscribe(kFtn, nullptr, subscribeChain, ownedRef)
  );

  EXPECT_EQ(complete(first.pending, {}, RequestID(0)), kLive);

  folly::EventBase evb;
  auto sub = folly::coro::blockingWait(std::move(task), &evb);
  EXPECT_EQ(sub.forwarder.getIfOwned(), first.forwarder);
}

TEST(SubscriptionRegistryTest, DeclinedRefMakerCreatesNothing) {
  SubscriptionRegistry registry;
  auto result = registry.getOrCreateFromSubscribe(kFtn, nullptr, subscribeChain, noRef);

  EXPECT_TRUE(std::holds_alternative<SubscriptionRegistry::NoPublisher>(result));
  EXPECT_FALSE(registry.exists(kFtn));
}

// === PendingEntry ===

TEST(SubscriptionRegistryTest, PendingDestructorRemovesEntry) {
  SubscriptionRegistry registry;
  {
    auto result = registry.getOrCreateFromSubscribe(kFtn, nullptr, subscribeChain, ownedRef);
    ASSERT_TRUE(std::holds_alternative<SubscriptionRegistry::FirstSubscriber>(result));
    // drops result without calling complete() → destructor calls fail()
  }
  EXPECT_FALSE(registry.exists(kFtn));
}

TEST(SubscriptionRegistryTest, PendingDestructorFailsSubsequentSubscriber) {
  SubscriptionRegistry registry;
  auto first = std::get<SubscriptionRegistry::FirstSubscriber>(
      registry.getOrCreateFromSubscribe(kFtn, nullptr, subscribeChain, ownedRef)
  );
  auto task = std::get<folly::coro::Task<SubscriptionRegistry::SubsequentSubscriber>>(
      registry.getOrCreateFromSubscribe(kFtn, nullptr, subscribeChain, ownedRef)
  );

  // Move pending out and drop it — destructor fails it, setting an exception on promise.
  {
    auto drop = std::move(first.pending);
  }

  folly::EventBase evb;
  EXPECT_THROW(folly::coro::blockingWait(std::move(task), &evb), std::runtime_error);
}

TEST(SubscriptionRegistryTest, PendingCompleteReportsAGoneEntry) {
  SubscriptionRegistry registry;
  auto first = std::get<SubscriptionRegistry::FirstSubscriber>(
      registry.getOrCreateFromSubscribe(kFtn, nullptr, subscribeChain, ownedRef)
  );

  registry.remove(kFtn); // the entry is removed mid-subscribe

  EXPECT_EQ(complete(first.pending, {}, RequestID(0)), kGone);
}

// Regression: awaitSubsequent must re-find after suspension; erased entry throws.
TEST(SubscriptionRegistryTest, AwaitSubsequentHandlesErasedEntry) {
  SubscriptionRegistry registry;

  auto token1 = registry.getOrCreateFromSubscribe(kFtn, nullptr, subscribeChain, ownedRef);
  ASSERT_TRUE(std::holds_alternative<SubscriptionRegistry::FirstSubscriber>(token1));
  auto& first = std::get<SubscriptionRegistry::FirstSubscriber>(token1);

  auto token2 = registry.getOrCreateFromSubscribe(
      kFtn,
      /*callback=*/nullptr,
      [](std::shared_ptr<MoQForwarder>) -> SubscriptionRegistry::FilterChainResult {
        return {nullptr, nullptr};
      },
      ownedRef
  );
  ASSERT_TRUE(
      std::holds_alternative<folly::coro::Task<SubscriptionRegistry::SubsequentSubscriber>>(token2)
  );
  auto subsequentTask =
      std::move(std::get<folly::coro::Task<SubscriptionRegistry::SubsequentSubscriber>>(token2));

  // Upstream subscribe succeeds — fulfills the promise.
  EXPECT_EQ(complete(first.pending, {}, RequestID(0)), kLive);

  // Entry is erased before the subsequent coroutine resumes.
  registry.remove(kFtn);

  folly::EventBase evb;
  EXPECT_THROW(folly::coro::blockingWait(std::move(subsequentTask), &evb), std::runtime_error);
}

// === Publish path ===

TEST(SubscriptionRegistryTest, CreateFromPublishEvictsSubscribeEntry) {
  SubscriptionRegistry registry;
  auto first = std::get<SubscriptionRegistry::FirstSubscriber>(
      registry.getOrCreateFromSubscribe(kFtn, nullptr, subscribeChain, ownedRef)
  );
  auto originalForwarder = first.forwarder;
  complete(first.pending, {}, RequestID(0));

  auto newForwarder = std::make_shared<MoQForwarder>(kFtn, std::nullopt);
  auto entry = publishEntry(
      registry,
      ForwarderRef::owned(newForwarder),
      upstreamParticipant(),
      RequestID(1),
      publishChain
  );

  ASSERT_TRUE(entry.evicted.has_value());
  EXPECT_EQ(entry.evicted->forwarder.getIfOwned(), originalForwarder);
  EXPECT_EQ(registry.getForwarderRef(kFtn).getIfOwned(), newForwarder);
}

TEST(SubscriptionRegistryTest, EvictedHandleReleasesOnItsExecutor) {
  struct Handle : Publisher::SubscriptionHandle {
    void unsubscribe(moxygen::ResetStreamErrorCode) override {}
    folly::coro::Task<RequestUpdateResult> requestUpdate(RequestUpdate) override {
      co_return RequestOk{};
    }
  };
  SubscriptionRegistry registry;
  auto first = std::get<SubscriptionRegistry::FirstSubscriber>(
      registry.getOrCreateFromSubscribe(kFtn, nullptr, subscribeChain, ownedRef)
  );
  folly::ManualExecutor upstreamExec;
  auto handle = std::make_shared<Handle>();
  std::weak_ptr<Handle> released = handle;
  complete(first.pending, {std::move(handle), &upstreamExec}, RequestID(0));

  auto entry = publishEntry(
      registry,
      ForwarderRef::owned(std::make_shared<MoQForwarder>(kFtn, std::nullopt)),
      upstreamParticipant(),
      RequestID(1),
      publishChain
  );
  ASSERT_TRUE(entry.evicted.has_value());
  ASSERT_EQ(entry.evicted->sources.size(), 1u);
  EXPECT_TRUE(entry.evicted->sources.front().handle);

  entry.evicted.reset();
  EXPECT_FALSE(released.expired()) << "released off its executor";
  upstreamExec.drain();
  EXPECT_TRUE(released.expired());
}

// Cleanup keys off identity, not liveness. In LF mode the forwarder can already be gone
// by the time the pending token resolves, and that is exactly when the entry most needs
// erasing: leaving it behind strands an unfulfilled promise that every later subscriber
// waits on forever.
TEST(SubscriptionRegistryTest, PendingDestructorRemovesEntryAfterRemoteForwarderDies) {
  SubscriptionRegistry registry;
  auto first = std::get<SubscriptionRegistry::FirstSubscriber>(
      registry.getOrCreateFromSubscribe(kFtn, nullptr, subscribeChain, remoteRef)
  );
  auto waiter = std::get<folly::coro::Task<SubscriptionRegistry::SubsequentSubscriber>>(
      registry.getOrCreateFromSubscribe(kFtn, nullptr, subscribeChain, remoteRef)
  );

  std::weak_ptr<MoQForwarder> died = first.forwarder;
  first.forwarder.reset();
  first.consumer.reset();
  ASSERT_TRUE(died.expired()) << "the entry holds only a weak ref";
  ASSERT_TRUE(registry.exists(kFtn));

  {
    auto dropped = std::move(first.pending);
  }

  EXPECT_FALSE(registry.exists(kFtn)) << "erased even though its forwarder is gone";
  folly::EventBase evb;
  EXPECT_THROW(folly::coro::blockingWait(std::move(waiter), &evb), std::runtime_error);
}

// === onPublisherTerminated ===

TEST(SubscriptionRegistryTest, OnPublisherTerminatedErasesEmptyEntry) {
  SubscriptionRegistry registry;
  auto forwarder = std::make_shared<MoQForwarder>(kFtn, std::nullopt);
  publishEntry(
      registry,
      ForwarderRef::owned(forwarder),
      upstreamParticipant(),
      RequestID(0),
      publishChain
  );

  auto result = registry.onPublisherTerminated(kFtn);
  EXPECT_FALSE(static_cast<bool>(result));
  EXPECT_FALSE(registry.exists(kFtn));
}

// === removeSourcesIf ===

// An entry still waiting for its first SUBSCRIBE_OK has no source to match.
TEST(SubscriptionRegistryTest, RemoveSourcesIfErasesAnEntryLeftWithoutSources) {
  SubscriptionRegistry registry;
  auto upstream = upstreamInfo();
  publishEntry(
      registry,
      ForwarderRef::owned(std::make_shared<MoQForwarder>(kFtn, std::nullopt)),
      upstreamParticipant(upstream),
      RequestID(3),
      publishChain
  );
  const FullTrackName pendingFtn{kTestNs, "pending"};
  auto pending = std::get<SubscriptionRegistry::FirstSubscriber>(
      registry.getOrCreateFromSubscribe(pendingFtn, nullptr, subscribeChain, ownedRef)
  );

  auto removed = registry.removeSourcesIf([&](const auto&, const auto& source) {
    return source.participant.info == upstream;
  });
  ASSERT_EQ(removed.size(), 1u);
  EXPECT_EQ(removed[0].ftn, kFtn);
  EXPECT_EQ(removed[0].source.requestID, RequestID(3));
  EXPECT_TRUE(removed[0].isPublish);
  EXPECT_TRUE(removed[0].entryErased);
  EXPECT_FALSE(registry.exists(kFtn));
  EXPECT_TRUE(registry.exists(pendingFtn));
}

TEST(SubscriptionRegistryTest, RemoveSourcesIfKeepsUnmatchedEntries) {
  SubscriptionRegistry registry;
  publishEntry(
      registry,
      ForwarderRef::owned(std::make_shared<MoQForwarder>(kFtn, std::nullopt)),
      upstreamParticipant(),
      RequestID(0),
      publishChain
  );
  EXPECT_TRUE(registry.removeSourcesIf([](const auto&, const auto&) { return false; }).empty());
  EXPECT_EQ(registry.upstreamSessionId(kFtn), upstreamInfo()->sessionId);
}

// === Activity target ===

// A publisher's filter chain can outlive its entry, so an erased entry must stop being the
// filter's activity target. Under ASAN, a write to the erased entry is a heap-use-after-free.
TEST(SubscriptionRegistryTest, ErasedEntryIsNotActivityTarget) {
  constexpr uint64_t kProp = 0x10;
  Extensions ext;
  ext.insertMutableExtension(Extension{kProp, 1});

  auto publishWithFilter = [](SubscriptionRegistry& registry, std::shared_ptr<TopNFilter>& out) {
    publishEntry(
        registry,
        ForwarderRef::owned(std::make_shared<MoQForwarder>(kFtn, std::nullopt)),
        upstreamParticipant(),
        RequestID(0),
        [&out] {
          out = std::make_shared<TopNFilter>(kFtn, nullptr);
          out->registerObserver(kProp, PropertyObserver{});
          return SubscriptionRegistry::FilterChainResult{nullptr, out};
        }
    );
  };

  {
    SubscriptionRegistry registry;
    std::shared_ptr<TopNFilter> replaced, replacement;
    publishWithFilter(registry, replaced);
    publishWithFilter(registry, replacement);
    replaced->checkProperties(ext);
  }
  {
    SubscriptionRegistry registry;
    std::shared_ptr<TopNFilter> removed;
    publishWithFilter(registry, removed);
    registry.remove(kFtn);
    removed->checkProperties(ext);
  }
}
