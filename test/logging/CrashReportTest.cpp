/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "logging/CrashReport.h"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>

#include <fmt/format.h>
#include <folly/FileUtil.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

namespace openmoq::moqx::logging {
namespace {

namespace fs = std::filesystem;
using ::testing::HasSubstr;
using ::testing::StartsWith;

class TempDir {
public:
  TempDir() {
    std::string tmpl = (fs::temp_directory_path() / "moqx_crash_XXXXXX").string();
    EXPECT_NE(::mkdtemp(tmpl.data()), nullptr);
    path_ = tmpl;
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }
  const fs::path& path() const { return path_; }

private:
  fs::path path_;
};

void writeFile(const fs::path& path, std::string_view contents, std::chrono::seconds age = {}) {
  std::ofstream(path) << contents;
  fs::last_write_time(path, fs::file_time_type::clock::now() - age);
}

std::string readFile(const fs::path& path) {
  std::string contents;
  EXPECT_TRUE(folly::readFile(path.c_str(), contents));
  return contents;
}

constexpr std::string_view kDump =
    "*** Aborted at 1765500000 (Unix time, try 'date -d @1765500000') ***\n"
    "*** Signal 11 (SIGSEGV) (0x0) received by PID 42 (pthread TID 0x7f) (linux TID 42) "
    "(code: address not mapped to object), stack trace: ***\n"
    "    @ 0000000000001234 openmoq::moqx::MoqxRelay::subscribe()\n";

// The child dies by the signal, and the fatal signal handler that folly::Init installed copies
// its output to the crash file.
std::string crashChild(int signal, const fs::path& file) {
  pid_t pid = ::fork();
  if (pid == 0) {
    int devnull = ::open("/dev/null", O_WRONLY);
    ::dup2(devnull, STDERR_FILENO);
    int fd = ::open(file.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0 || !setCrashReportFd(fd)) {
      ::_exit(3);
    }
    if (signal == SIGABRT) {
      std::abort();
    }
    ::raise(signal);
    ::_exit(4);
  }
  int status = 0;
  EXPECT_EQ(::waitpid(pid, &status, 0), pid);
  EXPECT_TRUE(WIFSIGNALED(status)) << "status " << status;
  if (WIFSIGNALED(status)) {
    EXPECT_EQ(WTERMSIG(status), signal);
  }
  return readFile(file);
}

TEST(CrashReportTest, AFatalSignalWritesTheCrashFile) {
  TempDir dir;
  auto segv = crashChild(SIGSEGV, dir.path() / "segv.crash");
  EXPECT_THAT(segv, HasSubstr("*** Aborted at "));
  EXPECT_THAT(segv, HasSubstr("*** Signal 11 (SIGSEGV)"));
  EXPECT_THAT(segv, HasSubstr("AFatalSignalWritesTheCrashFile"));

  auto abrt = crashChild(SIGABRT, dir.path() / "abrt.crash");
  EXPECT_THAT(abrt, HasSubstr("*** Signal 6 (SIGABRT)"));
}

TEST(CrashReportTest, EarlierCrashFilesAreReportedRenamedAndRotated) {
  TempDir dir;
  writeFile(dir.path() / "moqx-aaaa.crash", kDump, std::chrono::seconds(30));
  writeFile(dir.path() / "moqx-bbbb.crash", "");
  writeFile(dir.path() / "moqx-r1.reported", "old", std::chrono::seconds(300));
  writeFile(dir.path() / "moqx-r2.reported", "old", std::chrono::seconds(200));
  writeFile(dir.path() / "moqx-r3.reported", "old", std::chrono::seconds(100));
  writeFile(dir.path() / "other.crash", kDump);

  auto reports = collectCrashReports(dir.path().string(), /*keep=*/2);
  ASSERT_EQ(reports.size(), 1u);
  EXPECT_THAT(
      reports[0],
      StartsWith("crash report for boot_id aaaa: Signal 11 (SIGSEGV) (0x0) received by PID 42 "
                 "(pthread TID 0x7f) (linux TID 42) (code: address not mapped to object)\n")
  );
  EXPECT_THAT(reports[0], HasSubstr("MoqxRelay::subscribe()"));

  EXPECT_FALSE(fs::exists(dir.path() / "moqx-aaaa.crash"));
  EXPECT_FALSE(fs::exists(dir.path() / "moqx-bbbb.crash"));
  EXPECT_FALSE(fs::exists(dir.path() / "moqx-bbbb.reported"));
  // The newest two reported files remain: the one just renamed and r3.
  EXPECT_EQ(readFile(dir.path() / "moqx-aaaa.reported"), kDump);
  EXPECT_TRUE(fs::exists(dir.path() / "moqx-r3.reported"));
  EXPECT_FALSE(fs::exists(dir.path() / "moqx-r2.reported"));
  EXPECT_FALSE(fs::exists(dir.path() / "moqx-r1.reported"));
  // Files that are not moqx crash files are left alone.
  EXPECT_TRUE(fs::exists(dir.path() / "other.crash"));

  EXPECT_TRUE(collectCrashReports(dir.path().string(), 2).empty());
}

TEST(CrashReportTest, ALongDumpIsTruncated) {
  TempDir dir;
  std::string dump = std::string(kDump) + std::string(100 << 10, 'x');
  writeFile(dir.path() / "moqx-cccc.crash", dump);
  auto reports = collectCrashReports(dir.path().string(), 10);
  ASSERT_EQ(reports.size(), 1u);
  EXPECT_LT(reports[0].size(), (64 << 10) + 512u);
  EXPECT_THAT(
      reports[0],
      HasSubstr(fmt::format("[truncated: {} of {} bytes]", 64 << 10, dump.size()))
  );
}

TEST(CrashReportTest, ADumpWithoutASignalLineIsStillReported) {
  TempDir dir;
  writeFile(dir.path() / "moqx-dddd.crash", "partial output\n");
  auto reports = collectCrashReports(dir.path().string(), 10);
  ASSERT_EQ(reports.size(), 1u);
  EXPECT_THAT(
      reports[0],
      StartsWith("crash report for boot_id dddd: no signal line\npartial output")
  );
}

TEST(CrashReportTest, TheReporterKeepsAFileOnlyWhenSomethingWasWritten) {
  TempDir dir;
  writeFile(dir.path() / "moqx-eeee.crash", kDump);
  auto reporter = CrashReporter::start(dir.path().string(), 10, "ffff");
  ASSERT_TRUE(reporter.hasValue()) << reporter.error();
  auto path = (*reporter)->path();
  EXPECT_EQ(path, (dir.path() / "moqx-ffff.crash").string());
  EXPECT_TRUE(fs::exists(path));
  EXPECT_EQ(
      fs::status(path).permissions() & fs::perms::all,
      fs::perms::owner_read | fs::perms::owner_write
  );
  EXPECT_TRUE(fs::exists(dir.path() / "moqx-eeee.reported"));
  reporter->reset();
  EXPECT_FALSE(fs::exists(path));
}

TEST(CrashReportTest, TheReporterMakesTheDirectory) {
  TempDir dir;
  auto sub = dir.path() / "a" / "b";
  auto reporter = CrashReporter::start(sub.string(), 10, "gggg");
  ASSERT_TRUE(reporter.hasValue()) << reporter.error();
  EXPECT_TRUE(fs::exists(sub / "moqx-gggg.crash"));
}

} // namespace
} // namespace openmoq::moqx::logging
