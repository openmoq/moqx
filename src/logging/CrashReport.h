/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <folly/Expected.h>

namespace openmoq::moqx::logging {

// The crash files that earlier runs left in dir, as log messages. A non-empty file becomes one
// message and is renamed to moqx-<boot id>.reported, keeping the newest `keep` reported files.
// An empty one is deleted.
std::vector<std::string> collectCrashReports(const std::string& dir, uint32_t keep);

// Makes the fatal signal handler also write its output to fd, with write(2) only. Fails if
// folly's handler is not installed or has another output sink.
bool setCrashReportFd(int fd);

// This run's crash file, <dir>/moqx-<boot id>.crash. The fatal signal handler copies its banner
// and stack trace there; the next start logs it.
class CrashReporter {
public:
  // Makes dir if needed, logs earlier runs' crash files at CRITICAL, then opens this run's file.
  static folly::Expected<std::unique_ptr<CrashReporter>, std::string>
  start(const std::string& dir, uint32_t keep, const std::string& bootId);
  // Closes the file, and removes it when nothing was written.
  ~CrashReporter();

  const std::string& path() const { return path_; }

private:
  CrashReporter(std::string path, int fd) : path_(std::move(path)), fd_(fd) {}

  std::string path_;
  int fd_;
};

} // namespace openmoq::moqx::logging
