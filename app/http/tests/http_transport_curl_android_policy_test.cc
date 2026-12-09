/*
 * Copyright 2026 Google LLC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/http/http_transport.h"
#include "app/http/http_transport_curl_internal.h"
#include "app/http/http_transport_curl_platform.h"
#include "gtest/gtest.h"

namespace firebase {
namespace http {
namespace internal {
namespace {

// Answers as configured and records what it was asked.
class FakePlatform : public AndroidPlatform {
 public:
  struct TrustQuestion {
    std::vector<std::string> der_chain;
    std::string auth_type;
    std::string host;
  };

  std::optional<bool> IsCleartextPermitted(const std::string& host) override {
    cleartext_questions.push_back(host);
    return cleartext_answer;
  }

  std::optional<SystemProxy> SelectProxy(const std::string& url) override {
    proxy_questions.push_back(url);
    return proxy_answer;
  }

  bool IsServerTrusted(const std::vector<std::string_view>& der_chain,
                       const std::string& auth_type,
                       const std::string& host) override {
    TrustQuestion question;
    for (std::string_view certificate : der_chain) {
      question.der_chain.emplace_back(certificate);
    }
    question.auth_type = auth_type;
    question.host = host;
    trust_questions.push_back(question);
    return trust_answer;
  }

  std::optional<bool> cleartext_answer;
  std::optional<SystemProxy> proxy_answer;
  bool trust_answer = false;

  std::vector<std::string> cleartext_questions;
  std::vector<std::string> proxy_questions;
  std::vector<TrustQuestion> trust_questions;
};

UrlParts Url(std::string scheme, std::string host, std::string port = "") {
  UrlParts parts;
  parts.scheme = std::move(scheme);
  parts.host = std::move(host);
  parts.port = std::move(port);
  return parts;
}

SystemProxy Proxy(std::string type, std::string host = "", int port = 0) {
  SystemProxy proxy;
  proxy.type = std::move(type);
  proxy.host = std::move(host);
  proxy.port = port;
  return proxy;
}

const std::vector<std::string_view> kChain = {"leaf-der", "intermediate-der"};

TEST(NormalizeHostTest, LowersCaseAndDropsBracketsAndTrailingDot) {
  EXPECT_EQ(NormalizeHost("firebasestorage.googleapis.com"),
            "firebasestorage.googleapis.com");
  EXPECT_EQ(NormalizeHost("FirebaseStorage.GoogleAPIs.com."),
            "firebasestorage.googleapis.com");
  EXPECT_EQ(NormalizeHost("[2001:DB8::7]"), "2001:db8::7");
  EXPECT_EQ(NormalizeHost("192.0.2.7"), "192.0.2.7");
  EXPECT_EQ(NormalizeHost(""), "");
}

TEST(MayBeIpLiteralTest, TrueForAddressesOnly) {
  EXPECT_TRUE(MayBeIpLiteral("192.0.2.7"));
  EXPECT_TRUE(MayBeIpLiteral("2001:db8::7"));
  EXPECT_TRUE(MayBeIpLiteral("::1"));
  EXPECT_FALSE(MayBeIpLiteral("firebasestorage.googleapis.com"));
  EXPECT_FALSE(MayBeIpLiteral("192.0.2.7.example"));
  EXPECT_FALSE(MayBeIpLiteral("localhost"));
  EXPECT_FALSE(MayBeIpLiteral(""));
}

TEST(CheckCleartextPolicyTest, TlsSchemesAreNotCleartext) {
  FakePlatform platform;  // Would answer "could not be asked".
  EXPECT_FALSE(CheckCleartextPolicy(platform, Url("https", "a.example")));
  EXPECT_FALSE(CheckCleartextPolicy(platform, Url("wss", "b.example")));
  EXPECT_TRUE(platform.cleartext_questions.empty());
}

TEST(CheckCleartextPolicyTest, PermittedCleartextPasses) {
  FakePlatform platform;
  platform.cleartext_answer = true;
  EXPECT_FALSE(CheckCleartextPolicy(platform, Url("http", "10.0.2.2", "9199")));
  EXPECT_FALSE(CheckCleartextPolicy(platform, Url("ws", "emulator.example")));
  EXPECT_EQ(platform.cleartext_questions,
            (std::vector<std::string>{"10.0.2.2", "emulator.example"}));
}

TEST(CheckCleartextPolicyTest, ForbiddenCleartextIsAnInvalidRequest) {
  FakePlatform platform;
  platform.cleartext_answer = false;

  std::optional<CurlSetupError> http_error =
      CheckCleartextPolicy(platform, Url("http", "plain.example"));
  ASSERT_TRUE(http_error.has_value());
  EXPECT_EQ(http_error->error_class, kHttpErrorInvalidRequest);
  EXPECT_NE(http_error->message.find("plain.example"), std::string::npos);

  std::optional<CurlSetupError> ws_error =
      CheckCleartextPolicy(platform, Url("ws", "socket.example"));
  ASSERT_TRUE(ws_error.has_value());
  EXPECT_EQ(ws_error->error_class, kHttpErrorInvalidRequest);
  EXPECT_NE(ws_error->message.find("socket.example"), std::string::npos);
}

TEST(CheckCleartextPolicyTest, FailsClosedWhenAndroidCannotBeAsked) {
  FakePlatform platform;
  platform.cleartext_answer = std::nullopt;
  std::optional<CurlSetupError> error =
      CheckCleartextPolicy(platform, Url("http", "plain.example"));
  ASSERT_TRUE(error.has_value());
  EXPECT_EQ(error->error_class, kHttpErrorCertificate);
  EXPECT_EQ(error->message, kAndroidPlatformUnavailableError);
}

TEST(CheckCleartextPolicyTest, UnknownSchemeCountsAsCleartext) {
  FakePlatform platform;
  platform.cleartext_answer = false;
  EXPECT_TRUE(CheckCleartextPolicy(platform, Url("", "plain.example")));
  EXPECT_TRUE(CheckCleartextPolicy(platform, Url("ftp", "files.example")));
  EXPECT_EQ(platform.cleartext_questions,
            (std::vector<std::string>{"plain.example", "files.example"}));
}

TEST(CheckRequestedProxyTest, RefusesHttpsProxyNamedByAddress) {
  for (const char* host : {"192.0.2.8", "2001:db8::8"}) {
    std::optional<CurlSetupError> error =
        CheckRequestedProxy(Url("https", host, "3129"));
    ASSERT_TRUE(error.has_value()) << host;
    EXPECT_EQ(error->error_class, kHttpErrorInvalidRequest) << host;
  }
}

TEST(CheckRequestedProxyTest, AllowsEveryOtherProxy) {
  EXPECT_FALSE(CheckRequestedProxy(Url("https", "proxy.example", "3129")));
  EXPECT_FALSE(CheckRequestedProxy(Url("http", "192.0.2.8", "3128")));
  EXPECT_FALSE(CheckRequestedProxy(Url("", "192.0.2.8", "3128")));
  EXPECT_FALSE(CheckRequestedProxy(Url("socks5h", "2001:db8::8", "1080")));
}

TEST(SystemProxyForCurlTest, AsksAboutTheHttpOrHttpsFormOfTheUrl) {
  FakePlatform platform;
  platform.proxy_answer = Proxy("DIRECT");
  ASSERT_TRUE(SystemProxyForCurl(platform, Url("https", "a.example")));
  ASSERT_TRUE(SystemProxyForCurl(platform, Url("http", "b.example", "8081")));
  ASSERT_TRUE(SystemProxyForCurl(platform, Url("wss", "c.example", "8443")));
  ASSERT_TRUE(SystemProxyForCurl(platform, Url("ws", "d.example")));
  ASSERT_TRUE(SystemProxyForCurl(platform, Url("https", "2001:db8::7", "444")));
  EXPECT_EQ(platform.proxy_questions,
            (std::vector<std::string>{
                "https://a.example", "http://b.example:8081",
                "https://c.example:8443", "http://d.example",
                "https://[2001:db8::7]:444"}));
}

TEST(SystemProxyForCurlTest, DirectIsTheEmptyProxy) {
  FakePlatform platform;
  platform.proxy_answer = Proxy("DIRECT");
  std::optional<std::string> proxy =
      SystemProxyForCurl(platform, Url("https", "a.example"));
  ASSERT_TRUE(proxy.has_value());
  EXPECT_EQ(*proxy, "");
}

TEST(SystemProxyForCurlTest, HttpProxy) {
  FakePlatform platform;
  platform.proxy_answer = Proxy("HTTP", "proxy.corp.example", 3128);
  EXPECT_EQ(SystemProxyForCurl(platform, Url("https", "a.example")),
            std::optional<std::string>("http://proxy.corp.example:3128"));

  platform.proxy_answer = Proxy("HTTP", "2001:db8::9", 8080);
  EXPECT_EQ(SystemProxyForCurl(platform, Url("https", "a.example")),
            std::optional<std::string>("http://[2001:db8::9]:8080"));
}

TEST(SystemProxyForCurlTest, SocksProxyResolvesNamesItself) {
  FakePlatform platform;
  platform.proxy_answer = Proxy("SOCKS", "192.0.2.10", 1080);
  EXPECT_EQ(SystemProxyForCurl(platform, Url("https", "a.example")),
            std::optional<std::string>("socks5h://192.0.2.10:1080"));
}

TEST(SystemProxyForCurlTest, FailsClosedWhenAndroidCannotBeAsked) {
  FakePlatform platform;
  platform.proxy_answer = std::nullopt;
  EXPECT_FALSE(SystemProxyForCurl(platform, Url("https", "a.example")));
}

TEST(SystemProxyForCurlTest, FailsClosedOnAProxyItCannotExpress) {
  FakePlatform platform;
  for (const SystemProxy& proxy : {
           Proxy("TUNNEL", "proxy.corp.example", 3128),
           Proxy("HTTP", "", 3128),
           Proxy("HTTP", "proxy.corp.example/@other.example", 3128),
           Proxy("HTTP", "user@proxy.corp.example", 3128),
           Proxy("HTTP", "proxy.corp.example", 0),
           Proxy("HTTP", "proxy.corp.example", 65536),
           Proxy("SOCKS", "proxy corp", 1080),
       }) {
    platform.proxy_answer = proxy;
    EXPECT_FALSE(SystemProxyForCurl(platform, Url("https", "a.example")))
        << proxy.type << " " << proxy.host << " " << proxy.port;
  }
}

TEST(IsTlsPeerTrustedTest, AsksAndroidAboutTheNamedPeer) {
  FakePlatform platform;
  platform.trust_answer = true;
  EXPECT_TRUE(IsTlsPeerTrusted(platform, kChain, "ECDHE_RSA",
                               "firebasestorage.googleapis.com",
                               "firebasestorage.googleapis.com"));
  ASSERT_EQ(platform.trust_questions.size(), 1u);
  EXPECT_EQ(platform.trust_questions[0].der_chain,
            (std::vector<std::string>{"leaf-der", "intermediate-der"}));
  EXPECT_EQ(platform.trust_questions[0].auth_type, "ECDHE_RSA");
  EXPECT_EQ(platform.trust_questions[0].host,
            "firebasestorage.googleapis.com");
}

TEST(IsTlsPeerTrustedTest, AndroidRejectionIsFinal) {
  FakePlatform platform;
  platform.trust_answer = false;
  EXPECT_FALSE(IsTlsPeerTrusted(platform, kChain, "GENERIC", "pinned.example",
                                "pinned.example"));
  EXPECT_EQ(platform.trust_questions.size(), 1u);
}

TEST(IsTlsPeerTrustedTest, TheServerNameIsThePeerEvenWhenItIsAProxy) {
  FakePlatform platform;
  platform.trust_answer = true;
  EXPECT_TRUE(IsTlsPeerTrusted(platform, kChain, "GENERIC", "proxy.example",
                               "origin.example"));
  ASSERT_EQ(platform.trust_questions.size(), 1u);
  EXPECT_EQ(platform.trust_questions[0].host, "proxy.example");
}

TEST(IsTlsPeerTrustedTest, WithoutAServerNameThePeerIsTheUrlAddress) {
  FakePlatform platform;
  platform.trust_answer = true;
  EXPECT_TRUE(IsTlsPeerTrusted(platform, kChain, "ECDHE_ECDSA", "",
                               "192.0.2.7"));
  EXPECT_TRUE(IsTlsPeerTrusted(platform, kChain, "ECDHE_ECDSA", "",
                               "2001:db8::7"));
  ASSERT_EQ(platform.trust_questions.size(), 2u);
  EXPECT_EQ(platform.trust_questions[0].host, "192.0.2.7");
  EXPECT_EQ(platform.trust_questions[1].host, "2001:db8::7");
}

TEST(IsTlsPeerTrustedTest, FailsClosedWithoutAskingWhenThePeerIsUnknown) {
  FakePlatform platform;
  platform.trust_answer = true;
  // No server name was sent, yet the URL names its host by name: the peer is
  // neither.
  EXPECT_FALSE(
      IsTlsPeerTrusted(platform, kChain, "GENERIC", "", "origin.example"));
  EXPECT_FALSE(IsTlsPeerTrusted(platform, kChain, "GENERIC", "", ""));
  EXPECT_TRUE(platform.trust_questions.empty());
}

TEST(IsTlsPeerTrustedTest, FailsClosedWithoutAskingOnAnUnusableChain) {
  FakePlatform platform;
  platform.trust_answer = true;
  EXPECT_FALSE(
      IsTlsPeerTrusted(platform, {}, "GENERIC", "a.example", "a.example"));
  EXPECT_FALSE(IsTlsPeerTrusted(platform, {"leaf-der", ""}, "GENERIC",
                                "a.example", "a.example"));
  EXPECT_FALSE(IsTlsPeerTrusted(platform, kChain, "", "a.example", "a.example"));
  EXPECT_TRUE(platform.trust_questions.empty());
}

}  // namespace
}  // namespace internal
}  // namespace http
}  // namespace firebase
