/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/access/LineSink.h"

#include <folly/coro/Result.h>
#include <folly/logging/xlog.h>

#include "relay/SessionConfined.h"

namespace openmoq::moqx::logging {

LineSink::LineSink(
    AccessLogSinkOptions options,
    std::shared_ptr<const AccessLogRelayInfo> relayInfo,
    TemplateEncoder encoder,
    std::unique_ptr<AccessLogTransport> transport
)
    : AccessLogSink(std::move(options), std::move(relayInfo)), encoder_(std::move(encoder)),
      transport_(std::move(transport)) {}

size_t LineSink::addRecord(const AccessLogRecord& record, const AccessLogRenderContext& ctx) {
  scratch_.clear();
  encoder_.encode(record, ctx, scratch_);
  scratch_.push_back('\n');
  pendingLines_.append(scratch_);
  lengths_.push_back(scratch_.size());
  return scratch_.size();
}

size_t
LineSink::consume(folly::IOBufQueue& lines, quic::CircularDeque<size_t>& lengths, size_t bytes) {
  lines.trimStart(bytes);
  size_t done = 0;
  while (bytes && !lengths.empty() && bytes >= lengths.front()) {
    bytes -= lengths.front();
    lengths.pop_front();
    ++done;
    firstLinePartial_ = false;
  }
  if (bytes) {
    lengths.front() -= bytes;
    firstLinePartial_ = true;
  }
  return done;
}

void LineSink::dropRecords(size_t first, size_t count) {
  // A write takes every pending line out of pendingLines_. Otherwise only a partly written
  // line comes first.
  size_t skip = writing() ? 0 : first;
  XDCHECK_LE(skip, 1u);
  auto begin = lengths_.begin() + skip;
  auto end = begin + count;
  size_t dropBytes = 0;
  for (auto it = begin; it != end; ++it) {
    dropBytes += *it;
  }
  // Remove the dropped bytes from between the partial line and the lines after them.
  std::unique_ptr<folly::IOBuf> head;
  if (skip) {
    head = pendingLines_.split(lengths_.front());
  }
  lengths_.erase(begin, end);
  pendingLines_.trimStart(dropBytes);
  if (head) {
    auto rest = pendingLines_.move();
    pendingLines_.append(std::move(head));
    pendingLines_.append(std::move(rest));
  }
}

void LineSink::clearPending() {
  pendingLines_.move();
  lengths_.clear();
  firstLinePartial_ = false;
}

folly::coro::Task<AccessLogSinkWriteResult> LineSink::writePending() {
  // addRecord() appends to pendingLines_ during the write, so the write takes the lines out.
  folly::IOBufQueue lines;
  lines.append(pendingLines_.move());
  auto lengths = std::move(lengths_);
  lengths_.clear();
  lineLengths_.assign(lengths.begin(), lengths.end());
  auto result = co_await folly::coro::co_awaitTry(transport_->write(*lines.front(), lineLengths_));
  AccessLogSinkWriteResult written;
  if (result.hasValue()) {
    written.status = result->status;
    written.retryAfter = result->retryAfter;
    if (result->status == AccessLogWriteStatus::Ok) {
      written.records = lengths.size();
      lines.move();
      lengths.clear();
      firstLinePartial_ = false;
    } else {
      written.records = consume(lines, lengths, result->bytesWritten);
      written.progressed = result->bytesWritten > 0;
    }
  }
  // The unwritten lines go back ahead of the ones added during the write.
  auto added = pendingLines_.move();
  pendingLines_.append(lines.move());
  pendingLines_.append(std::move(added));
  for (auto length : lengths_) {
    lengths.push_back(length);
  }
  lengths_ = std::move(lengths);
  if (result.hasException()) {
    co_yield folly::coro::co_error(std::move(result.exception()));
  }
  written.partial = firstLinePartial_;
  if (reopenPending_ && !firstLinePartial_) {
    reopenPending_ = false;
    transport_->reopen();
  }
  co_return written;
}

void LineSink::reopen() {
  if (firstLinePartial_ || writing()) {
    reopenPending_ = true;
    return;
  }
  transport_->reopen();
}

folly::coro::Task<void> LineSink::closeOutput() {
  clearPending();
  co_await transport_->close();
}

} // namespace openmoq::moqx::logging
