/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/CrashReport.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <string_view>

#include <fmt/format.h>
#include <folly/FileUtil.h>
#include <folly/debugging/symbolizer/SignalHandler.h>
#include <folly/logging/xlog.h>

namespace openmoq::moqx::logging {

namespace {

namespace fs = std::filesystem;

constexpr std::string_view kPrefix = "moqx-";
constexpr std::string_view kCrashSuffix = ".crash";
constexpr std::string_view kReportedSuffix = ".reported";
constexpr size_t kMaxReportBody = 64 << 10;

// The fatal signal handler reads it, so it must be a lock-free atomic.
std::atomic<int> gCrashFd{-1};
static_assert(std::atomic<int>::is_always_lock_free);

// Runs in the fatal signal handler: only write(2).
void writeCrashOutput(const char* data, size_t size) {
  int fd = gCrashFd.load(std::memory_order_relaxed);
  while (fd >= 0 && size > 0) {
    auto n = ::write(fd, data, size);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return;
    }
    data += n;
    size -= size_t(n);
  }
}

// The boot ID in moqx-<boot id><suffix>, or empty if the name does not match.
std::string bootIdOf(const std::string& name, std::string_view suffix) {
  if (name.size() <= kPrefix.size() + suffix.size() || !name.starts_with(kPrefix) ||
      !name.ends_with(suffix)) {
    return {};
  }
  return name.substr(kPrefix.size(), name.size() - kPrefix.size() - suffix.size());
}

// The dump's "*** Signal ..." line, without the asterisks and the trailing "stack trace:".
std::string signalLine(std::string_view dump) {
  auto start = dump.find("*** Signal ");
  if (start == std::string_view::npos) {
    return "no signal line";
  }
  auto end = dump.find('\n', start);
  auto line = dump.substr(start + 4, end == std::string_view::npos ? end : end - start - 4);
  for (std::string_view tail : {", stack trace: ***", " ***"}) {
    if (line.ends_with(tail)) {
      line.remove_suffix(tail.size());
      break;
    }
  }
  return std::string(line);
}

// Paths whose names match, oldest first.
std::vector<fs::path> filesWithSuffix(const std::string& dir, std::string_view suffix) {
  std::vector<std::pair<fs::file_time_type, fs::path>> found;
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    std::error_code entryEc;
    if (!entry.is_regular_file(entryEc) ||
        bootIdOf(entry.path().filename().string(), suffix).empty()) {
      continue;
    }
    auto time = entry.last_write_time(entryEc);
    if (!entryEc) {
      found.emplace_back(time, entry.path());
    }
  }
  std::sort(found.begin(), found.end());
  std::vector<fs::path> paths;
  for (auto& [time, path] : found) {
    paths.push_back(std::move(path));
  }
  return paths;
}

} // namespace

std::vector<std::string> collectCrashReports(const std::string& dir, uint32_t keep) {
  std::vector<std::string> reports;
  for (const auto& path : filesWithSuffix(dir, kCrashSuffix)) {
    std::error_code ec;
    auto size = fs::file_size(path, ec);
    if (ec) {
      continue;
    }
    if (size == 0) {
      fs::remove(path, ec);
      continue;
    }
    auto bootId = bootIdOf(path.filename().string(), kCrashSuffix);
    std::string dump;
    if (!folly::readFile(path.c_str(), dump, kMaxReportBody)) {
      XLOG(WARN) << "Cannot read crash file " << path.string() << ": " << std::strerror(errno);
      continue;
    }
    auto report =
        fmt::format("crash report for boot_id {}: {}\n{}", bootId, signalLine(dump), dump);
    if (size > dump.size()) {
      report += fmt::format("\n[truncated: {} of {} bytes]", dump.size(), size);
    }
    reports.push_back(std::move(report));
    auto reported = path.parent_path() / fmt::format("{}{}{}", kPrefix, bootId, kReportedSuffix);
    fs::rename(path, reported, ec);
    if (ec) {
      XLOG(WARN) << "Cannot rename crash file " << path.string() << ": " << ec.message();
      fs::remove(path, ec);
    }
  }
  auto reported = filesWithSuffix(dir, kReportedSuffix);
  for (size_t i = 0; i + keep < reported.size(); ++i) {
    std::error_code ec;
    fs::remove(reported[i], ec);
  }
  return reports;
}

bool setCrashReportFd(int fd) {
  static const bool registered = folly::symbolizer::setFatalSignalOutputSink(&writeCrashOutput);
  if (!registered) {
    return false;
  }
  gCrashFd.store(fd, std::memory_order_relaxed);
  return true;
}

folly::Expected<std::unique_ptr<CrashReporter>, std::string>
CrashReporter::start(const std::string& dir, uint32_t keep, const std::string& bootId) {
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) {
    return folly::makeUnexpected(fmt::format("cannot make '{}': {}", dir, ec.message()));
  }
  for (const auto& report : collectCrashReports(dir, keep)) {
    XLOG(CRITICAL) << report;
  }
  auto path = (fs::path(dir) / fmt::format("{}{}{}", kPrefix, bootId, kCrashSuffix)).string();
  int fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
  if (fd < 0) {
    return folly::makeUnexpected(fmt::format("cannot open '{}': {}", path, std::strerror(errno)));
  }
  if (!setCrashReportFd(fd)) {
    ::close(fd);
    fs::remove(path, ec);
    return folly::makeUnexpected(
        std::string("the fatal signal handler is not installed or has another output")
    );
  }
  return std::unique_ptr<CrashReporter>(new CrashReporter(std::move(path), fd));
}

CrashReporter::~CrashReporter() {
  gCrashFd.store(-1, std::memory_order_relaxed);
  struct stat st{};
  bool empty = ::fstat(fd_, &st) == 0 && st.st_size == 0;
  ::close(fd_);
  if (empty) {
    std::error_code ec;
    fs::remove(path_, ec);
  }
}

} // namespace openmoq::moqx::logging
