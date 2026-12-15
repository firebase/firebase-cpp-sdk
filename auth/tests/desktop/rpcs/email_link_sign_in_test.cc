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

#include <memory>
#include <string>

#include "app/src/include/firebase/app.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "auth/src/desktop/rpcs/email_link_sign_in_request.h"
#include "auth/src/desktop/rpcs/email_link_sign_in_response.h"
#include "auth/src/desktop/rpcs/error_codes.h"
#include "auth/src/include/firebase/auth.h"
#include "gtest/gtest.h"

namespace firebase {
namespace auth {

TEST(EmailLinkSignInTest, TestEmailLinkSignInRequest) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  EmailLinkSignInRequest request(*app, "APIKEY_1", "player@example.com",
                                 "oob_code_abc");
  EXPECT_EQ(
      "https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
      "emailLinkSignin?key=APIKEY_1",
      request.options().url);
  EXPECT_EQ("POST", request.options().method);
  EXPECT_EQ(
      "{\n"
      "  \"email\": \"player@example.com\",\n"
      "  \"oobCode\": \"oob_code_abc\"\n"
      "}\n",
      request.options().post_fields);
  EXPECT_EQ(std::string::npos,
            request.options().post_fields.find("returnSecureToken"));

  // SetIdToken(nullptr) must be a no-op.
  request.SetIdToken(nullptr);
  EXPECT_EQ(std::string::npos, request.options().post_fields.find("idToken"));

  // SetIdToken("id_token_xyz") adds idToken between email and oobCode.
  request.SetIdToken("id_token_xyz");
  EXPECT_EQ(
      "{\n"
      "  \"email\": \"player@example.com\",\n"
      "  \"idToken\": \"id_token_xyz\",\n"
      "  \"oobCode\": \"oob_code_abc\"\n"
      "}\n",
      request.options().post_fields);
}

TEST(EmailLinkSignInTest, TestEmailLinkSignInRequestWithEmulator) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  auth->UseEmulator("localhost", 9099);
  EmailLinkSignInRequest request(*app, "APIKEY_2", "emu@example.com",
                                 "emu_oob_code");
  EXPECT_EQ(
      "http://localhost:9099/www.googleapis.com/identitytoolkit/v3/"
      "relyingparty/emailLinkSignin?key=APIKEY_2",
      request.options().url);
  EXPECT_EQ("POST", request.options().method);
}

TEST(EmailLinkSignInTest, TestEmailLinkSignInResponse) {
  EmailLinkSignInResponse response;
  const char header[] = "HTTP/1.1 200 OK\r\n";
  const char body[] =
      "{\n"
      "  \"kind\": \"identitytoolkit#EmailLinkSigninResponse\",\n"
      "  \"localId\": \"uid_12345\",\n"
      "  \"email\": \"player@example.com\",\n"
      "  \"idToken\": \"id_token_val\",\n"
      "  \"refreshToken\": \"refresh_token_val\",\n"
      "  \"expiresIn\": \"3600\",\n"
      "  \"isNewUser\": true\n"
      "}";
  response.ProcessHeader(header, sizeof(header) - 1);
  response.ProcessBody(body, sizeof(body) - 1);
  response.MarkCompleted();

  EXPECT_TRUE(response.IsSuccessful());
  EXPECT_EQ("uid_12345", response.local_id());
  EXPECT_EQ("player@example.com", response.email());
  EXPECT_EQ("id_token_val", response.id_token());
  EXPECT_EQ("refresh_token_val", response.refresh_token());
  EXPECT_TRUE(response.is_new_user());
  EXPECT_EQ(3600, response.expires_in());
}

TEST(EmailLinkSignInTest, TestExpiresInEdgeCases) {
  auto parse_expires_in = [](const std::string& expires_in_json) {
    EmailLinkSignInResponse response;
    const std::string body =
        "{\"localId\":\"uid1\",\"expiresIn\":" + expires_in_json + "}";
    response.ProcessBody(body.c_str(), body.size());
    response.MarkCompleted();
    return response.expires_in();
  };

  EXPECT_EQ(0, parse_expires_in("\"\""));
  EXPECT_EQ(0, parse_expires_in("\"-10\""));
  EXPECT_EQ(0, parse_expires_in("\"3600s\""));
  EXPECT_EQ(0, parse_expires_in("\"99999999999999999999\""));
  EXPECT_EQ(0, parse_expires_in("\"2147483648\""));
  EXPECT_EQ(2147483647, parse_expires_in("\"2147483647\""));
  EXPECT_EQ(0, parse_expires_in("\"0\""));
}

TEST(EmailLinkSignInTest, TestErrorResponsesAndColonSpaceSplitting) {
  auto parse_error = [](const std::string& message) {
    EmailLinkSignInResponse response;
    const std::string body =
        "{\"error\":{\"code\":400,\"message\":\"" + message + "\"}}";
    response.ProcessBody(body.c_str(), body.size());
    response.MarkCompleted();
    EXPECT_FALSE(response.IsSuccessful());
    return response.error_code();
  };

  EXPECT_EQ(kAuthErrorInvalidActionCode, parse_error("INVALID_OOB_CODE"));
  EXPECT_EQ(kAuthErrorExpiredActionCode, parse_error("EXPIRED_OOB_CODE"));
  EXPECT_EQ(kAuthErrorOperationNotAllowed,
            parse_error("OPERATION_NOT_ALLOWED"));
  EXPECT_EQ(kAuthErrorEmailAlreadyInUse, parse_error("EMAIL_EXISTS"));
  EXPECT_EQ(kAuthErrorInvalidActionCode, parse_error("MISSING_OOB_CODE"));
  EXPECT_EQ(kAuthErrorMissingContinueUri, parse_error("MISSING_CONTINUE_URI"));
  EXPECT_EQ(kAuthErrorMissingIosBundleId, parse_error("MISSING_IOS_BUNDLE_ID"));
  EXPECT_EQ(kAuthErrorInvalidLinkDomain,
            parse_error("INVALID_HOSTING_LINK_DOMAIN"));
  EXPECT_EQ(kAuthErrorInvalidLinkDomain,
            parse_error("INVALID_DYNAMIC_LINK_DOMAIN"));
  EXPECT_EQ(kAuthErrorDynamicLinkNotActivated,
            parse_error("DYNAMIC_LINK_NOT_ACTIVATED"));

  // Both "CODE : detail" and "CODE:detail" forms must split cleanly.
  EXPECT_EQ(kAuthErrorUnauthorizedDomain,
            parse_error("UNAUTHORIZED_DOMAIN : Domain not whitelisted"));
  EXPECT_EQ(kAuthErrorInvalidContinueUri,
            parse_error("INVALID_CONTINUE_URI:bad url"));

  // Exact-match entries with colons must still win over prefix splitting.
  EXPECT_EQ(kAuthErrorNoSuchProvider,
            GetAuthErrorCode(
                "INVALID_PROVIDER_ID : Provider Id is not supported.", ""));
  EXPECT_EQ(kAuthErrorInvalidProviderId,
            GetAuthErrorCode("INVALID_PROVIDER_ID:other detail", ""));

  // New error descriptions must be non-empty.
  EXPECT_STRNE("", GetAuthErrorMessage(kAuthErrorMissingContinueUri));
  EXPECT_STRNE("", GetAuthErrorMessage(kAuthErrorInvalidContinueUri));
  EXPECT_STRNE("", GetAuthErrorMessage(kAuthErrorUnauthorizedDomain));
  EXPECT_STRNE("", GetAuthErrorMessage(kAuthErrorMissingIosBundleId));
  EXPECT_STRNE("", GetAuthErrorMessage(kAuthErrorInvalidLinkDomain));
  EXPECT_STRNE("", GetAuthErrorMessage(kAuthErrorDynamicLinkNotActivated));
}

}  // namespace auth
}  // namespace firebase
