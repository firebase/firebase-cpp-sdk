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
#include <string>

#include "app/rest/transport_builder.h"
#include "app/src/include/firebase/app.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "auth/src/desktop/rpcs/error_codes.h"
#include "auth/src/desktop/rpcs/verify_password_request.h"
#include "auth/src/desktop/rpcs/verify_password_response.h"
#include "auth/src/include/firebase/auth.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace firebase {
namespace auth {

// Test VerifyPasswordRequest
TEST(VerifyPasswordTest, TestVerifyPasswordRequest) {
  std::unique_ptr<App> app(testing::CreateApp());
  VerifyPasswordRequest request(*app, "APIKEY", "abc@email", "pwd");
  EXPECT_EQ(
      "https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
      "verifyPassword?key=APIKEY",
      request.options().url);
  EXPECT_EQ(
      "{\n"
      "  \"email\": \"abc@email\",\n"
      "  \"password\": \"pwd\",\n"
      "  \"returnSecureToken\": true\n"
      "}\n",
      request.options().post_fields);
}

TEST(VerifyPasswordTest, TestVerifyPasswordRequestWithEmulator) {
  std::unique_ptr<App> app(testing::CreateApp());
  Auth::GetAuth(app.get())->UseEmulator("localhost", 9099);
  VerifyPasswordRequest request(*app, "APIKEY", "abc@email", "pwd");
  EXPECT_EQ(
      "http://localhost:9099/www.googleapis.com/identitytoolkit/v3/"
      "relyingparty/verifyPassword?key=APIKEY",
      request.options().url);
}

// Test VerifyPasswordResponse
TEST(VerifyPasswordTest, TestVerifyPasswordResponse) {
  std::unique_ptr<App> app(testing::CreateApp());
  VerifyPasswordResponse response;
  // An example HTTP response JSON in the exact format we get from real server
  // with token string replaced by dummy string.
  const char body[] =
      "{\n"
      " \"kind\": \"identitytoolkit#VerifyPasswordResponse\",\n"
      " \"localId\": \"localid123\",\n"
      " \"email\": \"abc@email\",\n"
      " \"displayName\": \"ABC\",\n"
      " \"idToken\": \"idtoken123\",\n"
      " \"registered\": true,\n"
      " \"refreshToken\": \"refreshtoken123\",\n"
      " \"expiresIn\": \"3600\",\n"
      " \"photoUrl\": \"dp.google\"\n"
      "}";
  response.ProcessBody(body, sizeof(body));
  response.MarkCompleted();
  EXPECT_EQ("localid123", response.local_id());
  EXPECT_EQ("abc@email", response.email());
  EXPECT_EQ("ABC", response.display_name());
  EXPECT_EQ("idtoken123", response.id_token());
  EXPECT_EQ("refreshtoken123", response.refresh_token());
  EXPECT_EQ("dp.google", response.photo_url());
  EXPECT_EQ(3600, response.expires_in());
}

TEST(VerifyPasswordTest, TestErrorResponse) {
  std::unique_ptr<App> app(testing::CreateApp());
  VerifyPasswordResponse response;
  const char body[] =
      "{\n"
      "  \"error\": {\n"
      "    \"code\": 400,\n"
      "    \"message\": \"WEAK_PASSWORD\",\n"
      "    \"errors\": [\n"
      "      {\n"
      "        \"reason\": \"some reason\"\n"
      "      }\n"
      "    ]\n"
      "  }\n"
      "}";
  response.ProcessBody(body, sizeof(body));
  response.MarkCompleted();

  EXPECT_EQ(kAuthErrorWeakPassword, response.error_code());

  // Make sure response doesn't crash on access.
  EXPECT_EQ("", response.local_id());
  EXPECT_EQ("", response.email());
  EXPECT_EQ("", response.display_name());
  EXPECT_EQ("", response.id_token());
  EXPECT_EQ("", response.refresh_token());
  EXPECT_EQ("", response.photo_url());
  EXPECT_EQ(0, response.expires_in());
}

TEST(VerifyPasswordTest, TestBlockingFunctionErrorResponse) {
  std::unique_ptr<App> app(testing::CreateApp());
  VerifyPasswordResponse response;
  const char body[] =
      "{\n"
      "  \"error\": {\n"
      "    \"code\": 400,\n"
      "    \"message\": \"BLOCKING_FUNCTION_ERROR_RESPONSE: HTTP Cloud "
      "Function returned an error: "
      "{\\\"error\\\":{\\\"status\\\":\\\"FAILED_PRECONDITION\\\","
      "\\\"message\\\":\\\"Custom blocking message\\\"}}\",\n"
      "    \"errors\": [\n"
      "      {\n"
      "        \"message\": \"BLOCKING_FUNCTION_ERROR_RESPONSE: HTTP Cloud "
      "Function returned an error: "
      "{\\\"error\\\":{\\\"status\\\":\\\"FAILED_PRECONDITION\\\","
      "\\\"message\\\":\\\"Custom blocking message\\\"}}\",\n"
      "        \"domain\": \"global\",\n"
      "        \"reason\": \"invalid\"\n"
      "      }\n"
      "    ]\n"
      "  }\n"
      "}";
  response.ProcessBody(body, sizeof(body) - 1);
  response.MarkCompleted();

  const std::string expected_message =
      "BLOCKING_FUNCTION_ERROR_RESPONSE: HTTP Cloud Function returned an "
      "error: {\"error\":{\"status\":\"FAILED_PRECONDITION\","
      "\"message\":\"Custom blocking message\"}}";
  EXPECT_EQ(kAuthErrorFailure, response.error_code());
  EXPECT_EQ(expected_message, response.error_message());
  EXPECT_EQ(expected_message, GetAuthErrorMessage(response.error_code(),
                                                  response.error_message()));
}

TEST(VerifyPasswordTest, TestBlockingFunctionErrorNotHijackedByKnownTokens) {
  const std::string blocking_with_weak_password =
      "BLOCKING_FUNCTION_ERROR_RESPONSE: HTTP Cloud Function returned an "
      "error: {\"error\":{\"status\":\"FAILED_PRECONDITION\","
      "\"message\":\"WEAK_PASSWORD policy rejected\"}}";
  EXPECT_EQ(kAuthErrorFailure,
            GetAuthErrorCode(blocking_with_weak_password, "invalid"));
  EXPECT_EQ(
      blocking_with_weak_password,
      GetAuthErrorMessage(kAuthErrorFailure, blocking_with_weak_password));
}

TEST(VerifyPasswordTest, TestGetAuthErrorMessageCombinesKnownAndCustomDetails) {
  EXPECT_EQ("The password is invalid or the user does not have a password.",
            GetAuthErrorMessage(kAuthErrorWrongPassword, "INVALID_PASSWORD"));
  EXPECT_EQ("User was not linked to an account with the given provider.",
            GetAuthErrorMessage(
                kAuthErrorNoSuchProvider,
                "INVALID_PROVIDER_ID : Provider Id is not supported."));
  EXPECT_EQ(
      "The given password is invalid. [ Password should be at least 6 "
      "characters ]",
      GetAuthErrorMessage(
          kAuthErrorWeakPassword,
          "WEAK_PASSWORD : Password should be at least 6 characters"));
  EXPECT_EQ(
      "The supplied auth credential is malformed or has expired. [ "
      "Unsuccessful response from https://example.com ]",
      GetAuthErrorMessage(kAuthErrorInvalidCredential,
                          "INVALID_IDP_RESPONSE: Unsuccessful response from "
                          "https://example.com"));
  EXPECT_EQ("An internal error has occurred.",
            GetAuthErrorMessage(kAuthErrorFailure, "   "));
}

TEST(VerifyPasswordTest,
     TestGetAuthErrorMessagePreservesProseWithUrlsAndIpv6Intact) {
  const std::string app_not_authorized_prefix =
      "This app is not authorized to use Firebase Authentication. Please "
      "verify that the correct package name and SHA-1 are configured in the "
      "Firebase Console.";
  const std::string referer_url_error =
      "Requests from referer https://example.com are blocked.";
  EXPECT_EQ(kAuthErrorAppNotAuthorized,
            GetAuthErrorCode(referer_url_error, "ipRefererBlocked"));
  EXPECT_EQ(app_not_authorized_prefix + " [ " + referer_url_error + " ]",
            GetAuthErrorMessage(kAuthErrorAppNotAuthorized, referer_url_error));

  const std::string ipv6_error = "Requests from IP 2001:db8::1 are blocked.";
  EXPECT_EQ(kAuthErrorAppNotAuthorized,
            GetAuthErrorCode(ipv6_error, "ipRefererBlocked"));
  EXPECT_EQ(app_not_authorized_prefix + " [ " + ipv6_error + " ]",
            GetAuthErrorMessage(kAuthErrorAppNotAuthorized, ipv6_error));

  const std::string leading_ipv6_error = "2001:db8::1 is blocked.";
  EXPECT_EQ(
      app_not_authorized_prefix + " [ " + leading_ipv6_error + " ]",
      GetAuthErrorMessage(kAuthErrorAppNotAuthorized, leading_ipv6_error));

  const std::string uppercase_url_error =
      "HTTPS://example.com/auth is blocked.";
  EXPECT_EQ(
      app_not_authorized_prefix + " [ " + uppercase_url_error + " ]",
      GetAuthErrorMessage(kAuthErrorAppNotAuthorized, uppercase_url_error));
}

}  // namespace auth
}  // namespace firebase
