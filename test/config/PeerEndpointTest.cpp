/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "config/PeerEndpoint.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

namespace openmoq::moqx::config {
namespace {

using ::testing::HasSubstr;

TEST(PeerEndpoint, StripsIpv6Brackets) {
  EXPECT_EQ(stripIpv6Brackets("[::1]"), "::1");
  EXPECT_EQ(stripIpv6Brackets("::1"), "::1");
  EXPECT_EQ(stripIpv6Brackets("relay.example.com"), "relay.example.com");
  EXPECT_EQ(stripIpv6Brackets("["), "[");
}

TEST(PeerEndpoint, NormalizesIpLiterals) {
  EXPECT_EQ(normalizePeerHost("[2001:DB8:0::10]").value(), "2001:db8::10");
  EXPECT_EQ(normalizePeerHost("::0001").value(), "::1");
  EXPECT_EQ(normalizePeerHost("::ffff:192.0.2.1").value(), "192.0.2.1");
  EXPECT_EQ(normalizePeerHost("192.0.2.1").value(), "192.0.2.1");
}

TEST(PeerEndpoint, LowercasesHostnames) {
  EXPECT_EQ(normalizePeerHost("Relay-A.Example.COM").value(), "relay-a.example.com");
}

TEST(PeerEndpoint, RejectsHostsThatAreNotAddressesOrHostnames) {
  for (const auto* host :
       {"a:b%c",
        "http://192.0.2.1/path",
        "relay a",
        "relay\n",
        "",
        "[relay]",
        "[192.0.2.1]",
        "relay..example",
        ".relay",
        "relay-"}) {
    EXPECT_TRUE(normalizePeerHost(host).hasError()) << host;
  }
}

TEST(PeerEndpoint, RecognizesLoopback) {
  EXPECT_TRUE(isLoopbackHost("localhost"));
  EXPECT_TRUE(isLoopbackHost("127.0.0.2"));
  EXPECT_TRUE(isLoopbackHost("::1"));
  EXPECT_TRUE(isLoopbackHost(normalizePeerHost("::ffff:127.0.0.1").value()));
  EXPECT_FALSE(isLoopbackHost("192.0.2.1"));
  EXPECT_FALSE(isLoopbackHost("relay.example.com"));
}

TEST(PeerEndpoint, ParsesHostAndPort) {
  auto v4 = parsePeerEndpoint("192.0.2.1:33434");
  ASSERT_TRUE(v4.hasValue()) << v4.error();
  EXPECT_EQ(v4->host, "192.0.2.1");
  EXPECT_EQ(v4->port, 33434);

  auto v6 = parsePeerEndpoint("[2001:DB8::10]:33440");
  ASSERT_TRUE(v6.hasValue()) << v6.error();
  EXPECT_EQ(v6->host, "2001:db8::10");
  EXPECT_EQ(v6->port, 33440);

  auto name = parsePeerEndpoint("Via-1.example.com:1");
  ASSERT_TRUE(name.hasValue()) << name.error();
  EXPECT_EQ(name->host, "via-1.example.com");
  EXPECT_EQ(name->port, 1);
}

TEST(PeerEndpoint, ParseReportsWhyItRejected) {
  EXPECT_THAT(parsePeerEndpoint("relay").error(), HasSubstr("host:port"));
  EXPECT_THAT(parsePeerEndpoint("[::1]").error(), HasSubstr("[address]:port"));
  EXPECT_THAT(parsePeerEndpoint("2001:db8::10:33440").error(), HasSubstr("needs brackets"));
  EXPECT_THAT(parsePeerEndpoint("relay:0").error(), HasSubstr("1 to 65535"));
  EXPECT_THAT(parsePeerEndpoint("relay:65536").error(), HasSubstr("1 to 65535"));
  EXPECT_THAT(parsePeerEndpoint("relay:").error(), HasSubstr("1 to 65535"));
  EXPECT_THAT(parsePeerEndpoint("re lay:1").error(), HasSubstr("hostname"));
}

TEST(PeerEndpoint, ValidatesNodeId) {
  EXPECT_FALSE(validateNodeId("edge-sea-1"));
  EXPECT_TRUE(validateNodeId(""));
  EXPECT_TRUE(validateNodeId("edge sea"));
  EXPECT_TRUE(validateNodeId(std::string(129, 'a')));
}

} // namespace
} // namespace openmoq::moqx::config
