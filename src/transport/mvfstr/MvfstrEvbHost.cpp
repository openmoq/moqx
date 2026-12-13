/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "transport/mvfstr/MvfstrEvbHost.h"

#include <algorithm>
#include <cerrno>
#include <string>
#include <utility>
#include <vector>

#include <folly/ScopeGuard.h>
#include <folly/String.h>
#include <folly/io/IOBuf.h>
#include <folly/io/async/EventHandler.h>
#include <folly/logging/xlog.h>

#include "moqx_mvfstr.h"

namespace openmoq::moqx::mvfstr {

// The persistent READ handler of one fd Rust registered: sets its bit and schedules the pump.
class MvfstrEvbHost::FdHandler : public folly::EventHandler {
public:
  FdHandler(MvfstrEvbHost& host, int fd, uint32_t bit)
      : folly::EventHandler(&host.evb_, folly::NetworkSocket::fromFd(fd)), host_(host), fd_(fd),
        bit_(bit) {}
  ~FdHandler() override { unregisterHandler(); }

  void handlerReady(uint16_t /*events*/) noexcept override { host_.markReady(bit_); }

  int fd() const { return fd_; }

private:
  MvfstrEvbHost& host_;
  const int fd_;
  const uint32_t bit_;
};

// The one-shot WRITE handler armed after EAGAIN: sets the fd's bit once and unregisters itself.
class MvfstrEvbHost::WriteHandler : public folly::EventHandler {
public:
  WriteHandler(MvfstrEvbHost& host, int fd, uint32_t bit)
      : folly::EventHandler(&host.evb_, folly::NetworkSocket::fromFd(fd)), host_(host), bit_(bit) {}
  ~WriteHandler() override { unregisterHandler(); }

  void handlerReady(uint16_t /*events*/) noexcept override { host_.markReady(bit_); }

private:
  MvfstrEvbHost& host_;
  const uint32_t bit_;
};

MvfstrEvbHost::MvfstrEvbHost(folly::EventBase& evb)
    : evb_(evb), counter_(*this, &MvfstrEvbHost::countIteration),
      pump_(*this, &MvfstrEvbHost::pump) {
  evb_.dcheckIsInEventBaseThread();
  evb_.runBeforeLoop(&counter_);
  const moqx_mvfstr_host_callbacks callbacks{
      &MvfstrEvbHost::registerFdCallback,
      &MvfstrEvbHost::watchWritableCallback,
      &MvfstrEvbHost::iobufReleaseCallback,
  };
  rustHost_ = moqx_mvfstr_host_new(&callbacks, this);
  if (rustHost_ == nullptr) {
    XLOG(ERR) << "mvfstr host: moqx_mvfstr_host_new failed";
  }
}

MvfstrEvbHost::~MvfstrEvbHost() {
  evb_.dcheckIsInEventBaseThread();
  pump_.cancelLoopCallback();
  discardBatch();
  // Rust drops its tasks and releases its fds' handlers through registerFd(-1, bit) here, while
  // this object is whole.
  moqx_mvfstr_host_free(std::exchange(rustHost_, nullptr));
  counter_.cancelLoopCallback();
  for (auto& writer : writers_) {
    writer.reset();
  }
  for (auto& reader : readers_) {
    reader.reset();
  }
}

moqx_mvfstr_host* MvfstrEvbHost::rustHost() const {
  return rustHost_;
}

uint64_t MvfstrEvbHost::iteration() const {
  return iteration_;
}

uint64_t MvfstrEvbHost::pumpCount() const {
  return pumps_;
}

uint64_t MvfstrEvbHost::readRegistrations() const {
  return readRegistrations_;
}

size_t MvfstrEvbHost::writeHandlersArmed() const {
  size_t armed = 0;
  for (const auto& writer : writers_) {
    armed += writer && writer->isHandlerRegistered();
  }
  return armed;
}

size_t MvfstrEvbHost::readHandlersRegistered() const {
  size_t registered = 0;
  for (const auto& reader : readers_) {
    registered += reader && reader->isHandlerRegistered();
  }
  return registered;
}

void MvfstrEvbHost::schedulePump() {
  evb_.runInLoop(&pump_, /*thisIteration=*/true);
}

bool MvfstrEvbHost::pumpNow() {
  evb_.dcheckIsInEventBaseThread();
  if (pumping_ || rustHost_ == nullptr || failed_) {
    return false;
  }
  pump();
  return true;
}

void MvfstrEvbHost::requestPump() {
  if (!pump_.isLoopCallbackScheduled()) {
    schedulePump();
  }
}

void MvfstrEvbHost::addClient(uint8_t tag, PumpClient* client) {
  clients_[tag] = ClientSlot{client, pumps_};
}

void MvfstrEvbHost::addPumpObserver(std::shared_ptr<PumpObserver> observer) {
  if (observer && std::find(observers_.begin(), observers_.end(), observer) == observers_.end()) {
    observers_.push_back(std::move(observer));
  }
}

void MvfstrEvbHost::removeClient(uint8_t tag) {
  clients_[tag] = ClientSlot{};
  for (auto& op : batch_.ops) {
    if (op.worker != tag) {
      continue;
    }
    op.worker = MOQX_MVFSTR_WORKER_NONE;
    if (op.kind != MOQX_MVFSTR_OP_WRITE && op.kind != MOQX_MVFSTR_OP_DATAGRAM) {
      continue;
    }
    for (uint32_t i = 0; i < op.parts_count; ++i) {
      const auto& part = batch_.parts[op.parts_first + i];
      if ((part.kind_and_len >> MOQX_MVFSTR_PART_KIND_SHIFT) != MOQX_MVFSTR_PART_PAYLOAD) {
        continue;
      }
      auto& payload = batch_.payloads[part.offset_or_index];
      if (payload.owner != nullptr) {
        iobufReleaseCallback(payload.owner);
      }
      payload = moqx_mvfstr_payload{};
    }
  }
}

int MvfstrEvbHost::registerFdCallback(void* cppHost, int fd, uint32_t bit) {
  return static_cast<MvfstrEvbHost*>(cppHost)->registerFd(fd, bit);
}

void MvfstrEvbHost::watchWritableCallback(void* cppHost, int fd) {
  static_cast<MvfstrEvbHost*>(cppHost)->watchWritable(fd);
}

void MvfstrEvbHost::iobufReleaseCallback(void* owner) {
  delete static_cast<folly::IOBuf*>(owner);
}

int MvfstrEvbHost::registerFd(int fd, uint32_t bit) {
  if (bit >= kBits) {
    return -EINVAL;
  }
  if (fd < 0) {
    // Release: Rust is about to close the fd.
    writers_[bit].reset();
    readers_[bit].reset();
    return 0;
  }
  if (failed_) {
    return -EIO;
  }
  if (readers_[bit]) {
    return -EEXIST;
  }
  auto reader = std::make_unique<FdHandler>(*this, fd, bit);
  if (!reader->registerHandler(folly::EventHandler::READ | folly::EventHandler::PERSIST)) {
    return -EIO;
  }
  readers_[bit] = std::move(reader);
  ++readRegistrations_;
  return 0;
}

void MvfstrEvbHost::watchWritable(int fd) {
  for (uint32_t bit = 0; bit < kBits; ++bit) {
    if (!readers_[bit] || readers_[bit]->fd() != fd) {
      continue;
    }
    auto& writer = writers_[bit];
    if (!writer) {
      writer = std::make_unique<WriteHandler>(*this, fd, bit);
    }
    if (!writer->isHandlerRegistered() && !writer->registerHandler(folly::EventHandler::WRITE)) {
      // Report the fd in the next loop iteration, so Rust retries the send and asks again on
      // EAGAIN; a registration that keeps failing then costs one retry per iteration instead of
      // pumps that never leave this one.
      readyMask_ |= uint64_t{1} << bit;
      evb_.runInLoop(&pump_, /*thisIteration=*/false);
    }
    return;
  }
}

void MvfstrEvbHost::markReady(uint32_t bit) {
  readyMask_ |= uint64_t{1} << bit;
  schedulePump();
}

void MvfstrEvbHost::countIteration() {
  ++iteration_;
  evb_.runBeforeLoop(&counter_);
}

void MvfstrEvbHost::pump() {
  if (rustHost_ == nullptr || failed_) {
    readyMask_ = 0;
    discardBatch();
    return;
  }
  moqx_mvfstr_pump_in in{};
  in.evb_iteration = iteration_;
  in.ready_mask = std::exchange(readyMask_, 0);
  in.ops = batch_.ops.data();
  in.n_ops = batch_.ops.size();
  in.parts = batch_.parts.data();
  in.n_parts = batch_.parts.size();
  in.payloads = batch_.payloads.data();
  in.n_payloads = batch_.payloads.size();
  in.inline_bytes = batch_.inlineBytes.data();
  in.n_inline = batch_.inlineBytes.size();
  moqx_mvfstr_pump_out out{};
  ++pumps_;
  pumping_ = true;
  SCOPE_EXIT {
    pumping_ = false;
  };
  const int rc = moqx_mvfstr_pump(rustHost_, &in, &out);
  if (rc == 0) {
    for (const auto& observer : observers_) {
      observer->onPump(in, out);
    }
  }
  // Rust has taken the batch and its payload owners, whatever rc says; what the dispatch stages
  // goes to a new one.
  clearBatch();
  if (rc != 0) {
    fail();
    return;
  }
  dispatch(out);
  if (out.more != 0) {
    evb_.runInLoop(&pump_, /*thisIteration=*/false);
  }
}

void MvfstrEvbHost::dispatch(const moqx_mvfstr_pump_out& out) {
  const uint64_t pump = pumps_;
  dispatched_.clear();
  for (size_t i = 0; i < out.n_events; ++i) {
    const moqx_mvfstr_event& event = out.events[i];
    const ClientSlot& slot = clients_[event.worker];
    if (slot.client == nullptr || slot.since == pump) {
      // No worker takes it: free the ingress bytes it carries.
      if (event.kind == MOQX_MVFSTR_EVENT_STREAM_DATA) {
        for (uint64_t k = event.a; k < event.a + event.b; ++k) {
          moqx_mvfstr_bytes_release(out.segments[k].token);
        }
      } else if (event.kind == MOQX_MVFSTR_EVENT_DATAGRAM) {
        moqx_mvfstr_bytes_release(out.segments[event.a].token);
      }
      continue;
    }
    if (std::find(dispatched_.begin(), dispatched_.end(), event.worker) == dispatched_.end()) {
      dispatched_.push_back(event.worker);
    }
    slot.client->dispatch(event, out);
  }
  for (size_t i = 0; i < dispatched_.size(); ++i) {
    const ClientSlot& slot = clients_[dispatched_[i]];
    if (slot.client != nullptr && slot.since != pump) {
      slot.client->endDispatch();
    }
  }
}

void MvfstrEvbHost::fail() {
  std::vector<std::string> names;
  for (const auto& slot : clients_) {
    if (slot.client != nullptr) {
      names.push_back(slot.client->name());
    }
  }
  XLOG(ERR) << "mvfstr host: moqx_mvfstr_pump failed (the mvfstr stack panicked outside a task "
               "poll); this EventBase's workers serve no more ("
            << folly::join(", ", names)
            << "): their connections end, and their sockets stay bound until their listeners stop";
  failed_ = true;
  // No pump takes their readiness any more: a socket left readable would keep the loop busy.
  for (auto& writer : writers_) {
    writer.reset();
  }
  for (auto& reader : readers_) {
    reader.reset();
  }
  for (const auto& observer : observers_) {
    observer->hostFailed();
  }
  // A client's hostFailed may free other clients (the sessions' handlers run inside it).
  std::vector<uint8_t> tags;
  for (size_t tag = 0; tag < clients_.size(); ++tag) {
    if (clients_[tag].client != nullptr) {
      tags.push_back(static_cast<uint8_t>(tag));
    }
  }
  for (const uint8_t tag : tags) {
    if (auto* client = clients_[tag].client) {
      client->hostFailed();
    }
  }
}

void MvfstrEvbHost::clearBatch() {
  batch_.ops.clear();
  batch_.parts.clear();
  batch_.payloads.clear();
  batch_.inlineBytes.clear();
  ++batchEpoch_;
}

void MvfstrEvbHost::discardBatch() {
  for (const auto& payload : batch_.payloads) {
    if (payload.owner != nullptr) {
      iobufReleaseCallback(payload.owner);
    }
  }
  clearBatch();
}

} // namespace openmoq::moqx::mvfstr
