// Copyright 2017 Google LLC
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

#include <memory>

#include "app/rest/transport_builder.h"
#include "app/src/app_common.h"
#include "app/src/include/firebase/app.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "auth/src/desktop/rpcs/create_auth_uri_request.h"
#include "auth/src/desktop/rpcs/create_auth_uri_response.h"
#include "auth/src/include/firebase/auth.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace firebase {
namespace auth {

// Test CreateAuthUriRequest
TEST(CreateAuthUriTest, TestCreateAuthUriRequest) {
  std::unique_ptr<App> app(testing::CreateApp());
  CreateAuthUriRequest request(*app, "APIKEY", "email");
  EXPECT_EQ(
      "https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
      "createAuthUri?key=APIKEY",
      request.options().url);
  EXPECT_EQ(
      "{\n"
      "  \"identifier\": \"email\",\n"
      "  \"continueUri\": \"http://localhost\"\n"
      "}\n",
      request.options().post_fields);
}

TEST(CreateAuthUriTest, TestCreateAuthUriRequestWithTenantId) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  CreateAuthUriRequest with_tenant(*app, "APIKEY", "email", "tenant-123");
  EXPECT_EQ(
      "{\n"
      "  \"identifier\": \"email\",\n"
      "  \"continueUri\": \"http://localhost\",\n"
      "  \"tenantId\": \"tenant-123\"\n"
      "}\n",
      with_tenant.options().post_fields);

  CreateAuthUriRequest with_null(*app, "APIKEY", "email", nullptr);
  EXPECT_EQ(std::string::npos,
            with_null.options().post_fields.find("tenantId"));

  CreateAuthUriRequest with_empty(*app, "APIKEY", "email", "");
  EXPECT_EQ(std::string::npos,
            with_empty.options().post_fields.find("tenantId"));
}

TEST(CreateAuthUriTest, TestCreateAuthUriRequestWithEmulator) {
  std::unique_ptr<App> app(testing::CreateApp());
  Auth::GetAuth(app.get())->UseEmulator("localhost", 9099);
  CreateAuthUriRequest request(*app, "APIKEY", "email");
  EXPECT_EQ(
      "http://localhost:9099/www.googleapis.com/identitytoolkit/v3/"
      "relyingparty/createAuthUri?key=APIKEY",
      request.options().url);
}

// Test CreateAuthUriResponse
TEST(CreateAuthUriTest, TestCreateAuthUriResponse) {
  std::unique_ptr<App> app(testing::CreateApp());
  CreateAuthUriResponse response;
  // An example HTTP response JSON in the exact format we get from real server
  // with token string replaced by dummy string.
  const char body[] =
      "{\n"
      " \"kind\": \"identitytoolkit#CreateAuthUriResponse\",\n"
      " \"allProviders\": [\n"
      "  \"password\"\n"
      " ],\n"
      " \"registered\": true,\n"
      " \"sessionId\": \"cdefgab\"\n"
      "}";
  response.ProcessBody(body, sizeof(body));
  response.MarkCompleted();
  EXPECT_THAT(response.providers(), ::testing::ElementsAre("password"));
  EXPECT_TRUE(response.registered());
}

}  // namespace auth
}  // namespace firebase
