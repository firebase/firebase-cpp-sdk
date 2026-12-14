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
#include "app/src/include/firebase/app.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "auth/src/desktop/rpcs/get_oob_confirmation_code_request.h"
#include "auth/src/desktop/rpcs/get_oob_confirmation_code_response.h"
#include "auth/src/include/firebase/auth.h"
#include "auth/tests/desktop/rpcs/test_util.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace firebase {
namespace auth {

typedef GetOobConfirmationCodeRequest RequestT;
typedef GetOobConfirmationCodeResponse ResponseT;

// Test SetVerifyEmailRequest
TEST(GetOobConfirmationCodeTest, SendVerifyEmailRequest) {
  std::unique_ptr<App> app(testing::CreateApp());
  auto request = RequestT::CreateSendEmailVerificationRequest(*app, "APIKEY");
  request->SetIdToken("token");
  EXPECT_EQ(
      "https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
      "getOobConfirmationCode?key=APIKEY",
      request->options().url);
  EXPECT_EQ(
      "{\n"
      "  \"idToken\": \"token\",\n"
      "  \"requestType\": \"VERIFY_EMAIL\"\n"
      "}\n",
      request->options().post_fields);
}

TEST(GetOobConfirmationCodeTest, SendVerifyEmailRequestWithEmulator) {
  std::unique_ptr<App> app(testing::CreateApp());
  Auth::GetAuth(app.get())->UseEmulator("localhost", 9099);
  auto request = RequestT::CreateSendEmailVerificationRequest(*app, "APIKEY");
  EXPECT_EQ(
      "http://localhost:9099/www.googleapis.com/identitytoolkit/v3/"
      "relyingparty/getOobConfirmationCode?key=APIKEY",
      request->options().url);
}

TEST(GetOobConfirmationCodeTest, SendPasswordResetEmailRequest) {
  std::unique_ptr<App> app(testing::CreateApp());
  auto request =
      RequestT::CreateSendPasswordResetEmailRequest(*app, "APIKEY", "email");
  EXPECT_EQ(
      "https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
      "getOobConfirmationCode?key=APIKEY",
      request->options().url);
  EXPECT_EQ(
      "{\n"
      "  \"email\": \"email\",\n"
      "  \"requestType\": \"PASSWORD_RESET\"\n"
      "}\n",
      request->options().post_fields);
}

TEST(GetOobConfirmationCodeTest, SendPasswordResetEmailRequestWithTenantId) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  auto with_tenant = RequestT::CreateSendPasswordResetEmailRequest(
      *app, "APIKEY", "email", nullptr, "tenant-123");
  EXPECT_EQ(
      "{\n"
      "  \"email\": \"email\",\n"
      "  \"requestType\": \"PASSWORD_RESET\",\n"
      "  \"tenantId\": \"tenant-123\"\n"
      "}\n",
      with_tenant->options().post_fields);

  auto with_null = RequestT::CreateSendPasswordResetEmailRequest(
      *app, "APIKEY", "email", nullptr, nullptr);
  EXPECT_EQ(std::string::npos,
            with_null->options().post_fields.find("tenantId"));

  auto with_empty = RequestT::CreateSendPasswordResetEmailRequest(
      *app, "APIKEY", "email", nullptr, "");
  EXPECT_EQ(std::string::npos,
            with_empty->options().post_fields.find("tenantId"));
}

TEST(GetOobConfirmationCodeTest,
     AuthenticatedOobRequestsOmitTenantIdWhenAuthHasTenant) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  auth->set_tenant_id("tenant-123");

  auto verify_email =
      RequestT::CreateSendEmailVerificationRequest(*app, "APIKEY");
  verify_email->SetIdToken("token");
  EXPECT_EQ(std::string::npos,
            verify_email->options().post_fields.find("tenantId"));

  auto verify_and_change =
      RequestT::CreateSendEmailVerificationBeforeUpdatingEmailRequest(
          *app, "APIKEY", "new@email");
  verify_and_change->SetIdToken("token");
  EXPECT_EQ(std::string::npos,
            verify_and_change->options().post_fields.find("tenantId"));
}

// Test GetOobConfirmationCodeResponse
TEST(GetOobConfirmationCodeTest, TestGetOobConfirmationCodeResponse) {
  std::unique_ptr<App> app(testing::CreateApp());
  ResponseT response;
  // An example HTTP response JSON in the exact format we get from real server
  // with token string replaced by dummy string.
  const char body[] =
      "{\n"
      " \"kind\": \"identitytoolkit#GetOobConfirmationCodeResponse\",\n"
      " \"email\": \"my@email\"\n"
      "}";
  response.ProcessBody(body, sizeof(body));
  response.MarkCompleted();
}

}  // namespace auth
}  // namespace firebase
