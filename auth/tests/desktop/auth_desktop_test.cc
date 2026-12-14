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

#include "auth/src/desktop/auth_desktop.h"

#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstddef>
#include <ctime>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/rest/transport_builder.h"
#include "app/rest/transport_curl.h"
#include "app/rest/transport_mock.h"
#include "app/src/function_registry.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/secure/user_secure_internal.h"
#include "app/src/secure/user_secure_manager.h"
#include "app/src/semaphore.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "auth/src/desktop/rpcs/auth_response.h"
#include "auth/src/desktop/rpcs/error_codes.h"
#include "auth/src/desktop/sign_in_flow.h"
#include "auth/src/desktop/user_desktop.h"
#include "auth/src/include/firebase/auth.h"
#include "auth/src/include/firebase/auth/types.h"
#include "auth/src/include/firebase/auth/user.h"
#include "auth/tests/desktop/fakes.h"
#include "auth/tests/desktop/test_utils.h"
#include "flatbuffers/stl_emulation.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "testing/config.h"
#include "testing/ticker.h"

namespace firebase {
namespace auth {

using test::CreateErrorHttpResponse;
using test::FakeSetT;
using test::FakeSuccessfulResponse;
using test::GetFakeOAuthProviderData;
using test::GetUrlForApi;
using test::InitializeConfigWithAFake;
using test::InitializeConfigWithFakes;
using test::OAuthProviderTestHandler;
using test::SleepUponDestruction;
using test::VerifyAuthResult;
using test::WaitForFuture;
using ::testing::IsEmpty;

namespace {

const char* const API_KEY = "MY-FAKE-API-KEY";
// Constant, describing how many times we would like to sleep 1ms to wait
// for loading persistence cache.
const int kWaitForLoadMaxTryout = 500;

void VerifyProviderData(const User& user) {
  const std::vector<UserInfoInterface>& provider_data = user.provider_data();
  EXPECT_EQ(1, provider_data.size());
  if (provider_data.empty()) {
    return;  // Avoid crashing on vector out-of-bounds access below
  }
  EXPECT_EQ("fake_uid", provider_data[0].uid());
  EXPECT_EQ("fake_email@example.com", provider_data[0].email());
  EXPECT_EQ("fake_display_name", provider_data[0].display_name());
  EXPECT_EQ("fake_photo_url", provider_data[0].photo_url());
  EXPECT_EQ("fake_provider_id", provider_data[0].provider_id());
  EXPECT_EQ("123123", provider_data[0].phone_number());
}

void VerifyUser(const User& user) {
  EXPECT_EQ("localid123", user.uid());
  EXPECT_EQ("testsignin@example.com", user.email());
  EXPECT_EQ("", user.display_name());
  EXPECT_EQ("", user.photo_url());
  EXPECT_EQ("Firebase", user.provider_id());
  EXPECT_EQ("", user.phone_number());
  EXPECT_FALSE(user.is_email_verified());
  VerifyProviderData(user);
}

std::string GetFakeProviderInfo() {
  return "\"providerUserInfo\": ["
         "  {"
         "    \"federatedId\": \"fake_uid\","
         "    \"email\": \"fake_email@example.com\","
         "    \"displayName\": \"fake_display_name\","
         "    \"photoUrl\": \"fake_photo_url\","
         "    \"providerId\": \"fake_provider_id\","
         "    \"phoneNumber\": \"123123\""
         "  }"
         "]";
}

std::string CreateGetAccountInfoFake() {
  return FakeSuccessfulResponse(
      "GetAccountInfoResponse",
      std::string("\"users\":"
                  "  ["
                  "    {"
                  "       \"localId\": \"localid123\","
                  "       \"email\": \"testsignin@example.com\","
                  "       \"emailVerified\": false,"
                  "       \"passwordHash\": \"abcdefg\","
                  "       \"passwordUpdatedAt\": 31415926,"
                  "       \"validSince\": \"123\","
                  "       \"lastLoginAt\": \"123\","
                  "       \"createdAt\": \"123\",") +
          GetFakeProviderInfo() +
          "    }"
          " ]");
}

std::string CreateVerifyAssertionResponse() {
  return FakeSuccessfulResponse("VerifyAssertionResponse",
                                "\"isNewUser\": true,"
                                "\"localId\": \"localid123\","
                                "\"idToken\": \"idtoken123\","
                                "\"providerId\": \"google.com\","
                                "\"refreshToken\": \"refreshtoken123\","
                                "\"expiresIn\": \"3600\"");
}

std::string CreateVerifyAssertionResponseWithUserInfo(
    const std::string& provider_id, const std::string& raw_user_info) {
  const auto head = std::string(
                        "\"isNewUser\": true,"
                        "\"localId\": \"localid123\","
                        "\"idToken\": \"idtoken123\","
                        "\"providerId\": \"") +
                    provider_id + "\",";

  std::string user_info;
  if (!raw_user_info.empty()) {
    user_info = "\"rawUserInfo\": \"{" + raw_user_info + "}\",";
  }

  const auto tail =
      "\"refreshToken\": \"refreshtoken123\","
      "\"expiresIn\": \"3600\"";

  const auto body = head + user_info + tail;
  return FakeSuccessfulResponse("VerifyAssertionResponse", body);
}

void InitializeSignInWithProviderFakes(
    const std::string& get_account_info_response) {
  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = get_account_info_response;
  InitializeConfigWithFakes(fakes);
}

void InitializeSuccessfulSignInWithProviderFlow(
    FederatedOAuthProvider* provider, OAuthProviderTestHandler* handler,
    const std::string& get_account_info_response) {
  InitializeSignInWithProviderFakes(get_account_info_response);
  provider->SetProviderData(GetFakeOAuthProviderData());
  provider->SetAuthHandler(handler);
}

void InitializeSuccessfulSignInWithProviderFlow(
    FederatedOAuthProvider* provider, OAuthProviderTestHandler* handler) {
  InitializeSuccessfulSignInWithProviderFlow(provider, handler,
                                             CreateGetAccountInfoFake());
}

void InitializeSuccessfulVerifyAssertionFlow(
    const std::string& verify_assertion_response) {
  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "verifyAssertion")] = verify_assertion_response;
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = CreateGetAccountInfoFake();
  InitializeConfigWithFakes(fakes);
}

void InitializeSuccessfulVerifyAssertionFlow() {
  InitializeSuccessfulVerifyAssertionFlow(CreateVerifyAssertionResponse());
}

void SetupAuthDataForPersist(AuthData* auth_data) {
  UserData previous_user;
  UserData mock_user;

  mock_user.uid = "persist_id";
  mock_user.email = "test@persist.com";
  mock_user.display_name = "persist_name";
  mock_user.photo_url = "persist_photo";
  mock_user.provider_id = "persist_provider";
  mock_user.phone_number = "persist_phone";
  mock_user.is_anonymous = false;
  mock_user.is_email_verified = true;
  mock_user.id_token = "persist_token";
  mock_user.refresh_token = "persist_refresh_token";
  mock_user.access_token = "persist_access_token";
  mock_user.access_token_expiration_date = std::time(nullptr) + 3600;
  mock_user.has_email_password_credential = true;
  mock_user.last_sign_in_timestamp = 67890;
  mock_user.creation_timestamp = 98765;
  UserView::ResetUser(auth_data, mock_user, &previous_user);
}

bool WaitOnLoadPersistence(AuthData* auth_data) {
  bool load_finished = false;
  int load_wait_counter = 0;
  while (!load_finished) {
    if (load_wait_counter >= kWaitForLoadMaxTryout) {
      break;
    }
    load_wait_counter++;
    firebase::internal::Sleep(1);
    {
      MutexLock lock(auth_data->listeners_mutex);
      load_finished = !auth_data->persistent_cache_load_pending;
    }
  }
  return load_finished;
}

}  // namespace

class AuthDesktopTest : public ::testing::Test {
 public:
  static Auth* FindAuthForTest(App* app) { return Auth::FindAuth(app); }
  static AuthData* GetAuthDataForTest(Auth* auth) { return auth->auth_data_; }

 protected:
  void SetUp() override {
    rest::SetTransportBuilder([]() -> flatbuffers::unique_ptr<rest::Transport> {
      return flatbuffers::unique_ptr<rest::Transport>(
          new rest::TransportMock());
    });
    AppOptions options = testing::MockAppOptions();
    options.set_app_id("com.firebase.test");
    options.set_api_key(API_KEY);
    firebase_app_ = std::unique_ptr<App>(App::Create(options));
    firebase_auth_ = std::unique_ptr<Auth>(Auth::GetAuth(firebase_app_.get()));
    EXPECT_NE(nullptr, firebase_auth_);

    firebase_auth_->AddIdTokenListener(&id_token_listener);
    firebase_auth_->AddAuthStateListener(&auth_state_listener);

    WaitOnLoadPersistence(firebase_auth_->auth_data_);
  }

  void TearDown() override {
    // Reset listeners before signing out.
    id_token_listener.VerifyAndReset();
    auth_state_listener.VerifyAndReset();
    firebase_auth_->SignOut();

    // Wait for the app to finish any remaining tasks in queue,
    // specifically delete app data from persistent cache after SignOut.
    // This is to avoid race conditions where the next test's SignIn
    // doesn't cause a change in auth state or id tokens because persistent
    // cache has valid user logged in, preventing listeners from firing.
    {
      SleepUponDestruction sleep_for_listeners;
    }

    firebase_auth_.reset(nullptr);
    firebase_app_.reset(nullptr);
    // cppsdk needs to be the last thing torn down, because the mocks are still
    // needed for parts of the firebase destructors.
    firebase::testing::cppsdk::ConfigReset();
  }

  Future<AuthResult> ProcessSignInWithProviderFlow(
      FederatedOAuthProvider* provider, OAuthProviderTestHandler* handler,
      bool trigger_sign_in) {
    InitializeSignInWithProviderFakes(CreateGetAccountInfoFake());
    provider->SetProviderData(GetFakeOAuthProviderData());
    provider->SetAuthHandler(handler);
    Future<AuthResult> future = firebase_auth_->SignInWithProvider(provider);
    if (trigger_sign_in) {
      handler->TriggerSignInComplete();
    }
    return future;
  }

  AuthData* auth_data() { return firebase_auth_->auth_data_; }

  std::unique_ptr<App> firebase_app_;
  std::unique_ptr<Auth> firebase_auth_;

  test::IdTokenChangesCounter id_token_listener;
  test::AuthStateChangesCounter auth_state_listener;
};

// Auth exposes itself to other products through its App's function registry.
// Destroying Auth must remove every function it registered.
TEST_F(AuthDesktopTest, DestroyingAuthUnregistersRegistryFunctions) {
  const ::firebase::internal::FunctionId kAuthFunctions[] = {
      ::firebase::internal::FnAuthGetCurrentToken,
      ::firebase::internal::FnAuthStartTokenListener,
      ::firebase::internal::FnAuthStopTokenListener,
      ::firebase::internal::FnAuthGetTokenAsync,
      ::firebase::internal::FnAuthGetCurrentUserUid,
      ::firebase::internal::FnAuthAddAuthStateListener,
      ::firebase::internal::FnAuthRemoveAuthStateListener,
  };
  ::firebase::internal::FunctionRegistry* registry =
      firebase_app_->function_registry();
  for (::firebase::internal::FunctionId id : kAuthFunctions) {
    EXPECT_TRUE(registry->FunctionExists(id)) << id;
  }

  firebase_auth_.reset();
  for (::firebase::internal::FunctionId id : kAuthFunctions) {
    EXPECT_FALSE(registry->FunctionExists(id)) << id;
  }

  // TearDown() needs an Auth, and a new Auth must register the functions
  // again.
  firebase_auth_.reset(Auth::GetAuth(firebase_app_.get()));
  ASSERT_NE(nullptr, firebase_auth_);
  for (::firebase::internal::FunctionId id : kAuthFunctions) {
    EXPECT_TRUE(registry->FunctionExists(id)) << id;
  }
}

// Regression test for https://github.com/firebase/firebase-cpp-sdk/issues/1972:
// Auth::SignOut() notifies AuthStateListeners while holding listeners_mutex.
// A listener (such as Firestore's credentials provider) may acquire its own
// mutex in OnAuthStateChanged(), while another thread holding that same mutex
// calls Auth::current_user(). Once persistent cache loading has completed,
// Auth::current_user() must not acquire listeners_mutex or it will deadlock.
TEST_F(AuthDesktopTest, SignOutDoesNotDeadlockWithConcurrentCurrentUser) {
  ASSERT_FALSE(auth_data()->persistent_cache_load_pending.load(
      std::memory_order_acquire));
  SetupAuthDataForPersist(auth_data());
  ASSERT_TRUE(firebase_auth_->current_user().is_valid());

  struct DeadlockProbeListener : public AuthStateListener {
    std::mutex external_mutex;
    Semaphore listener_entered{0};
    std::atomic<bool> armed{false};
    std::atomic<int> notifications{0};

    void OnAuthStateChanged(Auth* /*auth*/) override {
      if (!armed.load(std::memory_order_acquire)) {
        return;
      }
      // Signal the worker thread that we are inside NotifyAuthStateListeners()
      // (holding AuthData::listeners_mutex), then acquire external_mutex in the
      // opposite lock order from the worker thread.
      listener_entered.Post();
      std::lock_guard<std::mutex> lock(external_mutex);
      notifications.fetch_add(1, std::memory_order_relaxed);
    }
  };

  DeadlockProbeListener probe;
  firebase_auth_->AddAuthStateListener(&probe);
  probe.armed.store(true, std::memory_order_release);

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);

  Semaphore worker_holding_mutex{0};
  bool worker_saw_valid_user = true;
  std::thread worker([&]() {
    std::lock_guard<std::mutex> lock(probe.external_mutex);
    worker_holding_mutex.Post();
    // Wait until SignOut() is inside NotifyAuthStateListeners() holding
    // listeners_mutex, then call current_user() while holding external_mutex.
    probe.listener_entered.Wait();
    worker_saw_valid_user = firebase_auth_->current_user().is_valid();
  });

  worker_holding_mutex.Wait();
  firebase_auth_->SignOut();
  worker.join();

  firebase_auth_->RemoveAuthStateListener(&probe);

  EXPECT_EQ(probe.notifications.load(std::memory_order_relaxed), 1);
  EXPECT_FALSE(worker_saw_valid_user);
  EXPECT_FALSE(firebase_auth_->current_user().is_valid());
}

// Verifies FnAuthGetCurrentToken returns the persisted user's ID token even
// when called from another thread during LoadFinishTriggerListeners() ->
// NotifyAuthStateListeners(), after persistent_cache_load_pending is cleared
// and before NotifyIdTokenListeners() runs.
TEST_F(AuthDesktopTest,
       GetAuthTokenForRegistryReturnsPersistedTokenBeforeIdTokenListenersRun) {
  ASSERT_FALSE(auth_data()->persistent_cache_load_pending.load(
      std::memory_order_acquire));

  // Populate UserView directly without triggering IdTokenListeners, then reset
  // persistent_cache_load_pending to simulate startup right before
  // LoadFinishTriggerListeners() runs.
  SetupAuthDataForPersist(auth_data());
  {
    MutexLock lock(auth_data()->listeners_mutex);
    auth_data()->persistent_cache_load_pending.store(true,
                                                     std::memory_order_release);
  }

  struct StartupTokenProbeListener : public AuthStateListener {
    Semaphore auth_listener_entered{0};
    Semaphore token_read_done{0};
    std::atomic<bool> armed{false};

    void OnAuthStateChanged(Auth* /*auth*/) override {
      if (!armed.exchange(false, std::memory_order_acq_rel)) {
        return;
      }
      // Persistent cache load flag is now false, but NotifyIdTokenListeners()
      // has not run yet. Hold here until the worker reads the token.
      auth_listener_entered.Post();
      token_read_done.Wait();
    }
  };

  StartupTokenProbeListener probe;
  firebase_auth_->AddAuthStateListener(&probe);
  probe.armed.store(true, std::memory_order_release);

  id_token_listener.ExpectChanges(3);
  auth_state_listener.ExpectChanges(3);

  bool call_ok = false;
  std::string observed_token;
  std::thread worker([&]() {
    probe.auth_listener_entered.Wait();
    call_ok = firebase_app_->function_registry()->CallFunction(
        ::firebase::internal::FnAuthGetCurrentToken, firebase_app_.get(),
        /*args=*/nullptr, &observed_token);
    probe.token_read_done.Post();
  });

  LoadFinishTriggerListeners(auth_data());
  worker.join();
  firebase_auth_->RemoveAuthStateListener(&probe);

  EXPECT_TRUE(call_ok);
  EXPECT_EQ(observed_token, "persist_token");

  // Also verify cleared token after SignOut().
  firebase_auth_->SignOut();
  std::string signed_out_token = "stale";
  EXPECT_TRUE(firebase_app_->function_registry()->CallFunction(
      ::firebase::internal::FnAuthGetCurrentToken, firebase_app_.get(),
      /*args=*/nullptr, &signed_out_token));
  EXPECT_TRUE(signed_out_token.empty());
}

TEST_F(AuthDesktopTest, TestSignInWithProviderReturnsUnsupportedError) {
  FederatedOAuthProvider provider;
  Future<AuthResult> future = firebase_auth_->SignInWithProvider(&provider);
  EXPECT_FALSE(future.result()->user.is_valid());
  EXPECT_EQ(future.error(), kAuthErrorUnimplemented);
  EXPECT_EQ(std::string(future.error_message()),
            "Operation is not supported on non-mobile systems.");
}

TEST_F(AuthDesktopTest,
       DISABLED_TestSignInWithProviderAndHandlerPassingIntegrityChecks) {
  FederatedOAuthProvider provider;
  OAuthProviderTestHandler handler(/*extra_integrity_checks_=*/true);

  InitializeSuccessfulSignInWithProviderFlow(&provider, &handler);
  Future<AuthResult> future = firebase_auth_->SignInWithProvider(&provider);
  handler.TriggerSignInComplete();
  AuthResult result = WaitForFuture(future);
}

TEST_F(AuthDesktopTest,
       DISABLED_TestPendingSignInWithProviderSecondConcurrentSignInFails) {
  FederatedOAuthProvider provider1;
  OAuthProviderTestHandler handler1;
  InitializeSuccessfulSignInWithProviderFlow(&provider1, &handler1);

  FederatedOAuthProvider provider2;
  provider2.SetProviderData(GetFakeOAuthProviderData());

  OAuthProviderTestHandler handler2;
  provider2.SetAuthHandler(&handler2);
  Future<AuthResult> future1 = firebase_auth_->SignInWithProvider(&provider1);
  EXPECT_EQ(future1.status(), kFutureStatusPending);
  Future<AuthResult> future2 = firebase_auth_->SignInWithProvider(&provider2);
  VerifyAuthResult(future2, kAuthErrorFederatedProviderAlreadyInUse);
  handler1.TriggerSignInComplete();
  const AuthResult result = WaitForFuture(future1);
}

TEST_F(AuthDesktopTest, DISABLED_TestSignInCompleteSignInResultUserPasses) {
  FederatedOAuthProvider provider;
  OAuthProviderTestHandler handler;
  FederatedAuthProvider::AuthenticatedUserData user_data =
      *(handler.GetAuthenticatedUserData());
  Future<AuthResult> future = ProcessSignInWithProviderFlow(
      &provider, &handler, /*trigger_sign_in=*/true);
  AuthResult result = WaitForFuture(future);
  EXPECT_TRUE(result.user.is_valid());
  EXPECT_EQ(result.user.is_email_verified(), user_data.is_email_verified);
  EXPECT_FALSE(result.user.is_anonymous());
  EXPECT_EQ(result.user.uid(), user_data.uid);
  EXPECT_EQ(result.user.email(), user_data.email);
  EXPECT_EQ(result.user.display_name(), user_data.display_name);
  EXPECT_EQ(result.user.photo_url(), user_data.photo_url);
  EXPECT_EQ(result.user.provider_id(), user_data.provider_id);
  VerifyProviderData(result.user);
}

TEST_F(AuthDesktopTest, DISABLED_TestSignInCompleteNullUIDFails) {
  FederatedOAuthProvider provider;
  OAuthProviderTestHandler handler;
  handler.GetAuthenticatedUserData()->uid = nullptr;
  Future<AuthResult> future = ProcessSignInWithProviderFlow(
      &provider, &handler, /*trigger_sign_in=*/true);
  VerifyAuthResult(future, kAuthErrorInvalidAuthenticatedUserData);
}

TEST_F(AuthDesktopTest, DISABLED_TestSignInCompleteNullDisplayNamePasses) {
  FederatedOAuthProvider provider;
  OAuthProviderTestHandler handler;
  handler.GetAuthenticatedUserData()->display_name = nullptr;
  Future<AuthResult> future = ProcessSignInWithProviderFlow(
      &provider, &handler, /*trigger_sign_in=*/true);
  AuthResult result = WaitForFuture(future);
  VerifyProviderData(result.user);
}

TEST_F(AuthDesktopTest, DISABLED_TestSignInCompleteNullUsernamePasses) {
  FederatedOAuthProvider provider;
  OAuthProviderTestHandler handler;
  handler.GetAuthenticatedUserData()->user_name = nullptr;
  Future<AuthResult> future = ProcessSignInWithProviderFlow(
      &provider, &handler, /*trigger_sign_in=*/true);
  AuthResult result = WaitForFuture(future);
  VerifyProviderData(result.user);
}

TEST_F(AuthDesktopTest, DISABLED_TestSignInCompleteNullPhotoUrlPasses) {
  FederatedOAuthProvider provider;
  OAuthProviderTestHandler handler;
  handler.GetAuthenticatedUserData()->photo_url = nullptr;
  Future<AuthResult> future = ProcessSignInWithProviderFlow(
      &provider, &handler, /*trigger_sign_in=*/true);
  AuthResult result = WaitForFuture(future);
  VerifyProviderData(result.user);
}

TEST_F(AuthDesktopTest, DISABLED_TestSignInCompleteNullProvderIdFails) {
  FederatedOAuthProvider provider;
  OAuthProviderTestHandler handler;
  handler.GetAuthenticatedUserData()->provider_id = nullptr;
  Future<AuthResult> future = ProcessSignInWithProviderFlow(
      &provider, &handler, /*trigger_sign_in=*/true);
  VerifyAuthResult(future, kAuthErrorInvalidAuthenticatedUserData);
}

TEST_F(AuthDesktopTest, DISABLED_TestSignInCompleteNullAccessTokenFails) {
  FederatedOAuthProvider provider;
  OAuthProviderTestHandler handler;
  handler.GetAuthenticatedUserData()->access_token = nullptr;
  Future<AuthResult> future = ProcessSignInWithProviderFlow(
      &provider, &handler, /*trigger_sign_in=*/true);
  VerifyAuthResult(future, kAuthErrorInvalidAuthenticatedUserData);
}

TEST_F(AuthDesktopTest, DISABLED_TestSignInCompleteNullRefreshTokenFails) {
  FederatedOAuthProvider provider;
  OAuthProviderTestHandler handler;
  handler.GetAuthenticatedUserData()->refresh_token = nullptr;
  Future<AuthResult> future = ProcessSignInWithProviderFlow(
      &provider, &handler, /*trigger_sign_in=*/true);
  VerifyAuthResult(future, kAuthErrorInvalidAuthenticatedUserData);
}

TEST_F(AuthDesktopTest, DISABLED_TestSignInCompleteExpiresInMaxUInt64Passes) {
  FederatedOAuthProvider provider;
  OAuthProviderTestHandler handler;
  handler.GetAuthenticatedUserData()->token_expires_in_seconds = ULONG_MAX;
  Future<AuthResult> future = ProcessSignInWithProviderFlow(
      &provider, &handler, /*trigger_sign_in=*/true);
  AuthResult result = WaitForFuture(future);
  VerifyProviderData(result.user);
}

TEST_F(AuthDesktopTest, DISABLED_TestSignInCompleteErrorMessagePasses) {
  FederatedOAuthProvider provider;
  OAuthProviderTestHandler handler;
  Future<AuthResult> future = ProcessSignInWithProviderFlow(
      &provider, &handler, /*trigger_sign_in=*/false);
  const char* error_message = "oh nos!";
  handler.TriggerSignInCompleteWithError(kAuthErrorApiNotAvailable,
                                         error_message);
  VerifyAuthResult(future, kAuthErrorApiNotAvailable, error_message);
}

TEST_F(AuthDesktopTest, DISABLED_TestSignInCompleteNullErrorMessageFails) {
  FederatedOAuthProvider provider;
  OAuthProviderTestHandler handler;
  Future<AuthResult> future = ProcessSignInWithProviderFlow(
      &provider, &handler, /*trigger_sign_in=*/false);
  handler.TriggerSignInCompleteWithError(kAuthErrorApiNotAvailable, nullptr);
  VerifyAuthResult(future, kAuthErrorApiNotAvailable);
}

// Test the helper function GetAccountInfo.
TEST_F(AuthDesktopTest, TestGetAccountInfo) {
  const auto response =
      FakeSuccessfulResponse("GetAccountInfoResponse",
                             "\"users\": "
                             "  ["
                             "    {"
                             "      \"localId\": \"localid123\","
                             "      \"displayName\": \"dp name\","
                             "      \"email\": \"abc@efg\","
                             "      \"photoUrl\": \"www.photo\","
                             "      \"emailVerified\": false,"
                             "      \"passwordHash\": \"abcdefg\","
                             "      \"phoneNumber\": \"519\","
                             "      \"passwordUpdatedAt\": 31415926,"
                             "      \"validSince\": \"123\","
                             "      \"lastLoginAt\": \"123\","
                             "      \"createdAt\": \"123\""
                             "    }"
                             "  ]");
  InitializeConfigWithAFake(GetUrlForApi("APIKEY", "getAccountInfo"), response);

  // getAccountInfo never returns new tokens, and can't change current user.
  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  // Call the function and verify results.
  AuthData auth_data;
  AuthImpl auth;
  auth_data.app = firebase_app_.get();
  auth_data.auth_impl = &auth;
  auth.api_key = "APIKEY";
  const GetAccountInfoResult result =
      GetAccountInfo(&auth_data, "fake_access_token");
  EXPECT_TRUE(result.IsValid());
  const UserData& user = result.user();
  EXPECT_EQ("localid123", user.uid);
  EXPECT_EQ("abc@efg", user.email);
  EXPECT_EQ("dp name", user.display_name);
  EXPECT_EQ("www.photo", user.photo_url);
  EXPECT_EQ("519", user.phone_number);
  EXPECT_FALSE(user.is_email_verified);
  EXPECT_TRUE(user.has_email_password_credential);
}

// Test the helper function CompleteSignIn. Since we do not have the access to
// the private members of Auth, we use SignInAnonymously to test it indirectly.
// Let the REST request failed with 503.
TEST_F(AuthDesktopTest, CompleteSignInWithFailedResponse) {
  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "signupNewUser")] = CreateErrorHttpResponse();
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = CreateGetAccountInfoFake();
  InitializeConfigWithFakes(fakes);

  // Because the API call fails, current user shouldn't have changed.
  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  // Call the function and verify results.
  AuthResult result =
      WaitForFuture(firebase_auth_->SignInAnonymously(), kAuthErrorFailure);
  EXPECT_FALSE(result.user.is_valid());
}

// Test the helper function CompleteSignIn. Since we do not have the access to
// the private members of Auth, we use SignInAnonymously to test it indirectly.
// Let it failed to get account info.
TEST_F(AuthDesktopTest, CompleteSignInWithGetAccountInfoFailure) {
  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "signupNewUser")] =
      FakeSuccessfulResponse("SignupNewUserResponse",
                             "\"idToken\": \"idtoken123\","
                             "\"refreshToken\": \"refreshtoken123\","
                             "\"expiresIn\": \"3600\","
                             "\"localId\": \"localid123\"");
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = CreateErrorHttpResponse();
  InitializeConfigWithFakes(fakes);

  // User is not updated until getAccountInfo succeeds; calls to signupNewUser
  // and getAccountInfo are considered a single "transaction". So if
  // getAccountInfo fails, current user shouldn't have changed.
  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  // Call the function and verify results.
  AuthResult result =
      WaitForFuture(firebase_auth_->SignInAnonymously(), kAuthErrorFailure);
  EXPECT_FALSE(result.user.is_valid());
}

// Test Auth::SignInAnonymously.
TEST_F(AuthDesktopTest, TestSignInAnonymously) {
  FakeSetT fakes;

  fakes[GetUrlForApi(API_KEY, "signupNewUser")] =
      FakeSuccessfulResponse("SignupNewUserResponse",
                             "\"idToken\": \"idtoken123\","
                             "\"refreshToken\": \"refreshtoken123\","
                             "\"expiresIn\": \"3600\","
                             "\"localId\": \"localid123\"");

  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
      FakeSuccessfulResponse("GetAccountInfoResponse",
                             "\"users\": "
                             "  ["
                             "    {"
                             "      \"localId\": \"localid123\","
                             "      \"lastLoginAt\": \"123\","
                             "      \"createdAt\": \"123\""
                             "    }"
                             "  ]");
  InitializeConfigWithFakes(fakes);

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);

  AuthResult result = WaitForFuture(firebase_auth_->SignInAnonymously());
  const User user(result.user);
  EXPECT_TRUE(user.is_anonymous());
  EXPECT_EQ("localid123", user.uid());
  EXPECT_EQ("", user.email());
  EXPECT_EQ("", user.display_name());
  EXPECT_EQ("", user.photo_url());
  EXPECT_EQ("Firebase", user.provider_id());
  EXPECT_EQ("", user.phone_number());
  EXPECT_FALSE(user.is_email_verified());
}

// Test Auth::SignInWithEmailAndPassword.
TEST_F(AuthDesktopTest, TestSignInWithEmailAndPassword) {
  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "verifyPassword")] =
      FakeSuccessfulResponse("VerifyPasswordResponse",
                             "\"localId\": \"localid123\","
                             "\"email\": \"testsignin@example.com\","
                             "\"idToken\": \"idtoken123\","
                             "\"registered\": true,"
                             "\"refreshToken\": \"refreshtoken123\","
                             "\"expiresIn\": \"3600\"");
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = CreateGetAccountInfoFake();
  InitializeConfigWithFakes(fakes);

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);

  // Call the function and verify results.
  const Future<AuthResult> future = firebase_auth_->SignInWithEmailAndPassword(
      "testsignin@example.com", "testsignin");
  AuthResult result = WaitForFuture(future);
  EXPECT_FALSE(result.user.is_anonymous());
  VerifyUser(result.user);
}

// Test Auth::CreateUserWithEmailAndPassword.
TEST_F(AuthDesktopTest, TestCreateUserWithEmailAndPassword) {
  FakeSetT fakes;

  fakes[GetUrlForApi(API_KEY, "signupNewUser")] =
      FakeSuccessfulResponse("SignupNewUserResponse",
                             "\"idToken\": \"idtoken123\","
                             "\"displayName\": \"\","
                             "\"email\": \"testsignin@example.com\","
                             "\"refreshToken\": \"refreshtoken123\","
                             "\"expiresIn\": \"3600\","
                             "\"localId\": \"localid123\"");

  fakes[GetUrlForApi(API_KEY, "verifyPassword")] =
      FakeSuccessfulResponse("VerifyPasswordResponse",
                             "\"localId\": \"localid123\","
                             "\"email\": \"testsignin@example.com\","
                             "\"idToken\": \"idtoken123\","
                             "\"registered\": true,"
                             "\"refreshToken\": \"refreshtoken123\","
                             "\"expiresIn\": \"3600\"");

  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = CreateGetAccountInfoFake();
  InitializeConfigWithFakes(fakes);

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);

  const Future<AuthResult> future =
      firebase_auth_->CreateUserWithEmailAndPassword("testsignin@example.com",
                                                     "testsignin");
  AuthResult result = WaitForFuture(future);
  EXPECT_FALSE(result.user.is_anonymous());
  VerifyUser(result.user);
}

// Test Auth::SignInWithCustomToken.
TEST_F(AuthDesktopTest, TestSignInWithCustomToken) {
  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "verifyCustomToken")] =
      FakeSuccessfulResponse("VerifyCustomTokenResponse",
                             "\"isNewUser\": true,"
                             "\"localId\": \"localid123\","
                             "\"idToken\": \"idtoken123\","
                             "\"refreshToken\": \"refreshtoken123\","
                             "\"expiresIn\": \"3600\"");
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = CreateGetAccountInfoFake();
  InitializeConfigWithFakes(fakes);

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);

  AuthResult result =
      WaitForFuture(firebase_auth_->SignInWithCustomToken("fake_custom_token"));
  EXPECT_FALSE(result.user.is_anonymous());
  VerifyUser(result.user);
}

// Test Auth::TestSignInWithCredential.

TEST_F(AuthDesktopTest, TestSignInWithCredential_GoogleIdToken) {
  InitializeSuccessfulVerifyAssertionFlow();

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);

  const Credential credential =
      GoogleAuthProvider::GetCredential("fake_id_token", "");
  AuthResult result = WaitForFuture(
      firebase_auth_->SignInAndRetrieveDataWithCredential(credential));
  EXPECT_FALSE(result.user.is_anonymous());
  VerifyUser(result.user);
}

TEST_F(AuthDesktopTest, TestSignInWithCredential_GoogleAccessToken) {
  InitializeSuccessfulVerifyAssertionFlow();

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);

  const Credential credential =
      GoogleAuthProvider::GetCredential("", "fake_access_token");
  AuthResult result = WaitForFuture(
      firebase_auth_->SignInAndRetrieveDataWithCredential(credential));
  EXPECT_FALSE(result.user.is_anonymous());
  VerifyUser(result.user);
}

TEST_F(AuthDesktopTest,
       TestSignInWithCredential_WithFailedVerifyAssertionResponse) {
  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "verifyAssertion")] = CreateErrorHttpResponse();
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = CreateGetAccountInfoFake();
  InitializeConfigWithFakes(fakes);

  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  const Credential credential =
      GoogleAuthProvider::GetCredential("", "fake_access_token");
  AuthResult result = WaitForFuture(
      firebase_auth_->SignInAndRetrieveDataWithCredential(credential),
      kAuthErrorFailure);
  EXPECT_FALSE(result.user.is_valid());
}

TEST_F(AuthDesktopTest,
       TestSignInWithCredential_WithFailedGetAccountInfoResponse) {
  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "verifyAssertion")] =
      CreateVerifyAssertionResponse();
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = CreateErrorHttpResponse();
  InitializeConfigWithFakes(fakes);

  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  const Credential credential =
      GoogleAuthProvider::GetCredential("", "fake_access_token");
  AuthResult result = WaitForFuture(
      firebase_auth_->SignInAndRetrieveDataWithCredential(credential),
      kAuthErrorFailure);
  EXPECT_FALSE(result.user.is_valid());
}

TEST_F(AuthDesktopTest, TestSignInWithCredential_NeedsConfirmation) {
  InitializeConfigWithAFake(
      GetUrlForApi(API_KEY, "verifyAssertion"),
      FakeSuccessfulResponse("verifyAssertion", "\"needConfirmation\": true"));

  // needConfirmation is considered an error by the SDK, so current user
  // shouldn't have been updated.
  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  const Credential credential =
      GoogleAuthProvider::GetCredential("fake_id_token", "");
  WaitForFuture(firebase_auth_->SignInWithCredential(credential),
                kAuthErrorAccountExistsWithDifferentCredentials);
}

TEST_F(AuthDesktopTest, TestSignInAndRetrieveDataWithCredential_GitHub) {
  const auto response = CreateVerifyAssertionResponseWithUserInfo(
      "github.com",
      "\\\\\"login\\\\\": \\\\\"fake_user_name\\\\\","
      "\\\\\"some_str_key\\\\\": \\\\\"some_value\\\\\","
      "\\\\\"some_num_key\\\\\": 123");
  InitializeSuccessfulVerifyAssertionFlow(response);

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);

  const Credential credential =
      GitHubAuthProvider::GetCredential("fake_access_token");
  AuthResult result = WaitForFuture(
      firebase_auth_->SignInAndRetrieveDataWithCredential(credential));
  EXPECT_FALSE(result.user.is_anonymous());
  VerifyUser(result.user);

  EXPECT_STREQ("github.com", result.additional_user_info.provider_id.c_str());
  EXPECT_STREQ("fake_user_name", result.additional_user_info.user_name.c_str());

  const auto found_str_value =
      result.additional_user_info.profile.find(Variant("some_str_key"));
  EXPECT_NE(found_str_value, result.additional_user_info.profile.end());
  EXPECT_STREQ("some_value", found_str_value->second.string_value());

  const auto found_num_value =
      result.additional_user_info.profile.find(Variant("some_num_key"));
  EXPECT_NE(found_num_value, result.additional_user_info.profile.end());
  EXPECT_EQ(123, found_num_value->second.int64_value());
}

TEST_F(AuthDesktopTest, TestSignInAndRetrieveDataWithCredential_Twitter) {
  const auto response = CreateVerifyAssertionResponseWithUserInfo(
      "twitter.com", "\\\\\"screen_name\\\\\": \\\\\"fake_user_name\\\\\"");
  InitializeSuccessfulVerifyAssertionFlow(response);

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);

  const Credential credential = TwitterAuthProvider::GetCredential(
      "fake_access_token", "fake_oauth_token");
  AuthResult result = WaitForFuture(
      firebase_auth_->SignInAndRetrieveDataWithCredential(credential));
  EXPECT_FALSE(result.user.is_anonymous());
  VerifyUser(result.user);

  EXPECT_EQ("twitter.com", result.additional_user_info.provider_id);
  EXPECT_EQ("fake_user_name", result.additional_user_info.user_name);
}

TEST_F(AuthDesktopTest,
       TestSignInAndRetrieveDataWithCredential_NoAdditionalInfo) {
  const auto response =
      CreateVerifyAssertionResponseWithUserInfo("github.com", "");
  InitializeSuccessfulVerifyAssertionFlow(response);

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);

  const Credential credential = TwitterAuthProvider::GetCredential(
      "fake_access_token", "fake_oauth_token");
  const AuthResult result = WaitForFuture(
      firebase_auth_->SignInAndRetrieveDataWithCredential(credential));
  EXPECT_FALSE(result.user.is_anonymous());
  VerifyUser(result.user);

  EXPECT_EQ("github.com", result.additional_user_info.provider_id);
  EXPECT_THAT(result.additional_user_info.profile, IsEmpty());
  EXPECT_THAT(result.additional_user_info.user_name, IsEmpty());
}

TEST_F(AuthDesktopTest,
       TestSignInAndRetrieveDataWithCredential_BadUserNameFormat) {
  // Deliberately using a number instead of a string, let's make sure it doesn't
  // cause a crash.
  const auto response = CreateVerifyAssertionResponseWithUserInfo(
      "twitter.com", "\\\\\"screen_name\\\\\": 123");
  InitializeSuccessfulVerifyAssertionFlow(response);

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);

  const Credential credential = TwitterAuthProvider::GetCredential(
      "fake_access_token", "fake_oauth_token");
  const AuthResult result = WaitForFuture(
      firebase_auth_->SignInAndRetrieveDataWithCredential(credential));
  EXPECT_FALSE(result.user.is_anonymous());
  VerifyUser(result.user);

  EXPECT_EQ("twitter.com", result.additional_user_info.provider_id);
  EXPECT_THAT(result.additional_user_info.user_name, IsEmpty());
}

TEST_F(AuthDesktopTest, TestFetchProvidersForEmail) {
  InitializeConfigWithAFake(GetUrlForApi(API_KEY, "createAuthUri"),
                            FakeSuccessfulResponse("CreateAuthUriResponse",
                                                   "\"allProviders\": ["
                                                   "  \"password\","
                                                   "  \"example.com\""
                                                   "],"
                                                   "\"registered\": true"));

  // Fetch providers flow shouldn't affect current user in any way.
  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  const Auth::FetchProvidersResult result = WaitForFuture(
      firebase_auth_->FetchProvidersForEmail("fake_email@example.com"));
  EXPECT_EQ(2, result.providers.size());
  EXPECT_EQ("password", result.providers[0]);
  EXPECT_EQ("example.com", result.providers[1]);
}

TEST_F(AuthDesktopTest, TestSendPasswordResetEmail) {
  InitializeConfigWithAFake(
      GetUrlForApi(API_KEY, "getOobConfirmationCode"),
      FakeSuccessfulResponse("GetOobConfirmationCodeResponse",
                             "\"email\": \"fake_email@example.com\""));

  // Sending password reset email shouldn't affect current user in any way.
  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  WaitForFuture(
      firebase_auth_->SendPasswordResetEmail("fake_email@example.com"));
}

TEST(UserViewTest, TestCopyUserView) {
  // Construct from UserData.
  UserData user1;
  user1.uid = "mrsspoon";
  UserView view1(user1);
  UserView view3(view1);
  UserView view4 = view3;
  EXPECT_EQ("mrsspoon", view1.user_data().uid);
  EXPECT_EQ("mrsspoon", view3.user_data().uid);
  EXPECT_EQ("mrsspoon", view4.user_data().uid);

  // Construct from a UserView.
  UserData user2;
  user2.uid = "dangerm";
  UserView view2(user2);
  EXPECT_EQ("dangerm", view2.user_data().uid);

  // Copy a UserView.
  view3 = view2;
  EXPECT_EQ("mrsspoon", view1.user_data().uid);
  EXPECT_EQ("dangerm", view2.user_data().uid);
  EXPECT_EQ("dangerm", view3.user_data().uid);
}

TEST(UserViewTest, TestMoveUserView) {
  UserData user1;
  user1.uid = "mrsspoon";
  UserData user2;
  user2.uid = "dangerm";
  UserView view1(user1);
  UserView view2(user2);
  UserView view3(user2);
  UserView view4(std::move(view3));
  EXPECT_EQ("mrsspoon", view1.user_data().uid);
  EXPECT_EQ("dangerm", view2.user_data().uid);
  EXPECT_EQ("dangerm", view4.user_data().uid);
  view2 = std::move(view1);
  EXPECT_EQ("mrsspoon", view2.user_data().uid);
}

namespace {

int64_t ElapsedMs(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now() - start)
      .count();
}

// Valid unsigned JWT with exp=1900000000, iat=1899996400, auth_time=1899996400.
const char* const kTestJwtToken =
    "eyJhbGciOiJub25lIn0."
    "eyJhdXRoX3RpbWUiOjE4OTk5OTY0MDAsImlhdCI6MTg5OTk5NjQwMCwiZXhwIjoxOTAwMDAw"
    "MDAwLCJmaXJlYmFzZSI6eyJzaWduX2luX3Byb3ZpZGVyIjoicGFzc3dvcmQifX0."
    "sig";

struct InMemoryUserSecureState {
  std::mutex mutex;
  std::condition_variable cv;
  std::map<std::string, std::string> entries;
  int load_count = 0;
  int save_count = 0;
  int delete_count = 0;

  std::string GetEntry(const std::string& app_name) {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = entries.find(app_name);
    return it != entries.end() ? it->second : std::string();
  }

  int SaveCount() {
    std::lock_guard<std::mutex> lock(mutex);
    return save_count;
  }

  bool WaitForSaveCountAtLeast(int target, int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                       [&]() { return save_count >= target; });
  }
};

std::atomic<InMemoryUserSecureState*> g_in_memory_secure_state{nullptr};

class InMemoryUserSecureInternal
    : public firebase::app::secure::UserSecureInternal {
 public:
  explicit InMemoryUserSecureInternal(InMemoryUserSecureState* state)
      : state_(state) {}

  std::string LoadUserData(const std::string& app_name) override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    ++state_->load_count;
    auto it = state_->entries.find(app_name);
    return it != state_->entries.end() ? it->second : std::string();
  }

  void SaveUserData(const std::string& app_name,
                    const std::string& user_data) override {
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->entries[app_name] = user_data;
      ++state_->save_count;
    }
    state_->cv.notify_all();
  }

  void DeleteUserData(const std::string& app_name) override {
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->entries.erase(app_name);
      ++state_->delete_count;
    }
    state_->cv.notify_all();
  }

  void DeleteAllData() override {
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->entries.clear();
    }
    state_->cv.notify_all();
  }

 private:
  InMemoryUserSecureState* state_;
};

std::unique_ptr<firebase::app::secure::UserSecureInternal>
CreateInMemoryUserSecure(const char* /*app_id*/) {
  InMemoryUserSecureState* state =
      g_in_memory_secure_state.load(std::memory_order_acquire);
  return std::make_unique<InMemoryUserSecureInternal>(state);
}

struct ScopedUserSecureFactory {
  explicit ScopedUserSecureFactory(InMemoryUserSecureState* state) {
    g_in_memory_secure_state.store(state, std::memory_order_release);
    SetUserSecureInternalFactoryForTesting(&CreateInMemoryUserSecure);
  }
  ~ScopedUserSecureFactory() {
    SetUserSecureInternalFactoryForTesting(nullptr);
    g_in_memory_secure_state.store(nullptr, std::memory_order_release);
  }
};

struct ScopedTokenRefreshBackoff {
  ScopedTokenRefreshBackoff(int min_ms, int max_ms) {
    SetTokenRefreshBackoffForTesting(min_ms, max_ms);
  }
  ~ScopedTokenRefreshBackoff() { SetTokenRefreshBackoffForTesting(0, 0); }
};

struct ScriptedHttpResponse {
  int status = rest::util::HttpSuccess;
  int sdk_error_code = 0;
  std::string body;
  bool mark_failed = false;

  static ScriptedHttpResponse OkJson(const std::string& json_body) {
    ScriptedHttpResponse r;
    r.status = rest::util::HttpSuccess;
    r.body = json_body;
    return r;
  }

  static ScriptedHttpResponse Timeout() {
    ScriptedHttpResponse r;
    r.status = rest::util::HttpRequestTimeout;
    r.sdk_error_code = 28;  // CURLE_OPERATION_TIMEDOUT
    r.mark_failed = true;
    return r;
  }

  static ScriptedHttpResponse BackendError(const std::string& message) {
    ScriptedHttpResponse r;
    r.status = 400;
    r.body = "{\"error\":{\"code\":400,\"message\":\"" + message + "\"}}";
    return r;
  }
};

struct ControllableTransportState {
  std::mutex mutex;
  std::condition_variable cv;
  int secure_token_started = 0;
  int secure_token_completed = 0;
  int canceled_count = 0;
  std::deque<ScriptedHttpResponse> queued_responses;
  bool release_all_with_default = false;
  ScriptedHttpResponse default_response = ScriptedHttpResponse::Timeout();

  void EnqueueResponse(const ScriptedHttpResponse& resp) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      queued_responses.push_back(resp);
    }
    cv.notify_all();
  }

  void SetAutoResponse(const ScriptedHttpResponse& resp) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      default_response = resp;
      release_all_with_default = true;
    }
    cv.notify_all();
  }

  bool WaitForSecureTokenStarted(int count, int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                       [&]() { return secure_token_started >= count; });
  }

  bool WaitForSecureTokenCompleted(int count, int timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                       [&]() { return secure_token_completed >= count; });
  }

  int SecureTokenStartedCount() {
    std::lock_guard<std::mutex> lock(mutex);
    return secure_token_started;
  }

  int CanceledCount() {
    std::lock_guard<std::mutex> lock(mutex);
    return canceled_count;
  }
};

std::atomic<ControllableTransportState*> g_controllable_transport_state{
    nullptr};

class ControllableTransport : public rest::Transport {
 public:
  explicit ControllableTransport(ControllableTransportState* state)
      : state_(state) {}

  void Cancel() override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    canceled_.store(true, std::memory_order_release);
    state_->cv.notify_all();
  }

 private:
  void PerformInternal(
      rest::Request* request, rest::Response* response,
      flatbuffers::unique_ptr<rest::Controller>* controller_out) override {
    const std::string& url = request->options().url;
    if (url.find("securetoken.googleapis.com") == std::string::npos) {
      rest::TransportMock mock;
      mock.Perform(request, response, controller_out);
      return;
    }

    ScriptedHttpResponse scripted;
    bool was_canceled = false;
    {
      std::unique_lock<std::mutex> lock(state_->mutex);
      ++state_->secure_token_started;
      state_->cv.notify_all();
      state_->cv.wait(lock, [&]() {
        return canceled_.load(std::memory_order_acquire) ||
               !state_->queued_responses.empty() ||
               state_->release_all_with_default;
      });
      if (canceled_.load(std::memory_order_acquire)) {
        was_canceled = true;
        ++state_->canceled_count;
      } else if (!state_->queued_responses.empty()) {
        scripted = state_->queued_responses.front();
        state_->queued_responses.pop_front();
      } else {
        scripted = state_->default_response;
      }
    }

    if (was_canceled) {
      response->set_status(rest::util::HttpNoContent);
      request->MarkFailed();
      response->MarkFailed();
    } else if (scripted.mark_failed) {
      response->set_status(scripted.status);
      response->set_sdk_error_code(scripted.sdk_error_code);
      request->MarkFailed();
      response->MarkFailed();
    } else {
      const std::string status_line =
          "HTTP/1.1 " + std::to_string(scripted.status) + " OK\r\n";
      response->ProcessHeader(status_line.c_str(), status_line.size());
      response->ProcessHeader(rest::util::kCrLf, strlen(rest::util::kCrLf));
      if (!scripted.body.empty()) {
        response->ProcessBody(scripted.body.c_str(), scripted.body.size());
      }
      response->set_sdk_error_code(scripted.sdk_error_code);
      request->MarkCompleted();
      response->MarkCompleted();
    }

    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      ++state_->secure_token_completed;
    }
    state_->cv.notify_all();
  }

  ControllableTransportState* state_;
  std::atomic<bool> canceled_{false};
};

flatbuffers::unique_ptr<rest::Transport> CreateControllableTransport() {
  ControllableTransportState* state =
      g_controllable_transport_state.load(std::memory_order_acquire);
  return flatbuffers::unique_ptr<rest::Transport>(
      new ControllableTransport(state));
}

struct ScopedControllableTransport {
  explicit ScopedControllableTransport(ControllableTransportState* state) {
    g_controllable_transport_state.store(state, std::memory_order_release);
    rest::SetTransportBuilder(&CreateControllableTransport);
  }
  ~ScopedControllableTransport() {
    rest::SetTransportBuilder([]() -> flatbuffers::unique_ptr<rest::Transport> {
      return flatbuffers::unique_ptr<rest::Transport>(
          new rest::TransportMock());
    });
    g_controllable_transport_state.store(nullptr, std::memory_order_release);
  }
};

std::string BuildSecureTokenJson(const std::string& id_token,
                                 const std::string& refresh_token,
                                 int expires_in_sec) {
  return "{\"access_token\":\"" + id_token + "\",\"expires_in\":\"" +
         std::to_string(expires_in_sec) +
         "\",\"token_type\":\"Bearer\",\"refresh_token\":\"" + refresh_token +
         "\",\"id_token\":\"" + id_token +
         "\",\"user_id\":\"persisted_uid\",\"project_id\":\"12345\"}";
}

void SeedPersistedUser(App* app, InMemoryUserSecureState* store,
                       const UserData& user_data,
                       const std::vector<UserInfoImpl>& provider_data) {
  AuthData temp_auth_data;
  temp_auth_data.app = app;
  {
    auto writer = UserView::ResetUser(&temp_auth_data, user_data);
    writer.ResetUserInfos(provider_data);
  }
  UserDataPersist persist(
      std::make_unique<firebase::app::secure::UserSecureManager>(
          std::make_unique<InMemoryUserSecureInternal>(store)));
  Future<void> save_future = persist.SaveUserData(&temp_auth_data);
  ASSERT_TRUE(save_future.Wait(5000));
  ASSERT_EQ(save_future.error(), 0);
  UserView::ClearUser(&temp_auth_data);
  // Reset save counter so tests only observe saves from the Auth under test.
  std::lock_guard<std::mutex> lock(store->mutex);
  store->save_count = 0;
}

UserData MakeExpiredPersistedUser(const std::string& uid = "persisted_uid",
                                  const std::string& email = "offline@test.com",
                                  const std::string& id_token = "expired_tok",
                                  const std::string& refresh_token = "ref_1") {
  UserData user;
  user.uid = uid;
  user.email = email;
  user.display_name = "Offline User";
  user.photo_url = "https://example.com/p.png";
  user.provider_id = "Firebase";
  user.phone_number = "555-0100";
  user.is_anonymous = false;
  user.is_email_verified = true;
  user.id_token = id_token;
  user.refresh_token = refresh_token;
  user.access_token = id_token;
  user.access_token_expiration_date = std::time(nullptr) - 3600;
  user.has_email_password_credential = true;
  user.last_sign_in_timestamp = 1000;
  user.creation_timestamp = 900;
  return user;
}

std::vector<UserInfoImpl> MakeSampleProviderData() {
  UserInfoImpl info;
  info.uid = "prov_uid_1";
  info.email = "offline@test.com";
  info.display_name = "Offline User";
  info.photo_url = "https://example.com/p.png";
  info.provider_id = "password";
  info.phone_number = "555-0100";
  return {info};
}

AppOptions MakeOfflineTestAppOptions() {
  AppOptions options = testing::MockAppOptions();
  options.set_app_id("com.firebase.offline.test");
  options.set_api_key(API_KEY);
  return options;
}

bool WaitForLastResultPending(Auth* auth, int fn_id, int timeout_ms) {
  AuthData* auth_data = AuthDesktopTest::GetAuthDataForTest(auth);
  if (!auth_data) {
    return false;
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (auth_data->future_impl.LastResult(fn_id).status() ==
        kFutureStatusPending) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

}  // namespace

// Regression test for GitHub #1649: Auth::current_user() must unblock as soon
// as local credential storage finishes reading even when the initial token
// refresh RPC hangs on a captive portal or blackholed network.
TEST(AuthDesktopOfflineTest,
     CurrentUserUnblocksImmediatelyWhenInitialRefreshHangs) {
  InMemoryUserSecureState secure_state;
  ScopedUserSecureFactory secure_scope(&secure_state);
  ControllableTransportState transport_state;
  ScopedControllableTransport transport_scope(&transport_state);

  std::unique_ptr<App> app(App::Create(MakeOfflineTestAppOptions()));
  ASSERT_NE(app, nullptr);
  SeedPersistedUser(app.get(), &secure_state, MakeExpiredPersistedUser(),
                    MakeSampleProviderData());

  struct CountingAuthListener : public AuthStateListener {
    std::atomic<int> count{0};
    Semaphore notified{0};
    void OnAuthStateChanged(Auth* /*auth*/) override {
      count.fetch_add(1, std::memory_order_acq_rel);
      notified.Post();
    }
  } auth_listener;

  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  ASSERT_NE(auth, nullptr);
  auth->AddAuthStateListener(&auth_listener);

  const auto start = std::chrono::steady_clock::now();
  User user = auth->current_user();
  const int64_t elapsed_ms = ElapsedMs(start);

  EXPECT_LT(elapsed_ms, 1000);
  ASSERT_TRUE(user.is_valid());
  EXPECT_EQ(user.uid(), "persisted_uid");
  EXPECT_EQ(user.email(), "offline@test.com");
  ASSERT_EQ(user.provider_data().size(), 1u);
  EXPECT_EQ(user.provider_data()[0].provider_id(), "password");
  ASSERT_TRUE(auth_listener.notified.TimedWait(3000));
  EXPECT_EQ(auth_listener.count.load(std::memory_order_acquire), 1);
  // Flush UserSecureManager::s_scheduler_ FIFO before asserting initial local
  // restore did not schedule a rewrite of the unchanged cache entry.
  firebase::app::secure::UserSecureManager flush_manager(
      std::make_unique<InMemoryUserSecureInternal>(&secure_state));
  ASSERT_TRUE(flush_manager.LoadUserData(app->name()).Wait(3000));
  EXPECT_EQ(secure_state.SaveCount(), 0);

  // Wait for Phase 2 background refresh to start, then fail with timeout.
  ASSERT_TRUE(transport_state.WaitForSecureTokenStarted(1, 3000));
  transport_state.EnqueueResponse(ScriptedHttpResponse::Timeout());
  ASSERT_TRUE(transport_state.WaitForSecureTokenCompleted(1, 3000));

  // Cached user must remain signed in across network timeouts.
  EXPECT_TRUE(auth->current_user().is_valid());
  EXPECT_EQ(auth->current_user().uid(), "persisted_uid");

  auth->RemoveAuthStateListener(&auth_listener);
  auth.reset();
  app.reset();
  firebase::testing::cppsdk::ConfigReset();
}

TEST(AuthDesktopOfflineTest,
     GetTokenFalseCoalescesAcrossStartupSuccessAndFailure) {
  // Sub-case 1: Success coalescing across startup refresh, GetToken(false), and
  // GetIdTokenResult(false), plus persistence of refreshed tokens.
  {
    InMemoryUserSecureState secure_state;
    ScopedUserSecureFactory secure_scope(&secure_state);
    ControllableTransportState transport_state;
    ScopedControllableTransport transport_scope(&transport_state);

    std::unique_ptr<App> app(App::Create(MakeOfflineTestAppOptions()));
    ASSERT_NE(app, nullptr);
    SeedPersistedUser(app.get(), &secure_state, MakeExpiredPersistedUser(),
                      MakeSampleProviderData());

    struct TokenWaiterListener : public IdTokenListener {
      std::atomic<int> calls{0};
      Semaphore token_updated{0};
      void OnIdTokenChanged(Auth* auth) override {
        int n = calls.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n >= 2) {
          token_updated.Post();
        }
      }
    } token_listener;

    std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
    ASSERT_NE(auth, nullptr);
    auth->AddIdTokenListener(&token_listener);

    User user = auth->current_user();
    ASSERT_TRUE(user.is_valid());
    ASSERT_TRUE(transport_state.WaitForSecureTokenStarted(1, 3000));

    Future<std::string> token_future = user.GetToken(/*force_refresh=*/false);
    Future<IdTokenResult> result_future =
        user.GetIdTokenResult(/*force_refresh=*/false);
    EXPECT_EQ(token_future.status(), kFutureStatusPending);
    EXPECT_EQ(result_future.status(), kFutureStatusPending);

    transport_state.EnqueueResponse(ScriptedHttpResponse::OkJson(
        BuildSecureTokenJson(kTestJwtToken, "rotated_refresh_token", 3600)));

    ASSERT_TRUE(token_future.Wait(3000));
    ASSERT_TRUE(result_future.Wait(3000));
    EXPECT_EQ(token_future.error(), kAuthErrorNone);
    EXPECT_EQ(*token_future.result(), kTestJwtToken);
    EXPECT_EQ(result_future.error(), kAuthErrorNone);
    EXPECT_EQ(result_future.result()->token, kTestJwtToken);
    EXPECT_EQ(result_future.result()->sign_in_provider, "password");

    // Exactly one SecureTokenRequest was sent across all coalesced callers.
    EXPECT_EQ(transport_state.SecureTokenStartedCount(), 1);
    EXPECT_TRUE(token_listener.token_updated.TimedWait(3000));
    // Refreshed tokens were persisted back to secure storage.
    EXPECT_TRUE(secure_state.WaitForSaveCountAtLeast(1, 3000));

    auth->RemoveIdTokenListener(&token_listener);
    auth.reset();

    // Recreating Auth against the same store restores the persisted fresh token
    // with zero network RPCs.
    std::unique_ptr<Auth> auth2(Auth::GetAuth(app.get()));
    ASSERT_NE(auth2, nullptr);
    User restored = auth2->current_user();
    ASSERT_TRUE(restored.is_valid());
    Future<std::string> cached_future = restored.GetToken(false);
    ASSERT_TRUE(cached_future.Wait(3000));
    EXPECT_EQ(cached_future.error(), kAuthErrorNone);
    EXPECT_EQ(*cached_future.result(), kTestJwtToken);
    EXPECT_EQ(transport_state.SecureTokenStartedCount(), 1);

    auth2.reset();
    app.reset();
  }

  // Sub-case 2: Offline failure coalescing across startup refresh,
  // IdTokenRefreshThread (ref_count > 0), and concurrent GetToken(false),
  // followed by clean recovery on reconnect.
  {
    InMemoryUserSecureState secure_state;
    ScopedUserSecureFactory secure_scope(&secure_state);
    ControllableTransportState transport_state;
    ScopedControllableTransport transport_scope(&transport_state);

    std::unique_ptr<App> app(App::Create(MakeOfflineTestAppOptions()));
    ASSERT_NE(app, nullptr);
    SeedPersistedUser(app.get(), &secure_state, MakeExpiredPersistedUser(),
                      MakeSampleProviderData());

    struct NoopTokenListener : public IdTokenListener {
      void OnIdTokenChanged(Auth* /*auth*/) override {}
    } token_listener;

    std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
    ASSERT_NE(auth, nullptr);
    // Activates IdTokenRefreshThread (ref_count_ > 0).
    auth->AddIdTokenListener(&token_listener);

    User user = auth->current_user();
    ASSERT_TRUE(user.is_valid());
    ASSERT_TRUE(transport_state.WaitForSecureTokenStarted(1, 3000));
    ASSERT_TRUE(WaitForLastResultPending(
        auth.get(), kInternalFn_GetTokenForRefresher, 3000));

    Future<std::string> offline_future = user.GetToken(/*force_refresh=*/false);
    EXPECT_EQ(offline_future.status(), kFutureStatusPending);

    transport_state.EnqueueResponse(ScriptedHttpResponse::Timeout());
    ASSERT_TRUE(offline_future.Wait(3000));
    EXPECT_EQ(offline_future.error(), kAuthErrorNetworkRequestFailed);
    // Zero failure convoy: startup, refresher, and GetToken(false) shared one
    // single RPC.
    EXPECT_EQ(transport_state.SecureTokenStartedCount(), 1);
    EXPECT_TRUE(auth->current_user().is_valid());

    // Subsequent GetToken(false) after reconnect starts a fresh attempt and
    // succeeds.
    transport_state.EnqueueResponse(ScriptedHttpResponse::OkJson(
        BuildSecureTokenJson(kTestJwtToken, "reconnected_ref", 3600)));
    Future<std::string> online_future = user.GetToken(/*force_refresh=*/false);
    ASSERT_TRUE(online_future.Wait(3000));
    EXPECT_EQ(online_future.error(), kAuthErrorNone);
    EXPECT_EQ(*online_future.result(), kTestJwtToken);
    EXPECT_EQ(transport_state.SecureTokenStartedCount(), 2);

    auth->RemoveIdTokenListener(&token_listener);
    auth.reset();
    app.reset();
  }
  firebase::testing::cppsdk::ConfigReset();
}

TEST(AuthDesktopOfflineTest, StartupRefreshRevokedAccountSignsOutAfterUnblock) {
  const std::vector<std::string> revocation_errors = {
      "TOKEN_EXPIRED",
      "USER_DISABLED",
      "USER_NOT_FOUND",
  };
  for (const std::string& backend_error : revocation_errors) {
    InMemoryUserSecureState secure_state;
    ScopedUserSecureFactory secure_scope(&secure_state);
    ControllableTransportState transport_state;
    ScopedControllableTransport transport_scope(&transport_state);

    std::unique_ptr<App> app(App::Create(MakeOfflineTestAppOptions()));
    ASSERT_NE(app, nullptr);
    SeedPersistedUser(app.get(), &secure_state, MakeExpiredPersistedUser(),
                      MakeSampleProviderData());

    struct SignOutObserver : public AuthStateListener {
      Semaphore signed_out{0};
      void OnAuthStateChanged(Auth* auth) override {
        if (!auth->current_user().is_valid()) {
          signed_out.Post();
        }
      }
    } observer;

    std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
    ASSERT_NE(auth, nullptr);
    auth->AddAuthStateListener(&observer);

    EXPECT_TRUE(auth->current_user().is_valid()) << backend_error;
    ASSERT_TRUE(transport_state.WaitForSecureTokenStarted(1, 3000))
        << backend_error;

    transport_state.EnqueueResponse(
        ScriptedHttpResponse::BackendError(backend_error));
    EXPECT_TRUE(observer.signed_out.TimedWait(3000)) << backend_error;
    EXPECT_FALSE(auth->current_user().is_valid()) << backend_error;

    auth->RemoveAuthStateListener(&observer);
    auth.reset();
    app.reset();
  }
  firebase::testing::cppsdk::ConfigReset();
}

TEST(AuthDesktopOfflineTest,
     SessionGenerationBlocksStaleWritesAndSameUidReLoginSignOut) {
  auto run_case = [](const std::string& new_uid,
                     const ScriptedHttpResponse& stale_session1_response) {
    InMemoryUserSecureState secure_state;
    ScopedUserSecureFactory secure_scope(&secure_state);
    ControllableTransportState transport_state;
    ScopedControllableTransport transport_scope(&transport_state);

    InitializeConfigWithAFake(
        GetUrlForApi(API_KEY, "getOobConfirmationCode"),
        FakeSuccessfulResponse("GetOobConfirmationCodeResponse",
                               "\"email\": \"barrier@test.com\""));

    std::unique_ptr<App> app(App::Create(MakeOfflineTestAppOptions()));
    ASSERT_NE(app, nullptr);
    SeedPersistedUser(app.get(), &secure_state,
                      MakeExpiredPersistedUser("uid_user_a", "a@test.com",
                                               "expired_session1", "ref_s1"),
                      MakeSampleProviderData());

    std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
    ASSERT_NE(auth, nullptr);
    ASSERT_TRUE(auth->current_user().is_valid());
    EXPECT_EQ(auth->current_user().uid(), "uid_user_a");

    // Session 1's background refresh is now blocked in flight on scheduler_.
    ASSERT_TRUE(transport_state.WaitForSecureTokenStarted(1, 3000));

    // Sign out session 1 and establish session 2 (same or different UID) while
    // session 1's refresh RPC is still in flight.
    auth->SignOut();
    EXPECT_FALSE(auth->current_user().is_valid());
    {
      UserData session2_user =
          MakeExpiredPersistedUser(new_uid, "relogin@test.com",
                                   "session2_fresh_token", "session2_refresh");
      session2_user.access_token_expiration_date = std::time(nullptr) + 3600;
      UserView::ResetUser(AuthDesktopTest::GetAuthDataForTest(auth.get()),
                          session2_user);
    }
    ASSERT_TRUE(auth->current_user().is_valid());
    EXPECT_EQ(auth->current_user().uid(), new_uid);

    // Release session 1's stale response and flush scheduler_ via a FIFO RPC.
    transport_state.EnqueueResponse(stale_session1_response);
    ASSERT_TRUE(transport_state.WaitForSecureTokenCompleted(1, 3000));
    Future<void> barrier = auth->SendPasswordResetEmail("barrier@test.com");
    ASSERT_TRUE(barrier.Wait(3000));
    EXPECT_EQ(barrier.error(), kAuthErrorNone);

    // Session 1's stale response must never overwrite or sign out session 2.
    EXPECT_TRUE(auth->current_user().is_valid());
    EXPECT_EQ(auth->current_user().uid(), new_uid);
    Future<std::string> tok = auth->current_user().GetToken(false);
    ASSERT_TRUE(tok.Wait(3000));
    EXPECT_EQ(tok.error(), kAuthErrorNone);
    EXPECT_EQ(*tok.result(), "session2_fresh_token");

    auth.reset();
    app.reset();
    firebase::testing::cppsdk::ConfigReset();
  };

  // Same UID re-login with stale 200 OK write.
  run_case("uid_user_a", ScriptedHttpResponse::OkJson(BuildSecureTokenJson(
                             "stale_session1_token", "stale_ref", 3600)));
  // Same UID re-login with stale USER_DISABLED revocation.
  run_case("uid_user_a", ScriptedHttpResponse::BackendError("USER_DISABLED"));
  // Different UID login with stale USER_DISABLED revocation.
  run_case("uid_user_b", ScriptedHttpResponse::BackendError("USER_DISABLED"));
}

TEST(AuthDesktopOfflineTest,
     DestroyingAuthCancelsHangingRefreshAndActiveRefresherWithoutDeadlock) {
  InMemoryUserSecureState secure_state;
  ScopedUserSecureFactory secure_scope(&secure_state);
  ControllableTransportState transport_state;
  ScopedControllableTransport transport_scope(&transport_state);

  std::unique_ptr<App> app(App::Create(MakeOfflineTestAppOptions()));
  ASSERT_NE(app, nullptr);
  SeedPersistedUser(app.get(), &secure_state, MakeExpiredPersistedUser(),
                    MakeSampleProviderData());

  struct FindAuthListener : public AuthStateListener, public IdTokenListener {
    explicit FindAuthListener(App* app_ptr) : app(app_ptr) {}
    void OnAuthStateChanged(Auth* /*auth*/) override {
      (void)AuthDesktopTest::FindAuthForTest(app);
    }
    void OnIdTokenChanged(Auth* /*auth*/) override {
      (void)AuthDesktopTest::FindAuthForTest(app);
    }
    App* app;
  } listener(app.get());

  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  ASSERT_NE(auth, nullptr);
  auth->AddAuthStateListener(&listener);
  // Activates IdTokenRefreshThread (ref_count_ > 0).
  auth->AddIdTokenListener(&listener);

  ASSERT_TRUE(auth->current_user().is_valid());
  ASSERT_TRUE(transport_state.WaitForSecureTokenStarted(1, 3000));
  ASSERT_TRUE(WaitForLastResultPending(auth.get(),
                                       kInternalFn_GetTokenForRefresher, 3000));

  const auto destroy_start = std::chrono::steady_clock::now();
  auth.reset();
  const int64_t destroy_ms = ElapsedMs(destroy_start);

  EXPECT_LT(destroy_ms, 1000);
  EXPECT_GE(transport_state.CanceledCount(), 1);

  app.reset();
  firebase::testing::cppsdk::ConfigReset();
}

TEST(AuthDesktopOfflineTest, DestroyingAuthCancelsBlockedAppCheckWait) {
  InMemoryUserSecureState secure_state;
  ScopedUserSecureFactory secure_scope(&secure_state);
  ControllableTransportState transport_state;
  ScopedControllableTransport transport_scope(&transport_state);

  std::unique_ptr<App> app(App::Create(MakeOfflineTestAppOptions()));
  ASSERT_NE(app, nullptr);
  SeedPersistedUser(app.get(), &secure_state, MakeExpiredPersistedUser(),
                    MakeSampleProviderData());

  struct HangingAppCheck {
    ReferenceCountedFutureImpl futures{1};
    Semaphore requested{0};
    SafeFutureHandle<std::string> pending_handle;
  } app_check_state;
  static std::atomic<HangingAppCheck*> g_hanging_app_check{nullptr};
  g_hanging_app_check.store(&app_check_state, std::memory_order_release);

  app->function_registry()->RegisterFunction(
      ::firebase::internal::FnAppCheckGetTokenAsync,
      [](App* /*app*/, void* /*args*/, void* out) -> bool {
        auto* state = g_hanging_app_check.load(std::memory_order_acquire);
        if (!state || !out) {
          return false;
        }
        state->pending_handle = state->futures.SafeAlloc<std::string>(0);
        *static_cast<Future<std::string>*>(out) =
            MakeFuture(&state->futures, state->pending_handle);
        state->requested.Post();
        return true;
      });

  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  ASSERT_NE(auth, nullptr);
  ASSERT_TRUE(auth->current_user().is_valid());
  // Wait until SecureTokenRequest enters AuthRequest's App Check wait.
  ASSERT_TRUE(app_check_state.requested.TimedWait(3000));

  const auto destroy_start = std::chrono::steady_clock::now();
  auth.reset();
  const int64_t destroy_ms = ElapsedMs(destroy_start);

  // Must abort the 10-second App Check wait immediately on teardown.
  EXPECT_LT(destroy_ms, 1000);
  // Transport should never have been reached while shutting down.
  EXPECT_EQ(transport_state.SecureTokenStartedCount(), 0);

  app->function_registry()->UnregisterFunction(
      ::firebase::internal::FnAppCheckGetTokenAsync);
  app_check_state.futures.CompleteWithResult(app_check_state.pending_handle, 0,
                                             "", std::string());
  g_hanging_app_check.store(nullptr, std::memory_order_release);
  app.reset();
  firebase::testing::cppsdk::ConfigReset();
}

TEST(AuthDesktopOfflineTest, ConcurrentAuthAndAppDestructionSerializesCleanly) {
  for (int i = 0; i < 20; ++i) {
    InMemoryUserSecureState secure_state;
    ScopedUserSecureFactory secure_scope(&secure_state);
    ControllableTransportState transport_state;
    ScopedControllableTransport transport_scope(&transport_state);

    const std::string app_name = "concurrent_teardown_" + std::to_string(i);
    std::unique_ptr<App> app(
        App::Create(MakeOfflineTestAppOptions(), app_name.c_str()));
    ASSERT_NE(app, nullptr);
    SeedPersistedUser(app.get(), &secure_state, MakeExpiredPersistedUser(),
                      MakeSampleProviderData());

    std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
    ASSERT_NE(auth, nullptr);
    if (i % 2 == 0) {
      ASSERT_TRUE(auth->current_user().is_valid());
      ASSERT_TRUE(transport_state.WaitForSecureTokenStarted(1, 3000));
    }
    Auth* raw_auth = auth.release();
    App* raw_app = app.release();

    std::mutex barrier_mutex;
    std::condition_variable barrier_cv;
    int ready = 0;
    bool go = false;

    auto wait_start = [&]() {
      std::unique_lock<std::mutex> lock(barrier_mutex);
      ++ready;
      barrier_cv.notify_all();
      barrier_cv.wait(lock, [&]() { return go; });
    };

    std::thread auth_deleter([&]() {
      wait_start();
      delete raw_auth;
    });
    std::thread app_deleter([&]() {
      wait_start();
      delete raw_app;
    });

    {
      std::unique_lock<std::mutex> lock(barrier_mutex);
      barrier_cv.wait(lock, [&]() { return ready == 2; });
      go = true;
    }
    barrier_cv.notify_all();

    auth_deleter.join();
    app_deleter.join();
  }
  firebase::testing::cppsdk::ConfigReset();
}

TEST(AuthDesktopOfflineTest,
     AuthResponseMapsTransportErrorsMidBodyDropsAndCancellation) {
  // Timeout (HTTP 408) -> kAuthErrorNetworkRequestFailed.
  {
    AuthResponse resp;
    resp.set_status(rest::util::HttpRequestTimeout);
    resp.set_sdk_error_code(28);  // CURLE_OPERATION_TIMEDOUT
    resp.MarkFailed();
    EXPECT_FALSE(resp.IsSuccessful());
    EXPECT_EQ(resp.error_code(), kAuthErrorNetworkRequestFailed);
  }

  // Connect failure (HTTP 0 + non-zero sdk_error_code) ->
  // kAuthErrorNetworkRequestFailed.
  {
    AuthResponse resp;
    resp.set_status(rest::util::HttpInvalid);
    resp.set_sdk_error_code(7);  // CURLE_COULDNT_CONNECT
    resp.MarkCompleted();
    EXPECT_FALSE(resp.IsSuccessful());
    EXPECT_EQ(resp.error_code(), kAuthErrorNetworkRequestFailed);
  }

  // Mid-body drop after HTTP 200 (CURLE_PARTIAL_FILE) ->
  // kAuthErrorNetworkRequestFailed, NOT success.
  {
    AuthResponse resp;
    resp.set_status(rest::util::HttpSuccess);
    resp.set_sdk_error_code(18);  // CURLE_PARTIAL_FILE
    resp.MarkCompleted();
    EXPECT_FALSE(resp.IsSuccessful());
    EXPECT_EQ(resp.error_code(), kAuthErrorNetworkRequestFailed);
  }

  // Genuine cancellation (!body_completed && HttpNoContent && sdk_error == 0)
  // -> kAuthErrorCancelled with non-empty description.
  {
    AuthResponse resp;
    resp.set_status(rest::util::HttpNoContent);
    resp.MarkFailed();
    EXPECT_FALSE(resp.IsSuccessful());
    EXPECT_EQ(resp.error_code(), kAuthErrorCancelled);
    EXPECT_STRNE(GetAuthErrorMessage(kAuthErrorCancelled), "");
  }

  // Server HTTP 204 (body_completed == true) must NOT map to cancelled.
  {
    AuthResponse resp;
    resp.set_status(rest::util::HttpNoContent);
    resp.MarkCompleted();
    EXPECT_FALSE(resp.IsSuccessful());
    EXPECT_EQ(resp.error_code(), kAuthErrorFailure);
  }

  // Setup failure (HttpNoContent + non-zero sdk_error_code) maps to network
  // error rather than cancelled.
  {
    AuthResponse resp;
    resp.set_status(rest::util::HttpNoContent);
    resp.set_sdk_error_code(3);  // CURLE_URL_MALFORMAT
    resp.MarkFailed();
    EXPECT_FALSE(resp.IsSuccessful());
    EXPECT_EQ(resp.error_code(), kAuthErrorNetworkRequestFailed);
  }

  // Empty HTTP 503 with no error payload -> kAuthErrorFailure and empty
  // error_message without crashing on null application_data_.
  {
    AuthResponse resp;
    resp.set_status(503);
    resp.MarkCompleted();
    EXPECT_FALSE(resp.IsSuccessful());
    EXPECT_EQ(resp.error_code(), kAuthErrorFailure);
    EXPECT_TRUE(resp.error_message().empty());
  }

  // Uncompleted HTTP 503 (neither MarkCompleted nor MarkFailed called, so
  // application_data_ == nullptr) -> kAuthErrorFailure without crashing.
  {
    AuthResponse resp;
    resp.set_status(503);
    EXPECT_FALSE(resp.IsSuccessful());
    EXPECT_EQ(resp.error_code(), kAuthErrorFailure);
    EXPECT_TRUE(resp.error_message().empty());
  }

  // Normal HTTP 200 with sdk_error_code == 0 -> success.
  {
    AuthResponse resp;
    resp.set_status(rest::util::HttpSuccess);
    resp.MarkCompleted();
    EXPECT_TRUE(resp.IsSuccessful());
    EXPECT_EQ(resp.error_code(), kAuthErrorNone);
  }
}

TEST(AuthDesktopOfflineTest,
     IdTokenRefreshThreadRecoversExpiredPersistedTokenAndClampsLargeExpiry) {
  // Verify ComputeRefreshWaitMs clamping and overflow safety directly.
  const std::time_t now = 1700000000;
  EXPECT_EQ(ComputeRefreshWaitMs(now - 60, now), 0);
  EXPECT_EQ(ComputeRefreshWaitMs(now, now), 0);
  EXPECT_EQ(ComputeRefreshWaitMs(now + kTokenRefreshLeadSeconds, now), 0);
  EXPECT_EQ(ComputeRefreshWaitMs(now + kTokenRefreshLeadSeconds + 120, now),
            120 * 1000);
  EXPECT_EQ(ComputeRefreshWaitMs(std::numeric_limits<std::time_t>::max(), now),
            kMsPerTokenRefresh);
  EXPECT_GT(ComputeRefreshWaitMs(std::numeric_limits<std::time_t>::max(), now),
            0);

  // Verify IdTokenRefreshThread backs off after an initial offline timeout and
  // automatically recovers once connectivity returns without tight spinning.
  ScopedTokenRefreshBackoff backoff_scope(/*min_ms=*/50, /*max_ms=*/200);
  InMemoryUserSecureState secure_state;
  ScopedUserSecureFactory secure_scope(&secure_state);
  ControllableTransportState transport_state;
  ScopedControllableTransport transport_scope(&transport_state);

  std::unique_ptr<App> app(App::Create(MakeOfflineTestAppOptions()));
  ASSERT_NE(app, nullptr);
  SeedPersistedUser(app.get(), &secure_state, MakeExpiredPersistedUser(),
                    MakeSampleProviderData());

  struct RecoveryListener : public IdTokenListener {
    Semaphore recovered{0};
    std::atomic<int> calls{0};
    void OnIdTokenChanged(Auth* /*auth*/) override {
      if (calls.fetch_add(1, std::memory_order_acq_rel) + 1 >= 2) {
        recovered.Post();
      }
    }
  } listener;

  std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
  ASSERT_NE(auth, nullptr);
  auth->AddIdTokenListener(&listener);

  ASSERT_TRUE(auth->current_user().is_valid());
  ASSERT_TRUE(transport_state.WaitForSecureTokenStarted(1, 3000));
  ASSERT_TRUE(WaitForLastResultPending(auth.get(),
                                       kInternalFn_GetTokenForRefresher, 3000));

  // Fail attempt 1 and verify IdTokenRefreshThread honors exponential backoff
  // before issuing attempt 2, then allow attempt 2 to recover.
  const auto fail_start = std::chrono::steady_clock::now();
  transport_state.EnqueueResponse(ScriptedHttpResponse::Timeout());
  ASSERT_TRUE(transport_state.WaitForSecureTokenStarted(2, 3000));
  EXPECT_GE(ElapsedMs(fail_start), 30);
  transport_state.EnqueueResponse(ScriptedHttpResponse::OkJson(
      BuildSecureTokenJson(kTestJwtToken, "recovered_refresh_token", 3600)));
  ASSERT_TRUE(listener.recovered.TimedWait(3000));

  Future<std::string> token_future = auth->current_user().GetToken(false);
  ASSERT_TRUE(token_future.Wait(3000));
  EXPECT_EQ(token_future.error(), kAuthErrorNone);
  EXPECT_EQ(*token_future.result(), kTestJwtToken);
  EXPECT_EQ(transport_state.SecureTokenStartedCount(), 2);

  auth->RemoveIdTokenListener(&listener);
  auth.reset();
  app.reset();
  firebase::testing::cppsdk::ConfigReset();
}

}  // namespace auth
}  // namespace firebase
