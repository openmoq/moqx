/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include "fabric/FabricAnnouncer.h"
#include "relay/Participant.h"

#include <folly/Executor.h>
#include <folly/coro/Promise.h>
#include <folly/coro/Task.h>
#include <moxygen/MoQConsumers.h>
#include <moxygen/Publisher.h>

#include <memory>
#include <optional>
#include <vector>

namespace openmoq::moqx {

// TRACK_STATUS and FETCH between this relay and the node that announced a track.

folly::coro::Task<moxygen::Publisher::TrackStatusResult> requestPeerTrackStatus(
    std::shared_ptr<FabricAnnouncer> announcer,
    FabricAnnouncer::Scope scope,
    moxygen::TrackStatus req
);

folly::coro::Task<void> answerPeerTrackStatus(
    std::shared_ptr<moxygen::Publisher> relay,
    Participant participant,
    std::shared_ptr<FabricAnnouncer> announcer,
    moq::fabric::PeerRequest request,
    moxygen::FullTrackName ftn
);

// A FETCH sent to the peer that announced its track. Its state is used only on the worker. Data
// reaches the consumer as it arrives, before FETCH_OK too, as a MoQT session delivers it. Once the
// fetch is answered with an error, the consumer is not called again.
class FabricFetchReceiver : public FabricRequest,
                            public std::enable_shared_from_this<FabricFetchReceiver> {
public:
  // On the worker. The consumer is called there.
  static folly::Expected<std::shared_ptr<FabricFetchReceiver>, moxygen::FetchError> send(
      const std::shared_ptr<FabricAnnouncer>& announcer,
      FabricAnnouncer::Scope scope,
      std::shared_ptr<folly::Executor> worker,
      const moxygen::Fetch& req,
      std::shared_ptr<moxygen::FetchConsumer> consumer
  );

  FabricFetchReceiver(
      std::shared_ptr<folly::Executor> worker,
      std::weak_ptr<FabricAnnouncer> announcer,
      moxygen::RequestID requestID,
      std::shared_ptr<moxygen::FetchConsumer> consumer
  );

  // FETCH_OK or the error that came first.
  folly::coro::Task<moxygen::Publisher::FetchResult> answer();
  // On the worker. The consumer is not called again.
  void cancel();
  // Queues cancel(), so it runs after any consumer call in progress returns. The consumer can
  // still get the rest of the data that is being delivered.
  void requestCancel();
  // On the worker. Ends the fetch at both ends.
  void abort();

  void onFetchOk(const moq::fabric::FetchOk& ok) override;
  void onFetchData(std::shared_ptr<const std::vector<uint8_t>> data) override;
  void onFetchEnd(bool reset) override;
  void onError(const moq::fabric::RequestError& error) override;

private:
  void post(folly::Function<void(FabricFetchReceiver&)> fn);
  void handleOk(const moq::fabric::FetchOk& ok);
  void handleEnd(bool reset);
  void ingest(std::shared_ptr<const std::vector<uint8_t>> data, bool end);
  // Answers a fetch still waiting for FETCH_OK with error, and resets a stream in use.
  void fail(const moq::fabric::RequestError& error, bool cancelAtPeer);
  // reset resets the consumer.
  void closeStream(bool reset);

  std::shared_ptr<folly::Executor> worker_;
  std::weak_ptr<FabricAnnouncer> announcer_;
  moxygen::RequestID requestID_;
  // Set until FETCH_OK or an error answers the fetch.
  std::optional<folly::coro::Promise<moxygen::Publisher::FetchResult>> fetchOk_;
  std::optional<folly::coro::Future<moxygen::Publisher::FetchResult>> fetchOkFuture_;
  // Set while the stream is open. FETCH_OK and the end of the stream can come in either order.
  // consumer_ outlives reader_ only when the stream was reset before the consumer saw it.
  std::shared_ptr<moxygen::FetchConsumer> consumer_;
  std::unique_ptr<FabricFetchReader> reader_;
  bool consumerUsed_{false};
};

// The relay's consumer for a FETCH a peer sent here. It writes the fetch stream back to the
// peer. Every call runs on the worker.
class FabricFetchSink : public moxygen::FetchConsumer,
                        public std::enable_shared_from_this<FabricFetchSink> {
public:
  static std::shared_ptr<FabricFetchSink> serve(
      std::shared_ptr<FabricAnnouncer> announcer,
      moq::fabric::PeerRequest request,
      moxygen::FullTrackName ftn,
      const moq::fabric::FetchParams& params,
      std::shared_ptr<moxygen::Publisher> relay,
      Participant participant,
      folly::Executor* worker
  );

  FabricFetchSink(
      std::weak_ptr<FabricAnnouncer> announcer,
      moq::fabric::PeerRequest request,
      moxygen::GroupOrder order
  );

  // The peer cancelled the fetch.
  void cancel();
  // Ends the fetch at both ends.
  void abort();

  folly::Expected<folly::Unit, moxygen::MoQPublishError> object(
      uint64_t groupID,
      uint64_t subgroupID,
      uint64_t objectID,
      moxygen::Payload payload,
      moxygen::Extensions extensions,
      bool finFetch,
      bool forwardingPreferenceIsDatagram
  ) override;
  folly::Expected<folly::Unit, moxygen::MoQPublishError> beginObject(
      uint64_t groupID,
      uint64_t subgroupID,
      uint64_t objectID,
      uint64_t length,
      moxygen::Payload initialPayload,
      moxygen::Extensions extensions
  ) override;
  folly::Expected<moxygen::ObjectPublishStatus, moxygen::MoQPublishError>
  objectPayload(moxygen::Payload payload, bool finFetch) override;
  folly::Expected<folly::Unit, moxygen::MoQPublishError>
  endOfGroup(uint64_t groupID, uint64_t subgroupID, uint64_t objectID, bool finFetch) override;
  folly::Expected<folly::Unit, moxygen::MoQPublishError>
  endOfTrackAndGroup(uint64_t groupID, uint64_t subgroupID, uint64_t objectID) override;
  folly::Expected<folly::Unit, moxygen::MoQPublishError> endOfFetch() override;
  void reset(moxygen::ResetStreamErrorCode error) override;
  folly::Expected<folly::SemiFuture<uint64_t>, moxygen::MoQPublishError>
  awaitReadyToConsume() override;
  // endOfUnknownRange keeps the no-op default. moxygen's fetch writer does not write End of
  // Unknown Range, and a client session's fetch drops it the same way.

private:
  static folly::coro::Task<void>
  run(std::shared_ptr<FabricFetchSink> self,
      moxygen::Fetch req,
      std::shared_ptr<moxygen::Publisher> relay,
      Participant participant);
  folly::Expected<folly::Unit, moxygen::MoQPublishError> emit(FabricObject object, bool finFetch);
  folly::Expected<folly::Unit, moxygen::MoQPublishError> oversized();
  void end(bool reset);

  std::weak_ptr<FabricAnnouncer> announcer_;
  moq::fabric::PeerRequest request_;
  FabricFetchWriter writer_;
  PartialObject pending_;
  // Set while the relay's fetch runs. It can hold this sink, so it is dropped at the end.
  std::shared_ptr<moxygen::Publisher::FetchHandle> handle_;
  // Closed: the relay rejected the fetch, or the peer cancelled it or detached. Later calls do
  // not send to the peer.
  enum class Reply { Pending, Accepted, Closed } reply_{Reply::Pending};
  // FETCH_OK and the end of the stream can come in either order.
  bool streamEnded_{false};
};

} // namespace openmoq::moqx
