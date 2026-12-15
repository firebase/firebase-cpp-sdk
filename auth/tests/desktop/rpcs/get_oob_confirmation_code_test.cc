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

TEST(GetOobConfirmationCodeTest, SendSignInLinkToEmailRequestAllFields) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  ActionCodeSettings settings;
  settings.url = "https://example.com/finishSignIn";
  settings.handle_code_in_app = true;
  settings.ios_bundle_id = "com.example.ios";
  settings.android_package_name = "com.example.android";
  settings.android_install_if_not_available = true;
  settings.android_minimum_version = "12";
  settings.link_domain = "auth.example.com";

  auto request = RequestT::CreateSendSignInLinkToEmailRequest(
      *app, "APIKEY", "player@example.com", settings, "fr-FR");
  EXPECT_EQ(
      "https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
      "getOobConfirmationCode?key=APIKEY",
      request->options().url);
  EXPECT_EQ("POST", request->options().method);
  EXPECT_EQ(
      "{\n"
      "  \"email\": \"player@example.com\",\n"
      "  \"requestType\": \"EMAIL_SIGNIN\",\n"
      "  \"continueUrl\": \"https://example.com/finishSignIn\",\n"
      "  \"canHandleCodeInApp\": true,\n"
      "  \"iOSBundleId\": \"com.example.ios\",\n"
      "  \"androidPackageName\": \"com.example.android\",\n"
      "  \"androidInstallApp\": true,\n"
      "  \"androidMinimumVersion\": \"12\",\n"
      "  \"linkDomain\": \"auth.example.com\"\n"
      "}\n",
      request->options().post_fields);
  auto locale_it = request->options().header.find("X-Firebase-Locale");
  ASSERT_NE(request->options().header.end(), locale_it);
  EXPECT_EQ("fr-FR", locale_it->second);
}

TEST(GetOobConfirmationCodeTest, SendSignInLinkToEmailRequestMinimalFields) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  ActionCodeSettings settings;
  settings.url = "https://minimal.example.com/finish";
  settings.handle_code_in_app = true;

  auto request = RequestT::CreateSendSignInLinkToEmailRequest(
      *app, "APIKEY", "min@example.com", settings);
  EXPECT_EQ(
      "{\n"
      "  \"email\": \"min@example.com\",\n"
      "  \"requestType\": \"EMAIL_SIGNIN\",\n"
      "  \"continueUrl\": \"https://minimal.example.com/finish\",\n"
      "  \"canHandleCodeInApp\": true\n"
      "}\n",
      request->options().post_fields);
  EXPECT_EQ(request->options().header.end(),
            request->options().header.find("X-Firebase-Locale"));
}

TEST(GetOobConfirmationCodeTest,
     SendSignInLinkToEmailRequestOmitsAndroidFieldsWhenPackageEmpty) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  ActionCodeSettings settings;
  settings.url = "https://example.com/noandroid";
  settings.handle_code_in_app = true;
  settings.android_install_if_not_available = true;
  settings.android_minimum_version = "14";

  auto request = RequestT::CreateSendSignInLinkToEmailRequest(
      *app, "APIKEY", "user@example.com", settings);
  EXPECT_EQ(
      "{\n"
      "  \"email\": \"user@example.com\",\n"
      "  \"requestType\": \"EMAIL_SIGNIN\",\n"
      "  \"continueUrl\": \"https://example.com/noandroid\",\n"
      "  \"canHandleCodeInApp\": true\n"
      "}\n",
      request->options().post_fields);
}

TEST(GetOobConfirmationCodeTest, SendSignInLinkToEmailRequestWithEmulator) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  auth->UseEmulator("localhost", 9099);
  ActionCodeSettings settings;
  settings.url = "https://example.com/emu";
  settings.handle_code_in_app = true;

  auto request = RequestT::CreateSendSignInLinkToEmailRequest(
      *app, "APIKEY", "emu@example.com", settings);
  EXPECT_EQ(
      "http://localhost:9099/www.googleapis.com/identitytoolkit/v3/"
      "relyingparty/getOobConfirmationCode?key=APIKEY",
      request->options().url);
}

}  // namespace auth
}  // namespace firebase
