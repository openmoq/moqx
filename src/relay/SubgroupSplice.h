/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <folly/small_vector.h>
#include <moxygen/MoQConsumers.h>
#include <moxygen/events/MoQExecutor.h>
#include <quic/common/CircularDeque.h>
#include <quic/common/events/QuicEventBase.h>

#include <chrono>
#include <iosfwd>
#include <memory>
#include <optional>
#include <variant>

namespace openmoq::moqx {

// One downstream subgroup fed by the streams that several sources send for it.
// Each object goes downstream once, and a partly sent object continues from
// another input stream's bytes.
//
// The downstream stream follows one input stream at a time. Another input
// stream takes over at the next object, or after a jump when its previous
// object is the last one forwarded. Any other jump is held until no open input
// stream can fill the gap or the hold timeout fires. The downstream stream then
// resets and reopens with the lowest held object.
//
// Confined to one executor.
class SubgroupSplice {
public:
  using InputId = uint64_t;
  // (group, subgroup)
  using Key = std::pair<uint64_t, uint64_t>;

  // An input stream: its slot in this subgroup and the slot's generation.
  struct InputStreamRef {
    uint32_t index;
    uint32_t generation;
    bool operator==(const InputStreamRef&) const = default;
  };

  struct ObjectEvent {
    uint64_t id;
    moxygen::Payload payload;
    moxygen::Extensions extensions;
    bool fin;
  };
  struct BeginObjectEvent {
    uint64_t id;
    uint64_t length;
    moxygen::Payload initial;
    uint64_t initialLength;
    moxygen::Extensions extensions;
  };
  struct PayloadEvent {
    moxygen::Payload payload;
    uint64_t length;
    bool fin;
  };
  struct StatusEvent {
    uint64_t id;
    bool endOfTrack;
  };
  struct EndEvent {};
  struct ResetEvent {
    moxygen::ResetStreamErrorCode code;
  };

  class Owner {
  public:
    virtual ~Owner() = default;
    virtual const moxygen::FullTrackName& trackName() const = 0;
    virtual folly::Expected<std::shared_ptr<moxygen::SubgroupConsumer>, moxygen::MoQPublishError>
    openDownstream(
        const SubgroupSplice& subgroup,
        moxygen::TrackConsumer::BeginSubgroupOptions options
    ) = 0;
    // A growing change comes from a new held event and may take the total past the budget.
    virtual void heldBytesChanged(SubgroupSplice& subgroup, int64_t delta, bool growing) = 0;
    // Only for a subgroup outside the dedup window.
    virtual void becameRemovable(SubgroupSplice& subgroup) = 0;
  };

  SubgroupSplice(
      Owner& owner,
      moxygen::MoQExecutor& timerExec,
      std::chrono::milliseconds holdTimeout,
      Key key,
      moxygen::Priority priority,
      moxygen::TrackConsumer::BeginSubgroupOptions options
  );

  SubgroupSplice(const SubgroupSplice&) = delete;
  SubgroupSplice& operator=(const SubgroupSplice&) = delete;

  // Opens the downstream subgroup with its first input stream.
  folly::Expected<InputStreamRef, moxygen::MoQPublishError> open(InputId input);
  // Adds an input stream, replacing that input's earlier one. A Reset subgroup reopens with it.
  folly::Expected<InputStreamRef, moxygen::MoQPublishError> addInputStream(InputId input);

  template <typename E>
  folly::Expected<folly::Unit, moxygen::MoQPublishError> onEvent(InputStreamRef ref, E&& event);

  bool hasOpenInputStream(InputId input);
  void resetInputStream(InputId input);
  // Frees held bytes by reopening on the lowest held object, or else by closing the held input
  // streams.
  void freeHeldBytes();

  void checkpoint(InputStreamRef ref);
  folly::Expected<folly::SemiFuture<uint64_t>, moxygen::MoQPublishError> awaitReadyToConsume();

  // Source subgroup consumers that point here. The subgroup is not removed while any is left.
  void attach() { ++consumers_; }
  void detach();

  const Key& key() const { return key_; }
  moxygen::Priority priority() const { return priority_; }
  size_t heldBytes() const { return heldBytes_; }
  bool ended() const { return state_ == State::Ended; }
  bool removable() const { return state_ != State::Open && consumers_ == 0 && callDepth_ == 0; }
  void setOutsideWindow();

  // The track, group and subgroup, for logs.
  friend std::ostream& operator<<(std::ostream& os, const SubgroupSplice& subgroup);

private:
  class CallGuard;

  // A reset clears the held events, so it is never held itself.
  using Event = std::variant<ObjectEvent, BeginObjectEvent, PayloadEvent, StatusEvent, EndEvent>;

  // An object sent part way. offset counts the bytes received on an input
  // stream, or the bytes forwarded downstream.
  struct PartialObject {
    uint64_t id;
    uint64_t length;
    uint64_t offset;
  };

  // One input stream's held events and their size. The first event is always an object start.
  class HeldQueue {
  public:
    // Each change returns the bytes it added or freed.
    size_t push(Event event, bool front);
    std::pair<Event, size_t> pop();
    size_t clear();

    bool empty() const { return events_.empty(); }
    uint64_t frontObjectId() const;

  private:
    static size_t sizeOf(const Event& event);

    quic::CircularDeque<Event> events_;
    size_t bytes_{0};
  };

  struct InputStream {
    InputId input;
    // A source that begins the subgroup again reuses its slot with the next generation.
    uint32_t generation{0};
    bool open{true};
    std::optional<uint64_t> lastObjectId;
    std::optional<PartialObject> partialObject;
    // Events behind a jump that cannot go downstream yet.
    HeldQueue held;
  };

  class HoldTimer : public quic::QuicTimerCallback {
  public:
    explicit HoldTimer(SubgroupSplice& subgroup) : subgroup_(subgroup) {}
    void timeoutExpired() noexcept override;
    void callbackCanceled() noexcept override {}

  private:
    SubgroupSplice& subgroup_;
  };

  // Ended refuses every later call with error. Reset reopens for the next stream.
  enum class State { Open, Reset, Ended };
  enum class Disposition { Duplicate, Continue, Forward, Hold };
  enum class Processing { Processed, Held };
  using Result = folly::Expected<Processing, moxygen::MoQPublishError>;

  Disposition inputObjectDisposition(const InputStream& stream, uint64_t objectId) const;
  // Each processEvent leaves its event intact when the result is Held.
  Result processEvent(InputStream& stream, ObjectEvent& object);
  Result processEvent(InputStream& stream, BeginObjectEvent& begin);
  Result processEvent(InputStream& stream, PayloadEvent& payload);
  Result processEvent(InputStream& stream, StatusEvent& status);
  Result processEvent(InputStream& stream, EndEvent& end);
  Result processEvent(InputStream& stream, ResetEvent& reset);
  Result
  processObjectBytes(InputStream& stream, moxygen::Payload payload, uint64_t length, bool fin);
  Result inputStreamEnded(InputStream& stream);
  Result malformed(InputStream& stream, const char* msg);
  Result failed(moxygen::MoQPublishError err);
  moxygen::MoQPublishError endedError() const;
  void endSubgroup(State state);
  void closeInputStream(InputStream& stream, moxygen::ResetStreamErrorCode code);

  void drainHeld();
  void reopenOnLowestHeld(const char* reason);
  bool reopen(uint32_t index, const char* reason);
  void onHoldTimeout();
  // Returns false if the stream was closed to keep within the held-byte budget.
  bool pushHeld(InputStream& stream, Event event, bool front = false);
  Event popHeld(InputStream& stream);
  void clearHeld(InputStream& stream);
  void reportIfRemovable();

  InputStream* findInputStream(InputId input);
  InputStreamRef refOf(const InputStream& stream) const;

  Owner& owner_;
  moxygen::MoQExecutor& timerExec_;
  std::chrono::milliseconds holdTimeout_;
  Key key_;
  moxygen::Priority priority_;
  moxygen::TrackConsumer::BeginSubgroupOptions options_;

  State state_{State::Open};
  std::shared_ptr<moxygen::SubgroupConsumer> downstream_;
  // Set only when the subgroup failed. A clean end builds its error on demand.
  std::optional<moxygen::MoQPublishError> error_;
  // The last object completed downstream.
  std::optional<uint64_t> lastForwarded_;
  std::optional<PartialObject> downstreamPartial_;
  // The input stream that sent the last bytes forwarded.
  std::optional<InputStreamRef> followedStream_;

  folly::small_vector<InputStream, 2> inputStreams_;
  uint32_t openInputStreams_{0};
  uint32_t heldInputStreams_{0};
  size_t heldBytes_{0};

  uint32_t consumers_{0};
  // Calls running on this subgroup. A reset that arrives during one waits for it to return.
  uint32_t callDepth_{0};
  folly::small_vector<std::pair<InputStreamRef, moxygen::ResetStreamErrorCode>, 1> deferredResets_;
  HoldTimer holdTimer_{*this};
  bool draining_{false};
  bool outsideWindow_{false};
};

} // namespace openmoq::moqx
