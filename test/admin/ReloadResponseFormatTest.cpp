/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "admin/ReloadHandler.h"

#include <string>

#include <folly/io/IOBuf.h>
#include <folly/json/json.h>
#include <gtest/gtest.h>

namespace openmoq::moqx::admin {

namespace {

using reload::Outcome;
using reload::ReloadResult;

std::string bodyText(const ReloadHttpResponse& r) {
  return r.body ? r.body->cloneCoalescedAsValue().moveToFbString().toStdString() : std::string();
}

// Every body must be one JSON object on one line. Compare parsed values, not text, so key order
// and whitespace do not matter.
folly::dynamic parse(const ReloadHttpResponse& r) {
  const auto text = bodyText(r);
  EXPECT_FALSE(text.empty());
  EXPECT_EQ(text.back(), '\n');
  EXPECT_EQ(text.find('\n'), text.size() - 1) << "more than one line: " << text;
  auto parsed = folly::parseJson(text);
  EXPECT_TRUE(parsed.isObject()) << text;
  return parsed;
}

} // namespace

TEST(ReloadResponseFormatTest, AppliedWithIgnoredErrorsAndWarnings) {
  ReloadResult r;
  r.generation = 2;
  r.applied = {"live-b", "live-c"};
  r.ignored = {{"threads", "requires restart"}, {"services.a.cache", "changed"}};
  r.errors = {{"live-d", "upstream[0] tls.ca_cert: unreadable"}, {"", "a load-level line"}};
  r.warnings = {"w1"};

  auto resp = reloadResponse(r);

  EXPECT_EQ(resp.status, 200);
  EXPECT_EQ(parse(resp), folly::parseJson(R"({
        "generation": 2,
        "applied": ["live-b", "live-c"],
        "ignored": [
          {"path": "threads", "reason": "requires restart"},
          {"path": "services.a.cache", "reason": "changed"}
        ],
        "errors": [
          {"service": "live-d", "message": "upstream[0] tls.ca_cert: unreadable"},
          {"service": null, "message": "a load-level line"}
        ],
        "warnings": ["w1"]
      })"));
}

TEST(ReloadResponseFormatTest, NothingChangedKeepsEveryKeyWithEmptyArrays) {
  ReloadResult r;
  r.generation = 1;

  auto resp = reloadResponse(r);

  EXPECT_EQ(resp.status, 200);
  EXPECT_EQ(
      parse(resp),
      folly::parseJson(R"({"generation":1,"applied":[],"ignored":[],"errors":[],"warnings":[]})")
  );
}

TEST(ReloadResponseFormatTest, CertificateOutcomesIncludeAppliedStateAndNullableErrors) {
  ReloadResult r;
  r.generation = 4;
  r.certificates = reload::CertificateReloadResult{
      7,
      "partial",
      {
          {"main",
           "mvfst",
           "applied",
           "",
           tls::CertificateMetadata{2, "abcd", "2027-12-03T00:00:00Z"}},
          {"fallback", "picoquic", "unsupported", "backend does not support reload", std::nullopt},
          {"qmux",
           "qmux",
           "rejected",
           "invalid certificate",
           tls::CertificateMetadata{1, "ef01", "2027-01-01T00:00:00Z"}},
      },
  };

  auto response = reloadResponse(r);
  // HTTP 200 means the attempt ran; callers inspect certificate statuses.
  EXPECT_EQ(response.status, 200);
  auto certificates = parse(response)["certificates"];
  EXPECT_EQ(certificates["attempt"], 7);
  EXPECT_EQ(certificates["status"], "partial");
  const auto& listeners = certificates["listeners"];
  ASSERT_EQ(listeners.size(), 3u);
  EXPECT_EQ(listeners[0]["listener"], "main");
  EXPECT_EQ(listeners[0]["backend"], "mvfst");
  EXPECT_TRUE(listeners[0]["error"].isNull());
  EXPECT_EQ(listeners[0]["applied"]["generation"], 2);
  EXPECT_EQ(listeners[0]["applied"]["fingerprint_sha256"], "abcd");
  EXPECT_EQ(listeners[0]["applied"]["expires_at"], "2027-12-03T00:00:00Z");
  EXPECT_TRUE(listeners[1]["applied"].isNull());
  EXPECT_EQ(listeners[1]["status"], "unsupported");
  EXPECT_EQ(listeners[2]["status"], "rejected");
  EXPECT_EQ(listeners[2]["applied"]["generation"], 1);
}

TEST(ReloadResponseFormatTest, StatusBeforeAnyAttemptHasNullLastResult) {
  auto response = reloadStatusResponse({});
  EXPECT_EQ(response.status, 200);
  EXPECT_EQ(parse(response), folly::parseJson(R"({
    "in_progress":false,"shutting_down":false,"last_result":null
  })"));
}

TEST(ReloadResponseFormatTest, StatusUsesSameResultSchemaAsPost) {
  ReloadResult result;
  result.generation = 3;
  result.certificates = reload::CertificateReloadResult{2, "unchanged", {}};
  const auto posted = parse(reloadResponse(result));
  auto response = reloadStatusResponse({true, true, result});
  EXPECT_EQ(response.status, 200);
  const auto status = parse(response);
  EXPECT_TRUE(status["in_progress"].asBool());
  EXPECT_TRUE(status["shutting_down"].asBool());
  EXPECT_EQ(status["last_result"], posted);
}

TEST(ReloadResponseFormatTest, ALoadFailureIs400WithEveryLoadLine) {
  ReloadResult r;
  r.outcome = Outcome::LoadFailed;
  r.generation = 1;
  r.errors = {{"", "line one"}, {"", "line two"}};

  auto resp = reloadResponse(r);

  EXPECT_EQ(resp.status, 400);
  auto body = parse(resp);
  EXPECT_EQ(body["applied"], folly::dynamic::array());
  ASSERT_EQ(body["errors"].size(), 2u);
  EXPECT_TRUE(body["errors"][0]["service"].isNull());
  EXPECT_EQ(body["errors"][1]["message"], "line two");
}

TEST(ReloadResponseFormatTest, BusyIs409) {
  ReloadResult r;
  r.outcome = Outcome::Busy;

  auto resp = reloadResponse(r);

  EXPECT_EQ(resp.status, 409);
  EXPECT_EQ(parse(resp), folly::parseJson(R"({"error":"reload in progress"})"));
}

TEST(ReloadResponseFormatTest, ShuttingDownIs503EvenWhenARunWasDiscarded) {
  ReloadResult r;
  r.outcome = Outcome::ShuttingDown;
  r.errors = {{"", "reload aborted: shutting down"}};

  auto resp = reloadResponse(r);

  EXPECT_EQ(resp.status, 503);
  EXPECT_EQ(parse(resp), folly::parseJson(R"({"error":"shutting down"})"));
}

TEST(ReloadResponseFormatTest, UnavailableCarriesTheGivenReason) {
  auto resp = reloadUnavailable("shutting down");
  EXPECT_EQ(resp.status, 503);
  EXPECT_EQ(parse(resp)["error"], "shutting down");
}

TEST(ReloadResponseFormatTest, InternalErrorIs500) {
  auto resp = reloadInternalError();

  EXPECT_EQ(resp.status, 500);
  EXPECT_EQ(parse(resp), folly::parseJson(R"({"error":"internal error"})"));
}

// Reasons and loader messages can quote YAML keys and file paths.
TEST(ReloadResponseFormatTest, SpecialCharactersRoundTrip) {
  const std::string nasty = "quote \" backslash \\ newline \n tab \t done";
  ReloadResult r;
  r.ignored = {{"a\"b", nasty}};
  r.errors = {{"svc\\x", nasty}};
  r.warnings = {nasty};

  auto resp = reloadResponse(r);

  auto body = parse(resp);
  EXPECT_EQ(body["ignored"][0]["path"], "a\"b");
  EXPECT_EQ(body["ignored"][0]["reason"], nasty);
  EXPECT_EQ(body["errors"][0]["service"], "svc\\x");
  EXPECT_EQ(body["errors"][0]["message"], nasty);
  EXPECT_EQ(body["warnings"][0], nasty);

  auto unavailable = reloadUnavailable(nasty);
  EXPECT_EQ(parse(unavailable)["error"], nasty);
}

} // namespace openmoq::moqx::admin
