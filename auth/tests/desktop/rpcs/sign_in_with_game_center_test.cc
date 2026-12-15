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

#include <cstdint>
#include <limits>
#include <memory>
#include <string>

#include "app/src/base64.h"
#include "app/src/function_registry.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/future.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/reference_counted_future_impl.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "auth/src/desktop/auth_providers/gamecenter_auth_credential.h"
#include "auth/src/desktop/rpcs/error_codes.h"
#include "auth/src/desktop/rpcs/sign_in_with_game_center_request.h"
#include "auth/src/desktop/rpcs/sign_in_with_game_center_response.h"
#include "auth/src/desktop/rpcs/verify_assertion_request.h"
#include "auth/src/desktop/rpcs/verify_password_request.h"
#include "auth/src/include/firebase/auth.h"
#include "auth/src/include/firebase/auth/credential.h"
#include "auth/src/include/firebase/auth/types.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace firebase {
namespace auth {
namespace {

using ::testing::HasSubstr;
using ::testing::Not;

GameCenterAssertion MakeValidAssertion() {
  GameCenterAssertion assertion;
  assertion.team_player_id = "T:1234567890";
  assertion.game_player_id = "G:9876543210";
  assertion.public_key_url =
      "https://static.gc.apple.com/public-key/gc-prod-11.cer";
  assertion.signature = "base64url_unpadded_signature";
  assertion.salt = "base64url_unpadded_salt";
  assertion.timestamp = 1735689600123ULL;
  assertion.display_name = "PlayerOne";
  assertion.bundle_id = "com.example.macosgame";
  return assertion;
}

SignInWithGameCenterResponse ParseResponse(const std::string& json_body,
                                           int status_code = 200) {
  SignInWithGameCenterResponse response;
  response.set_status(status_code);
  response.ProcessBody(json_body.c_str(), json_body.size());
  response.MarkCompleted();
  return response;
}

std::string MakeBackendErrorJson(const std::string& error_message) {
  return std::string(
             "{\n"
             "  \"error\": {\n"
             "    \"code\": 400,\n"
             "    \"message\": \"") +
         error_message +
         "\",\n"
         "    \"errors\": [\n"
         "      {\n"
         "        \"reason\": \"invalid\"\n"
         "      }\n"
         "    ]\n"
         "  }\n"
         "}";
}

struct FakeAppCheckContext {
  ReferenceCountedFutureImpl future_api{1};
  std::string token;
};

FakeAppCheckContext* g_fake_app_check_context = nullptr;

bool FakeAppCheckGetTokenAsync(::firebase::App* /*app*/, void* /*args*/,
                               void* out) {
  if (!g_fake_app_check_context || !out) {
    return false;
  }
  const SafeFutureHandle<std::string> handle =
      g_fake_app_check_context->future_api.SafeAlloc<std::string>(0);
  auto* out_future = static_cast<Future<std::string>*>(out);
  *out_future = MakeFuture(&g_fake_app_check_context->future_api, handle);
  g_fake_app_check_context->future_api.CompleteWithResult(
      handle, 0, "", g_fake_app_check_context->token);
  return true;
}

TEST(SignInWithGameCenterTest, ProductionUrlAndSerializedFields) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  const GameCenterAssertion assertion = MakeValidAssertion();
  SignInWithGameCenterRequest request(*app, "APIKEY", assertion);

  EXPECT_EQ(
      "https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
      "signInWithGameCenter?key=APIKEY",
      request.options().url);

  const std::string& body = request.options().post_fields;
  EXPECT_THAT(body, HasSubstr("\"teamPlayerId\": \"T:1234567890\""));
  EXPECT_THAT(body, HasSubstr("\"gamePlayerId\": \"G:9876543210\""));
  EXPECT_THAT(
      body,
      HasSubstr("\"publicKeyUrl\": "
                "\"https://static.gc.apple.com/public-key/gc-prod-11.cer\""));
  EXPECT_THAT(body,
              HasSubstr("\"signature\": \"base64url_unpadded_signature\""));
  EXPECT_THAT(body, HasSubstr("\"salt\": \"base64url_unpadded_salt\""));
  EXPECT_THAT(body, HasSubstr("\"timestamp\": 1735689600123"));
  EXPECT_THAT(body, HasSubstr("\"displayName\": \"PlayerOne\""));
  EXPECT_THAT(body, Not(HasSubstr("returnSecureToken")));
  EXPECT_THAT(body, Not(HasSubstr("idToken")));
}

TEST(SignInWithGameCenterTest, OmitsEmptyDisplayNameAndAddsIdTokenForLink) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  GameCenterAssertion assertion = MakeValidAssertion();
  assertion.display_name.clear();

  SignInWithGameCenterRequest request(*app, "APIKEY", assertion);
  EXPECT_THAT(request.options().post_fields, Not(HasSubstr("displayName")));
  EXPECT_THAT(request.options().post_fields,
              Not(HasSubstr("returnSecureToken")));

  request.SetIdToken("existing_user_id_token");
  EXPECT_THAT(request.options().post_fields,
              HasSubstr("\"idToken\": \"existing_user_id_token\""));
  EXPECT_THAT(request.options().post_fields,
              Not(HasSubstr("returnSecureToken")));
}

TEST(SignInWithGameCenterTest, UsesEmulatorUrlWhenConfigured) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  auth->UseEmulator("localhost", 9099);

  SignInWithGameCenterRequest request(*app, "APIKEY", MakeValidAssertion());
  EXPECT_EQ(
      "http://localhost:9099/www.googleapis.com/identitytoolkit/v3/"
      "relyingparty/signInWithGameCenter?key=APIKEY",
      request.options().url);
}

TEST(SignInWithGameCenterTest, ExistingRequestsOmitGameCenterFields) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));

  VerifyPasswordRequest password_request(*app, "APIKEY", "user@example.com",
                                         "secret123");
  EXPECT_THAT(password_request.options().post_fields,
              Not(HasSubstr("timestamp")));
  EXPECT_THAT(password_request.options().post_fields,
              Not(HasSubstr("teamPlayerId")));
  EXPECT_THAT(password_request.options().post_fields,
              Not(HasSubstr("gamePlayerId")));
  EXPECT_THAT(password_request.options().post_fields,
              Not(HasSubstr("publicKeyUrl")));
  EXPECT_THAT(password_request.options().post_fields,
              Not(HasSubstr("signature")));
  EXPECT_THAT(password_request.options().post_fields, Not(HasSubstr("salt")));

  auto assertion_request = VerifyAssertionRequest::FromIdToken(
      *app, "APIKEY", "google.com", "google_id_token");
  EXPECT_THAT(assertion_request->options().post_fields,
              Not(HasSubstr("timestamp")));
  EXPECT_THAT(assertion_request->options().post_fields,
              Not(HasSubstr("teamPlayerId")));
  EXPECT_THAT(assertion_request->options().post_fields,
              Not(HasSubstr("gamePlayerId")));
  EXPECT_THAT(assertion_request->options().post_fields,
              Not(HasSubstr("publicKeyUrl")));
  EXPECT_THAT(assertion_request->options().post_fields,
              Not(HasSubstr("signature")));
  EXPECT_THAT(assertion_request->options().post_fields, Not(HasSubstr("salt")));
}

TEST(SignInWithGameCenterTest, BundleIdHeaderPrecedence) {
  AppOptions options = testing::MockAppOptions();
  options.set_package_name("com.example.optionsbundle");
  std::unique_ptr<App> app_with_pkg(testing::CreateApp(options));
  std::unique_ptr<Auth> auth_with_pkg(Auth::GetAuth(app_with_pkg.get()));

  // assertion.bundle_id overrides app.options().package_name().
  GameCenterAssertion assertion = MakeValidAssertion();
  assertion.bundle_id = "com.example.assertionbundle";
  SignInWithGameCenterRequest override_req(*app_with_pkg, "APIKEY", assertion);
  auto it = override_req.options().header.find("X-Ios-Bundle-Identifier");
  ASSERT_NE(it, override_req.options().header.end());
  EXPECT_EQ("com.example.assertionbundle", it->second);

  // Empty assertion.bundle_id falls back to app.options().package_name().
  assertion.bundle_id.clear();
  SignInWithGameCenterRequest fallback_req(*app_with_pkg, "APIKEY", assertion);
  it = fallback_req.options().header.find("X-Ios-Bundle-Identifier");
  ASSERT_NE(it, fallback_req.options().header.end());
  EXPECT_EQ("com.example.optionsbundle", it->second);

  // Header is omitted when both assertion.bundle_id and package_name() are
  // empty.
  auth_with_pkg.reset();
  app_with_pkg.reset();
  AppOptions empty_pkg_options = testing::MockAppOptions();
  empty_pkg_options.set_package_name("");
  std::unique_ptr<App> app_without_pkg(testing::CreateApp(empty_pkg_options));
  std::unique_ptr<Auth> auth_without_pkg(Auth::GetAuth(app_without_pkg.get()));
  SignInWithGameCenterRequest omitted_req(*app_without_pkg, "APIKEY",
                                          assertion);
  EXPECT_EQ(omitted_req.options().header.find("X-Ios-Bundle-Identifier"),
            omitted_req.options().header.end());
}

TEST(SignInWithGameCenterTest, AttachesAppCheckHeaderWhenRegistered) {
  std::unique_ptr<App> app(testing::CreateApp());
  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  FakeAppCheckContext app_check_context;
  app_check_context.token = "fake_app_check_attestation_token";
  g_fake_app_check_context = &app_check_context;

  ASSERT_TRUE(app->function_registry()->RegisterFunction(
      ::firebase::internal::FnAppCheckGetTokenAsync,
      FakeAppCheckGetTokenAsync));

  SignInWithGameCenterRequest request(*app, "APIKEY", MakeValidAssertion());

  ASSERT_TRUE(app->function_registry()->UnregisterFunction(
      ::firebase::internal::FnAppCheckGetTokenAsync));
  g_fake_app_check_context = nullptr;

  auto it = request.options().header.find("X-Firebase-AppCheck");
  ASSERT_NE(it, request.options().header.end());
  EXPECT_EQ("fake_app_check_attestation_token", it->second);
}

TEST(SignInWithGameCenterTest, ParsesFullSuccessResponse) {
  const std::string body =
      "{\n"
      "  \"localId\": \"firebase_uid_123\",\n"
      "  \"idToken\": \"id_token_abc\",\n"
      "  \"refreshToken\": \"refresh_token_xyz\",\n"
      "  \"expiresIn\": \"3600\",\n"
      "  \"isNewUser\": true,\n"
      "  \"displayName\": \"PlayerOne\",\n"
      "  \"playerId\": \"legacy_player_id\",\n"
      "  \"teamPlayerId\": \"T:1234567890\",\n"
      "  \"gamePlayerId\": \"G:9876543210\"\n"
      "}";

  const SignInWithGameCenterResponse response = ParseResponse(body);
  EXPECT_TRUE(response.IsSuccessful());
  EXPECT_EQ(kAuthErrorNone, response.error_code());
  EXPECT_EQ("firebase_uid_123", response.local_id());
  EXPECT_EQ("id_token_abc", response.id_token());
  EXPECT_EQ("refresh_token_xyz", response.refresh_token());
  EXPECT_EQ(3600, response.expires_in());
  EXPECT_TRUE(response.is_new_user());
  EXPECT_EQ("PlayerOne", response.display_name());
  EXPECT_EQ("legacy_player_id", response.player_id());
  EXPECT_EQ("T:1234567890", response.team_player_id());
  EXPECT_EQ("G:9876543210", response.game_player_id());
}

TEST(SignInWithGameCenterTest, HandlesMalformedAndEdgeExpiresInValues) {
  // Missing expiresIn.
  EXPECT_EQ(0, ParseResponse("{\"localId\": \"u1\"}").expires_in());
  // Empty string.
  EXPECT_EQ(0, ParseResponse("{\"expiresIn\": \"\"}").expires_in());
  // Non-numeric string.
  EXPECT_EQ(0, ParseResponse("{\"expiresIn\": \"not_a_number\"}").expires_in());
  // Trailing garbage.
  EXPECT_EQ(0, ParseResponse("{\"expiresIn\": \"3600s\"}").expires_in());
  // Negative value.
  EXPECT_EQ(0, ParseResponse("{\"expiresIn\": \"-60\"}").expires_in());
  // Integer overflow.
  EXPECT_EQ(
      0,
      ParseResponse("{\"expiresIn\": \"99999999999999999999\"}").expires_in());
  // Valid zero.
  EXPECT_EQ(0, ParseResponse("{\"expiresIn\": \"0\"}").expires_in());
}

TEST(SignInWithGameCenterTest, MapsBackendErrorsAndHasDescriptions) {
  struct ErrorMappingCase {
    const char* backend_code;
    AuthError expected_error;
  };
  const ErrorMappingCase kCases[] = {
      {"INVALID_IDP_RESPONSE", kAuthErrorInvalidCredential},
      {"MISSING_IOS_BUNDLE_ID", kAuthErrorMissingIosBundleId},
      {"PROVIDER_ALREADY_LINKED", kAuthErrorProviderAlreadyLinked},
      {"FEDERATED_USER_ID_ALREADY_LINKED", kAuthErrorCredentialAlreadyInUse},
      {"REJECTED_CREDENTIAL", kAuthErrorRejectedCredential},
      {"UNSUPPORTED_TENANT_OPERATION", kAuthErrorUnsupportedTenantOperation},
      {"OPERATION_NOT_ALLOWED", kAuthErrorOperationNotAllowed},
      {"USER_DISABLED", kAuthErrorUserDisabled},
      {"QUOTA_EXCEEDED", kAuthErrorQuotaExceeded},
  };

  for (const auto& tc : kCases) {
    const SignInWithGameCenterResponse response =
        ParseResponse(MakeBackendErrorJson(tc.backend_code), 400);
    EXPECT_FALSE(response.IsSuccessful()) << tc.backend_code;
    EXPECT_EQ(tc.expected_error, response.error_code()) << tc.backend_code;
    const char* description = GetAuthErrorMessage(tc.expected_error);
    ASSERT_NE(description, nullptr) << tc.backend_code;
    EXPECT_STRNE("", description) << tc.backend_code;
  }
}

TEST(SignInWithGameCenterTest, CredentialValidationMatrix) {
  // Valid assertion.
  {
    GameCenterAuthCredential cred(MakeValidAssertion());
    EXPECT_EQ(GameCenterAuthProvider::kProviderId, cred.GetProvider());
    EXPECT_TRUE(cred.IsValid());
  }
  // Missing team_player_id.
  {
    GameCenterAssertion assertion = MakeValidAssertion();
    assertion.team_player_id.clear();
    EXPECT_FALSE(GameCenterAuthCredential(assertion).IsValid());
  }
  // Missing game_player_id.
  {
    GameCenterAssertion assertion = MakeValidAssertion();
    assertion.game_player_id.clear();
    EXPECT_FALSE(GameCenterAuthCredential(assertion).IsValid());
  }
  // Missing public_key_url.
  {
    GameCenterAssertion assertion = MakeValidAssertion();
    assertion.public_key_url.clear();
    EXPECT_FALSE(GameCenterAuthCredential(assertion).IsValid());
  }
  // Missing signature.
  {
    GameCenterAssertion assertion = MakeValidAssertion();
    assertion.signature.clear();
    EXPECT_FALSE(GameCenterAuthCredential(assertion).IsValid());
  }
  // Missing salt.
  {
    GameCenterAssertion assertion = MakeValidAssertion();
    assertion.salt.clear();
    EXPECT_FALSE(GameCenterAuthCredential(assertion).IsValid());
  }
  // Zero timestamp.
  {
    GameCenterAssertion assertion = MakeValidAssertion();
    assertion.timestamp = 0;
    EXPECT_FALSE(GameCenterAuthCredential(assertion).IsValid());
  }
  // Timestamp exceeding INT64_MAX.
  {
    GameCenterAssertion assertion = MakeValidAssertion();
    assertion.timestamp =
        static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1ULL;
    EXPECT_FALSE(GameCenterAuthCredential(assertion).IsValid());
  }
  // Timestamp equal to INT64_MAX is valid.
  {
    GameCenterAssertion assertion = MakeValidAssertion();
    assertion.timestamp =
        static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    EXPECT_TRUE(GameCenterAuthCredential(assertion).IsValid());
  }
  // Optional fields (display_name, bundle_id) may be empty.
  {
    GameCenterAssertion assertion = MakeValidAssertion();
    assertion.display_name.clear();
    assertion.bundle_id.clear();
    EXPECT_TRUE(GameCenterAuthCredential(assertion).IsValid());
  }
}

TEST(SignInWithGameCenterTest, Base64UrlSafeUnpaddedEncoding) {
  // Bytes 0xFB, 0xFF, 0xFE, 0xFF produce '+' and '/' in standard Base64 and
  // require padding ('==') in padded Base64; Base64EncodeUrlSafe must emit
  // '-' and '_' with no '=' padding.
  const std::string raw("\xfb\xff\xfe\xff", 4);
  std::string encoded;
  ASSERT_TRUE(firebase::internal::Base64EncodeUrlSafe(raw, &encoded));
  EXPECT_EQ("-__-_w", encoded);
  EXPECT_EQ(std::string::npos, encoded.find('+'));
  EXPECT_EQ(std::string::npos, encoded.find('/'));
  EXPECT_EQ(std::string::npos, encoded.find('='));
}

#if !FIREBASE_PLATFORM_OSX
TEST(SignInWithGameCenterTest, NonMacOsStubsReturnUnimplementedWithoutAssert) {
  EXPECT_FALSE(GameCenterAuthProvider::IsPlayerAuthenticated());

  const Future<Credential> future = GameCenterAuthProvider::GetCredential();
  EXPECT_EQ(kFutureStatusComplete, future.status());
  EXPECT_EQ(kAuthErrorUnimplemented, future.error());
  ASSERT_NE(future.error_message(), nullptr);
  EXPECT_STRNE("", future.error_message());

  const Future<Credential> last_result =
      GameCenterAuthProvider::GetCredentialLastResult();
  EXPECT_EQ(kFutureStatusComplete, last_result.status());
  EXPECT_EQ(kAuthErrorUnimplemented, last_result.error());
}
#endif  // !FIREBASE_PLATFORM_OSX

}  // namespace
}  // namespace auth
}  // namespace firebase
