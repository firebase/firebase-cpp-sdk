// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "remote_config/src/desktop/remote_config_response.h"

#include <string>

#include "gtest/gtest.h"

namespace firebase {
namespace remote_config {
namespace internal {
namespace {

TEST(RemoteConfigResponseTest, EmptyBody) {
  RemoteConfigResponse response;
  const std::string header = "HTTP/1.1 200 OK\r\n";
  response.ProcessHeader(header.data(), header.size());
  response.ProcessBody("", 0);
  response.MarkCompleted();

  EXPECT_FALSE(response.parse_succeeded());
  EXPECT_TRUE(response.header_completed());
  EXPECT_TRUE(response.body_completed());
  EXPECT_EQ(response.status(), 200);
  EXPECT_TRUE(response.GetEntries().is_null());
  EXPECT_FALSE(response.StatusMatch("UPDATE"));
}

TEST(RemoteConfigResponseTest, HtmlErrorBody) {
  RemoteConfigResponse response;
  const std::string header = "HTTP/1.1 502 Bad Gateway\r\n";
  const std::string body = "<html>502 Bad Gateway</html>";
  response.ProcessHeader(header.data(), header.size());
  response.ProcessBody(body.data(), body.size());
  response.MarkCompleted();

  EXPECT_FALSE(response.parse_succeeded());
  EXPECT_TRUE(response.header_completed());
  EXPECT_TRUE(response.body_completed());
  EXPECT_EQ(response.status(), 502);
  EXPECT_TRUE(response.GetEntries().is_null());
  EXPECT_FALSE(response.StatusMatch("UPDATE"));
}

TEST(RemoteConfigResponseTest, MalformedJsonBody) {
  RemoteConfigResponse response;
  const std::string header = "HTTP/1.1 200 OK\r\n";
  const std::string body = "{not valid json";
  response.ProcessHeader(header.data(), header.size());
  response.ProcessBody(body.data(), body.size());
  response.MarkCompleted();

  EXPECT_FALSE(response.parse_succeeded());
  EXPECT_TRUE(response.header_completed());
  EXPECT_TRUE(response.body_completed());
  EXPECT_TRUE(response.GetEntries().is_null());
  EXPECT_FALSE(response.StatusMatch("UPDATE"));
}

TEST(RemoteConfigResponseTest, TruncatedJsonBody) {
  RemoteConfigResponse response;
  const std::string header = "HTTP/1.1 200 OK\r\n";
  // Valid prefix populates builder_ before failing mid-object, leaving the
  // FlatBufferBuilder non-empty and unfinished.
  const std::string body =
      R"({"appName": "com.example.truncated", "entries": {"alpha": "one")";
  response.ProcessHeader(header.data(), header.size());
  response.ProcessBody(body.data(), body.size());
  response.MarkCompleted();

  EXPECT_FALSE(response.parse_succeeded());
  EXPECT_TRUE(response.header_completed());
  EXPECT_TRUE(response.body_completed());
  EXPECT_TRUE(response.GetEntries().is_null());
  EXPECT_FALSE(response.StatusMatch("UPDATE"));
}

TEST(RemoteConfigResponseTest, NonJsonIdlBody) {
  RemoteConfigResponse response;
  const std::string header = "HTTP/1.1 200 OK\r\n";
  // FlatBuffers IDL declarations must be rejected by ParseJson().
  const std::string body = "namespace foo;";
  response.ProcessHeader(header.data(), header.size());
  response.ProcessBody(body.data(), body.size());
  response.MarkCompleted();

  EXPECT_FALSE(response.parse_succeeded());
  EXPECT_TRUE(response.header_completed());
  EXPECT_TRUE(response.body_completed());
  EXPECT_TRUE(response.GetEntries().is_null());
  EXPECT_FALSE(response.StatusMatch("UPDATE"));
}

TEST(RemoteConfigResponseTest, IdlIncludeDirectiveRejected) {
  RemoteConfigResponse response;
  const std::string header = "HTTP/1.1 200 OK\r\n";
  const std::string body = "include \"/etc/passwd\";";
  response.ProcessHeader(header.data(), header.size());
  response.ProcessBody(body.data(), body.size());
  response.MarkCompleted();

  EXPECT_FALSE(response.parse_succeeded());
  EXPECT_TRUE(response.header_completed());
  EXPECT_TRUE(response.body_completed());
  EXPECT_TRUE(response.GetEntries().is_null());
  EXPECT_FALSE(response.StatusMatch("UPDATE"));
}

TEST(RemoteConfigResponseTest, IdlSchemaOverrideRejected) {
  RemoteConfigResponse response;
  const std::string header = "HTTP/1.1 200 OK\r\n";
  const std::string body =
      "table Fake { x: int; } root_type Fake; { \"x\": 1 }";
  response.ProcessHeader(header.data(), header.size());
  response.ProcessBody(body.data(), body.size());
  response.MarkCompleted();

  EXPECT_FALSE(response.parse_succeeded());
  EXPECT_TRUE(response.header_completed());
  EXPECT_TRUE(response.body_completed());
  EXPECT_TRUE(response.GetEntries().is_null());
  EXPECT_FALSE(response.StatusMatch("UPDATE"));
}

TEST(RemoteConfigResponseTest, CorruptBinaryBody) {
  RemoteConfigResponse response;
  const std::string header = "HTTP/1.1 200 OK\r\n";
  const std::string body = "\x01\x02\xff\xfe\x80\x10\x20\x30";
  response.ProcessHeader(header.data(), header.size());
  response.ProcessBody(body.data(), body.size());
  response.MarkCompleted();

  EXPECT_FALSE(response.parse_succeeded());
  EXPECT_TRUE(response.header_completed());
  EXPECT_TRUE(response.body_completed());
  EXPECT_TRUE(response.GetEntries().is_null());
  EXPECT_FALSE(response.StatusMatch("UPDATE"));
}

TEST(RemoteConfigResponseTest, ValidJsonWithEntries) {
  RemoteConfigResponse response;
  const std::string header = "HTTP/1.1 200 OK\r\n";
  const std::string body = R"({
    "entries": {
      "key_alpha": "val_one",
      "key_beta": "val_two"
    },
    "appName": "com.example.valid",
    "state": "UPDATE"
  })";
  response.ProcessHeader(header.data(), header.size());
  response.ProcessBody(body.data(), body.size());
  response.MarkCompleted();

  EXPECT_TRUE(response.parse_succeeded());
  EXPECT_TRUE(response.header_completed());
  EXPECT_TRUE(response.body_completed());
  EXPECT_EQ(response.status(), 200);
  EXPECT_TRUE(response.StatusMatch("UPDATE"));

  Variant entries = response.GetEntries();
  ASSERT_TRUE(entries.is_map());
  EXPECT_EQ(entries.map().size(), 2u);
  EXPECT_EQ(entries.map().at(Variant("key_alpha")), Variant("val_one"));
  EXPECT_EQ(entries.map().at(Variant("key_beta")), Variant("val_two"));
}

TEST(RemoteConfigResponseTest, ValidJsonWithoutEntries) {
  RemoteConfigResponse response;
  const std::string header = "HTTP/1.1 200 OK\r\n";
  const std::string body = R"({"state": "NO_CHANGE"})";
  response.ProcessHeader(header.data(), header.size());
  response.ProcessBody(body.data(), body.size());
  response.MarkCompleted();

  EXPECT_TRUE(response.parse_succeeded());
  EXPECT_TRUE(response.header_completed());
  EXPECT_TRUE(response.body_completed());
  EXPECT_TRUE(response.StatusMatch("NO_CHANGE"));
  EXPECT_TRUE(response.GetEntries().is_null());
}

TEST(RemoteConfigResponseTest, ValidJsonWithEmptyEntries) {
  RemoteConfigResponse response;
  const std::string header = "HTTP/1.1 200 OK\r\n";
  const std::string body = R"({"state": "UPDATE", "entries": {}})";
  response.ProcessHeader(header.data(), header.size());
  response.ProcessBody(body.data(), body.size());
  response.MarkCompleted();

  EXPECT_TRUE(response.parse_succeeded());
  EXPECT_TRUE(response.header_completed());
  EXPECT_TRUE(response.body_completed());
  EXPECT_TRUE(response.StatusMatch("UPDATE"));
  Variant entries = response.GetEntries();
  ASSERT_TRUE(entries.is_map());
  EXPECT_TRUE(entries.map().empty());
}

}  // namespace
}  // namespace internal
}  // namespace remote_config
}  // namespace firebase
