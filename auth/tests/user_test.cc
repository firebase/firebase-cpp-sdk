/*
 * Copyright 2017 Google LLC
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

#if defined(FIREBASE_ANDROID_FOR_DESKTOP)
#define __ANDROID__
#include <jni.h>

#include "testing/run_all_tests.h"
#endif  // defined(FIREBASE_ANDROID_FOR_DESKTOP)

#include "app/src/base64.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/time.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "auth/src/include/firebase/auth.h"
#include "auth/src/include/firebase/auth/user.h"

#if defined(FIREBASE_ANDROID_FOR_DESKTOP)
#undef __ANDROID__
#endif  // defined(FIREBASE_ANDROID_FOR_DESKTOP)

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "testing/config.h"
#include "testing/ticker.h"

#if defined(FIREBASE_WAIT_ASYNC_IN_TEST)
#include "app/rest/transport_builder.h"
#include "app/rest/transport_mock.h"
#endif  // defined(FIREBASE_WAIT_ASYNC_IN_TEST)

namespace firebase {
namespace auth {

namespace {

// Wait for the Future completed when necessary. We do not do so for Android nor
// iOS since their test is based on Ticker-based fake. We do not do so for
// desktop stub since its Future completes immediately.
template <typename T>
inline void MaybeWaitForFuture(const Future<T>& future) {
// Desktop developer sdk has a small delay due to async calls.
#if defined(FIREBASE_WAIT_ASYNC_IN_TEST)
  // Once REST implementation is in, we should be able to check this. Almost
  // always the return of last-result is ahead of the future completion. But
  // right now, the return of last-result actually happens after future is
  // completed.
  // EXPECT_EQ(firebase::kFutureStatusPending, future.status());
  while (firebase::kFutureStatusPending == future.status()) {
  }
#endif  // defined(FIREBASE_WAIT_ASYNC_IN_TEST)
}

const char* const SET_ACCOUNT_INFO_SUCCESSFUL_RESPONSE =
    "    {"
    "      fake: 'https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
    "setAccountInfo?key=not_a_real_api_key',"
    "      httpresponse: {"
    "        header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
    "        body: ['{"
    "          \"email\": \"new@email.com\""
    "        }']"
    "      }"
    "    }";

const char* const VERIFY_PASSWORD_SUCCESSFUL_RESPONSE =
    "    {"
    "      fake: 'https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
    "verifyPassword?key=not_a_real_api_key',"
    "      httpresponse: {"
    "        header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
    "        body: ['{"
    "          \"localId\": \"localid123\","
    "          \"email\": \"testsignin@example.com\","
    "          \"idToken\": \"idtoken123\","
    "          \"registered\": true,"
    "          \"refreshToken\": \"refreshtoken123\","
    "          \"expiresIn\": \"3600\""
    "        }']"
    "      }"
    "    }";

const char* const GET_ACCOUNT_INFO_SUCCESSFUL_RESPONSE =
    "    {"
    "      fake: 'https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
    "getAccountInfo?key=not_a_real_api_key',"
    "      httpresponse: {"
    "        header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
    "        body: ['{"
    "          users: [{"
    "            \"localId\": \"localid123\","
    "            \"email\": \"testsignin@example.com\","
    "            \"emailVerified\": false,"
    "            \"passwordHash\": \"abcdefg\","
    "            \"passwordUpdatedAt\": 31415926,"
    "            \"validSince\": \"123\","
    "            \"lastLoginAt\": \"123\","
    "            \"createdAt\": \"123\","
    "           \"providerUserInfo\": ["
    "             {"
    "               \"providerId\": \"provider\","
    "             }"
    "           ]"
    "          }]"
    "        }']"
    "      }"
    "    }";

}  // anonymous namespace

class UserTest : public ::testing::Test {
 protected:
  void SetUp() override {
#if defined(FIREBASE_WAIT_ASYNC_IN_TEST)
    rest::SetTransportBuilder([]() -> flatbuffers::unique_ptr<rest::Transport> {
      return flatbuffers::unique_ptr<rest::Transport>(
          new rest::TransportMock());
    });
#endif  // defined(FIREBASE_WAIT_ASYNC_IN_TEST)

    firebase::testing::cppsdk::TickerReset();
    firebase::testing::cppsdk::ConfigSet(
        "{"
        "  config:["
        "    {fake:'FirebaseAuth.signInAnonymously',"
        "     futuregeneric:{ticker:0}},"
        "    {fake:'FIRAuth.signInAnonymouslyWithCompletion:',"
        "     futuregeneric:{ticker:0}},"
        "    {fake:'https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
        "signupNewUser?key=not_a_real_api_key',"
        "     httpresponse: {"
        "       header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
        "       body: ['{"
        " \"kind\": \"identitytoolkit#SignupNewUserResponse\","
        " \"idToken\": \"idtoken123\","
        " \"refreshToken\": \"refreshtoken123\","
        " \"expiresIn\": \"3600\","
        " \"localId\": \"localid123\""
        "}',]"
        "     }"
        "    },"
        "    {fake:'https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
        "getAccountInfo?key=not_a_real_api_key',"
        "     httpresponse: {"
        "       header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
        "       body: ['{"
        "         \"users\": [{"
        "           \"localId\": \"localid123\""
        "         }]}',"
        "       ]"
        "     }"
        "    }"
        "  ]"
        "}");
    firebase_app_ = testing::CreateApp();
    firebase_auth_ = Auth::GetAuth(firebase_app_);
    Future<AuthResult> result = firebase_auth_->SignInAnonymously();
    MaybeWaitForFuture(result);
    EXPECT_TRUE(firebase_auth_->current_user().is_valid());
    firebase_user_ = firebase_auth_->current_user();
  }

  void TearDown() override {
    firebase_auth_->SignOut();

    // Wait for the app to finish any remaining tasks in queue,
    // specifically delete app data from persistent cache after SignOut.
    // This is to avoid race conditions where the next test's SignIn
    // doesn't cause a change in auth state or id tokens because persistent
    // cache has valid user logged in, preventing listeners from firing.
    firebase::internal::Sleep(200);

    // We do not own firebase_user_ object. So just assign it to nullptr here.
    delete firebase_auth_;
    firebase_auth_ = nullptr;
    delete firebase_app_;
    firebase_app_ = nullptr;
    // cppsdk needs to be the last thing torn down, because the mocks are still
    // needed for parts of the firebase destructors.
    firebase::testing::cppsdk::ConfigReset();
  }

  // A helper function to verify future result naively: (1) it completed after
  // one ticker and (2) the result has no error. Since most of the function in
  // user delegate the actual logic into the native SDK, this verification is
  // enough for most of the test case unless we implement some logic into the
  // fake, which is not necessary for unit test.
  template <typename T>
  static void Verify(const Future<T> result) {
// Fake Android & iOS implemented the delay. Desktop stub completed immediately.
#if defined(FIREBASE_ANDROID_FOR_DESKTOP) || FIREBASE_PLATFORM_IOS || \
    FIREBASE_PLATFORM_TVOS
    EXPECT_EQ(firebase::kFutureStatusPending, result.status());
    firebase::testing::cppsdk::TickerElapse();
#endif  // defined(FIREBASE_ANDROID_FOR_DESKTOP) || FIREBASE_PLATFORM_IOS ||
        // FIREBASE_PLATFORM_TVOS
    MaybeWaitForFuture(result);
    EXPECT_EQ(firebase::kFutureStatusComplete, result.status());
    EXPECT_EQ(0, result.error());
  }

  App* firebase_app_ = nullptr;
  Auth* firebase_auth_ = nullptr;
  User firebase_user_;
};

TEST_F(UserTest, TestGetToken) {
  // Test get sign-in token.
  firebase::testing::cppsdk::ConfigSet(
      "{"
      "  config:["
      "    {fake:'FirebaseUser.getIdToken', futuregeneric:{ticker:1}},"
      "    {fake:'FIRUser.getIDTokenForcingRefresh:completion:',"
      "     futuregeneric:{ticker:1}},"
      "    {"
      "      fake: '"
      "https://securetoken.googleapis.com/v1/token?key=not_a_real_api_key',"
      "      httpresponse: {"
      "        header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
      "        body: ['{"
      "          \"access_token\": \"fake_access_token\","
      "          \"expires_in\": \"3600\","
      "          \"token_type\": \"Bearer\","
      "          \"refresh_token\": \"fake_refresh_token\","
      "          \"id_token\": \"fake_id_token\","
      "          \"user_id\": \"fake_user_id\","
      "          \"project_id\": \"fake_project_id\""
      "        }']"
      "      }"
      "    }"
      "  ]"
      "}");
  Future<std::string> token =
      firebase_user_.GetToken(false /* force_refresh, doesn't matter here */);

  Verify(token);
  EXPECT_FALSE(token.result()->empty());
}

TEST_F(UserTest, TestGetIdTokenResult) {
  // On desktop the result is produced by decoding the ID token as a JWT, so
  // the mocked securetoken endpoint must return a well-formed one.
  std::string header_b64;
  std::string payload_b64;
  internal::Base64EncodeUrlSafe("{\"alg\":\"RS256\",\"typ\":\"JWT\"}",
                                &header_b64);
  internal::Base64EncodeUrlSafe(
      "{\"auth_time\":1600000000,\"iat\":1600000010,\"exp\":1600003610,"
      "\"sub\":\"localid123\"}",
      &payload_b64);
  const std::string jwt_token = header_b64 + "." + payload_b64 + ".fakesig";

  const std::string config =
      "{"
      "  config:["
      "    {fake:'FirebaseUser.getIdToken', futuregeneric:{ticker:1}},"
      "    {fake:'FIRUser.getIDTokenResultForcingRefresh:completion:',"
      "     futuregeneric:{ticker:1}},"
      "    {"
      "      fake: '"
      "https://securetoken.googleapis.com/v1/token?key=not_a_real_api_key',"
      "      httpresponse: {"
      "        header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
      "        body: ['{"
      "          \\\"access_token\\\": \\\"fake_access_token\\\","
      "          \\\"expires_in\\\": \\\"3600\\\","
      "          \\\"token_type\\\": \\\"Bearer\\\","
      "          \\\"refresh_token\\\": \\\"fake_refresh_token\\\","
      "          \\\"id_token\\\": \\\"" +
      jwt_token +
      "\\\","
      "          \\\"user_id\\\": \\\"localid123\\\","
      "          \\\"project_id\\\": \\\"fake_project_id\\\""
      "        }']"
      "      }"
      "    }"
      "  ]"
      "}";
  firebase::testing::cppsdk::ConfigSet(config.c_str());
  Future<IdTokenResult> token_result =
      firebase_user_.GetIdTokenResult(true /* force_refresh */);

  Verify(token_result);
  ASSERT_NE(nullptr, token_result.result());
  EXPECT_FALSE(token_result.result()->token.empty());

  Future<IdTokenResult> last_result =
      firebase_user_.GetIdTokenResultLastResult();
  EXPECT_EQ(firebase::kFutureStatusComplete, last_result.status());
  EXPECT_EQ(0, last_result.error());
  ASSERT_NE(nullptr, last_result.result());
  EXPECT_EQ(*token_result.result(), *last_result.result());

  User invalid_user;
  Future<IdTokenResult> invalid_future = invalid_user.GetIdTokenResult(false);
  EXPECT_EQ(firebase::kFutureStatusInvalid, invalid_future.status());
}

#if !defined(FIREBASE_ANDROID_FOR_DESKTOP) && !FIREBASE_PLATFORM_IOS && \
    !FIREBASE_PLATFORM_TVOS
TEST_F(UserTest, TestGetIdTokenResultFailsOnMalformedToken) {
  // The cached token from the fixture ("idtoken123") is not a JWT, so the
  // desktop implementation must report an error instead of silently returning
  // an empty result.
  Future<IdTokenResult> future = firebase_user_.GetIdTokenResult(false);
  MaybeWaitForFuture(future);
  EXPECT_EQ(firebase::kFutureStatusComplete, future.status());
  EXPECT_EQ(kAuthErrorFailure, future.error());
  EXPECT_STRNE("", future.error_message());
}
#endif  // !defined(FIREBASE_ANDROID_FOR_DESKTOP) && !FIREBASE_PLATFORM_IOS &&
        // !FIREBASE_PLATFORM_TVOS

#if !defined(FIREBASE_ANDROID_FOR_DESKTOP) && !FIREBASE_PLATFORM_IOS && \
    !FIREBASE_PLATFORM_TVOS
TEST_F(UserTest, TestGetIdTokenResultDecodesJwtClaimsAndTimestamps) {
  std::string header_b64;
  std::string payload_b64;
  internal::Base64EncodeUrlSafe("{\"alg\":\"RS256\",\"typ\":\"JWT\"}",
                                &header_b64);
  internal::Base64EncodeUrlSafe(
      "{"
      "\"auth_time\":1600000000,"
      "\"iat\":1600000010,"
      "\"exp\":1600003610,"
      "\"sub\":\"localid123\","
      "\"admin\":true,"
      "\"tier\":5,"
      "\"role\":\"moderator\","
      "\"firebase\":{"
      "  \"sign_in_provider\":\"custom\","
      "  \"sign_in_second_factor\":\"totp\""
      "}"
      "}",
      &payload_b64);
  const std::string jwt_token = header_b64 + "." + payload_b64 + ".fakesig";

  const std::string config =
      "{"
      "  config:["
      "    {"
      "      fake: '"
      "https://securetoken.googleapis.com/v1/token?key=not_a_real_api_key',"
      "      httpresponse: {"
      "        header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
      "        body: ['{"
      "          \"access_token\": \"fake_access_token\","
      "          \"expires_in\": \"3600\","
      "          \"token_type\": \"Bearer\","
      "          \"refresh_token\": \"fake_refresh_token\","
      "          \"id_token\": \"" +
      jwt_token +
      "\","
      "          \"user_id\": \"localid123\","
      "          \"project_id\": \"fake_project_id\""
      "        }']"
      "      }"
      "    }"
      "  ]"
      "}";
  firebase::testing::cppsdk::ConfigSet(config.c_str());

  // Force refresh to fetch the JWT from the mocked securetoken endpoint.
  Future<IdTokenResult> future = firebase_user_.GetIdTokenResult(true);
  Verify(future);
  ASSERT_NE(nullptr, future.result());
  const IdTokenResult& result = *future.result();
  EXPECT_EQ(jwt_token, result.token);
  EXPECT_EQ(1600000000ULL, result.auth_timestamp);
  EXPECT_EQ(1600000010ULL, result.issued_at_timestamp);
  EXPECT_EQ(1600003610ULL, result.expiration_timestamp);
  EXPECT_EQ("custom", result.sign_in_provider);
  EXPECT_EQ("totp", result.sign_in_second_factor);

  auto admin_it = result.claims.find(Variant("admin"));
  ASSERT_NE(result.claims.end(), admin_it);
  EXPECT_TRUE(admin_it->second.is_bool());
  EXPECT_TRUE(admin_it->second.bool_value());

  auto tier_it = result.claims.find(Variant("tier"));
  ASSERT_NE(result.claims.end(), tier_it);
  EXPECT_TRUE(tier_it->second.is_int64());
  EXPECT_EQ(5, tier_it->second.int64_value());

  auto role_it = result.claims.find(Variant("role"));
  ASSERT_NE(result.claims.end(), role_it);
  EXPECT_TRUE(role_it->second.is_string());
  EXPECT_STREQ("moderator", role_it->second.string_value());

  // Subsequent non-forced call returns the cached fresh JWT result.
  Future<IdTokenResult> cached_future = firebase_user_.GetIdTokenResult(false);
  Verify(cached_future);
  ASSERT_NE(nullptr, cached_future.result());
  EXPECT_EQ(result, *cached_future.result());
}
#endif  // !defined(FIREBASE_ANDROID_FOR_DESKTOP) && !FIREBASE_PLATFORM_IOS &&
        // !FIREBASE_PLATFORM_TVOS

TEST_F(UserTest, TestGetProviderData) {
  // Test get provider data. Right now, most of the sign-in does not have extra
  // data coming from providers.
  const std::vector<UserInfoInterface>& provider =
      firebase_user_.provider_data();
  EXPECT_TRUE(provider.empty());
}

TEST_F(UserTest, TestUpdatePassword) {
  const std::string config =
      std::string(
          "{"
          "  config:["
          "    {fake:'FirebaseUser.updatePassword', futuregeneric:{ticker:1}},"
          "    {fake:'FIRUser.updatePassword:completion:',"
          "     futuregeneric:{ticker:1}},") +
      SET_ACCOUNT_INFO_SUCCESSFUL_RESPONSE +
      "  ]"
      "}";
  firebase::testing::cppsdk::ConfigSet(config.c_str());

  Future<void> result = firebase_user_.UpdatePassword("1234567");
  Verify(result);
}

TEST_F(UserTest, TestUpdateUserProfile) {
  const std::string config =
      std::string(
          "{"
          "  config:["
          "    {fake:'FirebaseUser.updateProfile', futuregeneric:{ticker:1}},"
          "    {fake:'FIRUserProfileChangeRequest."
          "commitChangesWithCompletion:',"
          "     futuregeneric:{ticker:1}},") +
      SET_ACCOUNT_INFO_SUCCESSFUL_RESPONSE +
      "  ]"
      "}";
  firebase::testing::cppsdk::ConfigSet(config.c_str());

  User::UserProfile profile;
  Future<void> result = firebase_user_.UpdateUserProfile(profile);
  Verify(result);
}

TEST_F(UserTest, TestReauthenticate) {
  // Test reauthenticate.
  const std::string config =
      std::string(
          "{"
          "  config:["
          "    {fake:'FirebaseUser.reauthenticate', futuregeneric:{ticker:1}},"
          "    {fake:'FIRUser.reauthenticateWithCredential:completion:',"
          "     futuregeneric:{ticker:1}},") +
      VERIFY_PASSWORD_SUCCESSFUL_RESPONSE + "," +
      GET_ACCOUNT_INFO_SUCCESSFUL_RESPONSE +
      "  ]"
      "}";
  firebase::testing::cppsdk::ConfigSet(config.c_str());

  Credential credential = EmailAuthProvider::GetCredential("i@email.com", "pw");
  Future<AuthResult> result =
      firebase_auth_->SignInAndRetrieveDataWithCredential(credential);
  Verify(result);

  Future<void> reauthenticate_result =
      firebase_user_.Reauthenticate(credential);
  Verify(reauthenticate_result);
}

#if !defined(__APPLE__) && !defined(FIREBASE_WAIT_ASYNC_IN_TEST)
TEST_F(UserTest, TestReauthenticateAndRetrieveData) {
  // Test reauthenticate and retrieve data.
  const std::string config =
      std::string(
          "{"
          "  config:["
          "    {fake:'FirebaseUser.reauthenticateAndRetrieveData',"
          "     futuregeneric:{ticker:1}},"
          "    {fake:'FIRUser.reauthenticateAndRetrieveDataWithCredential:"
          "completion:',"
          "     futuregeneric:{ticker:1}},") +
      VERIFY_PASSWORD_SUCCESSFUL_RESPONSE + "," +
      GET_ACCOUNT_INFO_SUCCESSFUL_RESPONSE +
      "  ]"
      "}";
  firebase::testing::cppsdk::ConfigSet(config.c_str());

  Future<AuthResult> result = firebase_user_.ReauthenticateAndRetrieveData(
      EmailAuthProvider::GetCredential("i@email.com", "pw"));
  Verify(result);
}
#endif  // !defined(__APPLE__) && !defined(FIREBASE_WAIT_ASYNC_IN_TEST)

TEST_F(UserTest, TestSendEmailVerification) {
  // Test send email verification.
  firebase::testing::cppsdk::ConfigSet(
      "{"
      "  config:["
      "    {fake:'FirebaseUser.sendEmailVerification',"
      "     futuregeneric:{ticker:1}},"
      "    {fake:'FIRUser.sendEmailVerificationWithCompletion:',"
      "     futuregeneric:{ticker:1}},"
      "    {"
      "      fake: 'https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
      "getOobConfirmationCode?key=not_a_real_api_key',"
      "      httpresponse: {"
      "        header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
      "        body: ['{"
      "          \"kind\": \"identitytoolkit#GetOobConfirmationCodeResponse\","
      "          \"email\": \"fake_email@fake_domain.com\""
      "        }']"
      "      }"
      "    }"
      "  ]"
      "}");
  Future<void> result = firebase_user_.SendEmailVerification();
  Verify(result);
}

TEST_F(UserTest, TestSendEmailVerificationBeforeUpdatingEmail) {
  // Test send email verification before updating.
  firebase::testing::cppsdk::ConfigSet(
      "{"
      "  config:["
      "    {fake:'FirebaseUser.sendEmailVerification',"
      "     futuregeneric:{ticker:1}},"
      "    {fake:'FIRUser.sendEmailVerificationWithCompletion:',"
      "     futuregeneric:{ticker:1}},"
      "    {"
      "      fake: 'https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
      "getOobConfirmationCode?key=not_a_real_api_key',"
      "      httpresponse: {"
      "        header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
      "        body: ['{"
      "          \"kind\": \"identitytoolkit#GetOobConfirmationCodeResponse\","
      "          \"email\": \"fake_email@fake_domain.com\""
      "        }']"
      "      }"
      "    }"
      "  ]"
      "}");
  Future<void> result =
      firebase_user_.SendEmailVerificationBeforeUpdatingEmail("new@email.com");
  Verify(result);
}

TEST_F(UserTest, TestLinkWithCredential) {
  // Under the hood, since this is linking an email/password,
  // it is expecting a signUp call, followed by a getAccountInfo.
  firebase::testing::cppsdk::ConfigSet(
      "{"
      "  config:["
      "    {fake:'FirebaseUser.linkWithCredential', "
      "futuregeneric:{ticker:1}},"
      "    {fake:'FIRUser.linkWithCredential:completion:',"
      "     futuregeneric:{ticker:1}},"
      "    "
      "{fake:'https://identitytoolkit.googleapis.com/v1/"
      "accounts:signUp?key=not_a_real_api_key',"
      "     httpresponse: {"
      "       header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
      "       body: ['{"
      " \"kind\": \"identitytoolkit#SignupNewUserResponse\","
      " \"idToken\": \"idtoken123\","
      " \"refreshToken\": \"refreshtoken123\","
      " \"expiresIn\": \"3600\","
      " \"localId\": \"localid123\""
      "}',]"
      "     }"
      "    },"
      "    {fake:'https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
      "getAccountInfo?key=not_a_real_api_key',"
      "     httpresponse: {"
      "       header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
      "       body: ['{"
      "         \"users\": [{"
      "           \"localId\": \"localid123\""
      "         }]}',"
      "       ]"
      "     }"
      "    }"
      "  ]"
      "}");

  Future<AuthResult> result = firebase_user_.LinkWithCredential(
      EmailAuthProvider::GetCredential("i@email.com", "pw"));
  Verify(result);
}

TEST_F(UserTest, TestUnlink) {
  const std::string config =
      std::string(
          "{"
          "  config:["
          "    {fake:'FirebaseUser.unlink', futuregeneric:{ticker:1}},"
          "    {fake:'FIRUser.unlinkFromProvider:completion:',"
          "     futuregeneric:{ticker:1}},") +
      GET_ACCOUNT_INFO_SUCCESSFUL_RESPONSE + "," +
      SET_ACCOUNT_INFO_SUCCESSFUL_RESPONSE +
      "  ]"
      "}";
  firebase::testing::cppsdk::ConfigSet(config.c_str());

  // Mobile wrappers and desktop have different implementations: desktop checks
  // for valid provider before doing the RPC call, while wrappers leave that to
  // platform implementation, which is faked out in the test. To minimize the
  // divergence, for desktop only, first prepare server GetAccountInfo response
  // which contains a provider, and then Reload, to make sure that the given
  // provider ID is valid. For mobile wrappers, this will be a no-op. Use
  // MaybeWaitForFuture because to Reload will return immediately for mobile
  // wrappers, and Verify expects at least a single "tick".
  MaybeWaitForFuture(firebase_user_.Reload());
  Future<AuthResult> result = firebase_user_.Unlink("provider");
  Verify(result);
  // For desktop, the provider must have been removed. For mobile wrappers, the
  // whole flow must have been a no-op, and the provider list was empty to begin
  // with.
  EXPECT_TRUE(firebase_user_.provider_data().empty());
}

TEST_F(UserTest, TestReload) {
  // Test reload.
  const std::string config =
      std::string(
          "{"
          "  config:["
          "    {fake:'FirebaseUser.reload', futuregeneric:{ticker:1}},"
          "    {fake:'FIRUser.reloadWithCompletion:', "
          "futuregeneric:{ticker:1}},") +
      GET_ACCOUNT_INFO_SUCCESSFUL_RESPONSE +
      "  ]"
      "}";
  firebase::testing::cppsdk::ConfigSet(config.c_str());

  Future<void> result = firebase_user_.Reload();
  Verify(result);
}

TEST_F(UserTest, TestDelete) {
  // Test delete.
  firebase::testing::cppsdk::ConfigSet(
      "{"
      "  config:["
      "    {fake:'FirebaseUser.delete', futuregeneric:{ticker:1}},"
      "    {fake:'FIRUser.deleteWithCompletion:', futuregeneric:{ticker:1}},"
      "    {"
      "      fake: 'https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
      "deleteAccount?key=not_a_real_api_key',"
      "      httpresponse: {"
      "        header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
      "        body: ['{"
      "          \"kind\": \"identitytoolkit#DeleteAccountResponse\""
      "        }']"
      "      }"
      "    }"
      "  ]"
      "}");
  Future<void> result = firebase_user_.Delete();
  Verify(result);
}

TEST_F(UserTest, TestIsEmailVerified) {
  // Test is email verified. Right now both stub and fake will return false
  // unanimously.
  EXPECT_FALSE(firebase_user_.is_email_verified());
}

TEST_F(UserTest, TestIsAnonymous) {
  // Test is anonymous.
  EXPECT_TRUE(firebase_user_.is_anonymous());
}

TEST_F(UserTest, TestGetter) {
// Test getter functions. The fake value are different between stub and fake.
#if defined(FIREBASE_ANDROID_FOR_DESKTOP) || FIREBASE_PLATFORM_IOS || \
    FIREBASE_PLATFORM_TVOS
  EXPECT_EQ("fake email", firebase_user_.email());
  EXPECT_EQ("fake display name", firebase_user_.display_name());
  EXPECT_EQ("fake provider id", firebase_user_.provider_id());
#else   // defined(FIREBASE_ANDROID_FOR_DESKTOP) || FIREBASE_PLATFORM_IOS ||
        // FIREBASE_PLATFORM_TVOS
  EXPECT_TRUE(firebase_user_.email().empty());
  EXPECT_TRUE(firebase_user_.display_name().empty());
  EXPECT_EQ("Firebase", firebase_user_.provider_id());
#endif  // defined(FIREBASE_ANDROID_FOR_DESKTOP) || FIREBASE_PLATFORM_IOS ||
        // FIREBASE_PLATFORM_TVOS

  EXPECT_FALSE(firebase_user_.uid().empty());
  EXPECT_TRUE(firebase_user_.photo_url().empty());
}

TEST_F(UserTest, TestTenantId) {
  User invalid_user;
  EXPECT_EQ("", invalid_user.tenant_id());
  EXPECT_EQ("", firebase_user_.tenant_id());

  // Sign in under a non-empty tenant and verify User::tenant_id() returns it
  // across Android, iOS, and Desktop.
  firebase::testing::cppsdk::ConfigSet(
      "{"
      "  config:["
      "    {fake:'FirebaseAuth.signInAnonymously',"
      "     futuregeneric:{ticker:1}},"
      "    {fake:'FIRAuth.signInAnonymouslyWithCompletion:',"
      "     futuregeneric:{ticker:1}},"
      "    {fake:'https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
      "signupNewUser?key=not_a_real_api_key',"
      "     httpresponse: {"
      "       header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
      "       body: ['{"
      " \"kind\": \"identitytoolkit#SignupNewUserResponse\","
      " \"idToken\": \"idtoken_tenant\","
      " \"refreshToken\": \"refreshtoken_tenant\","
      " \"expiresIn\": \"3600\","
      " \"localId\": \"tenant_uid\""
      "}',]"
      "     }"
      "    },"
      "    {fake:'https://www.googleapis.com/identitytoolkit/v3/relyingparty/"
      "getAccountInfo?key=not_a_real_api_key',"
      "     httpresponse: {"
      "       header: ['HTTP/1.1 200 Ok','Server:mock server 101'],"
      "       body: ['{"
      "         \"users\": [{"
      "           \"localId\": \"tenant_uid\","
      "           \"tenantId\": \"tenant-a\""
      "         }]}',"
      "       ]"
      "     }"
      "    }"
      "  ]"
      "}");

  firebase_auth_->SignOut();
  firebase_auth_->set_tenant_id("tenant-a");
  EXPECT_EQ("tenant-a", firebase_auth_->tenant_id());

  Future<AuthResult> result = firebase_auth_->SignInAnonymously();
  Verify(result);
  ASSERT_NE(nullptr, result.result());
  EXPECT_TRUE(result.result()->user.is_valid());
  EXPECT_EQ("tenant-a", result.result()->user.tenant_id());
  EXPECT_EQ("tenant-a", firebase_auth_->current_user().tenant_id());

  // Mutating Auth::tenant_id() after sign-in must not alter the signed-in
  // user's tenant ID.
  firebase_auth_->set_tenant_id("tenant-b");
  EXPECT_EQ("tenant-b", firebase_auth_->tenant_id());
  EXPECT_EQ("tenant-a", result.result()->user.tenant_id());
  EXPECT_EQ("tenant-a", firebase_auth_->current_user().tenant_id());

  // Signing out clears current_user() while preserving Auth::tenant_id().
  firebase_auth_->SignOut();
  EXPECT_FALSE(firebase_auth_->current_user().is_valid());
  EXPECT_EQ("", firebase_auth_->current_user().tenant_id());
  EXPECT_EQ("tenant-b", firebase_auth_->tenant_id());
}

TEST_F(UserTest, TestComparisonOperator) {
  {
    // Two invalid users
    User user_invalid1;
    User user_invalid2;
    EXPECT_EQ(user_invalid1, user_invalid2);
  }

  {
    // A invalid user
    User user_invalid;
    EXPECT_NE(firebase_user_, user_invalid);
  }

  {
    // Copied valid user
    User user_copy(firebase_user_);
    EXPECT_EQ(firebase_user_, user_copy);
  }

  {
    // Copied invalid user
    User user_invalid;
    User user_invalid_copy(user_invalid);
    EXPECT_EQ(user_invalid, user_invalid_copy);
  }

  {
    // Two copied of current_user()
    User user1 = firebase_auth_->current_user();
    User user2 = firebase_auth_->current_user();
    EXPECT_EQ(user1, user2);
  }
}

}  // namespace auth
}  // namespace firebase
