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
#include <cstddef>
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
#include "app/src/semaphore.h"
#include "app/tests/include/firebase/app_for_testing.h"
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
  mock_user.access_token_expiration_date = 12345;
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

struct RecordedRequest {
  std::string url;
  std::string post_fields;
  std::map<std::string, std::string> header;
};

struct RecordedRequestLog {
  std::mutex mutex;
  std::vector<RecordedRequest> requests;

  std::vector<RecordedRequest> Snapshot() {
    std::lock_guard<std::mutex> lock(mutex);
    return requests;
  }
};

std::atomic<RecordedRequestLog*> g_active_recording_log{nullptr};

class RecordingTransport : public rest::TransportMock {
 public:
  void PerformInternal(
      rest::Request* request, rest::Response* response,
      flatbuffers::unique_ptr<rest::Controller>* controller_out) override {
    RecordedRequestLog* log =
        g_active_recording_log.load(std::memory_order_acquire);
    if (log != nullptr) {
      std::lock_guard<std::mutex> lock(log->mutex);
      log->requests.push_back(RecordedRequest{request->options().url,
                                              request->options().post_fields,
                                              request->options().header});
    }
    rest::TransportMock::PerformInternal(request, response, controller_out);
  }
};

}  // namespace

class AuthDesktopTest : public ::testing::Test {
 protected:
  void SetUp() override {
    g_active_recording_log.store(nullptr, std::memory_order_release);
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
    g_active_recording_log.store(nullptr, std::memory_order_release);
    rest::SetTransportBuilder([]() -> flatbuffers::unique_ptr<rest::Transport> {
      return flatbuffers::unique_ptr<rest::Transport>(
          new rest::TransportMock());
    });
    // cppsdk needs to be the last thing torn down, because the mocks are still
    // needed for parts of the firebase destructors.
    firebase::testing::cppsdk::ConfigReset();
  }

  RecordedRequestLog* InstallRecordingTransport() {
    g_active_recording_log.store(&recording_log_, std::memory_order_release);
    rest::SetTransportBuilder([]() -> flatbuffers::unique_ptr<rest::Transport> {
      return flatbuffers::unique_ptr<rest::Transport>(new RecordingTransport());
    });
    return &recording_log_;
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
  RecordedRequestLog recording_log_;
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
      GetAccountInfo(auth_data, "fake_access_token");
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

TEST_F(AuthDesktopTest, TestSendSignInLinkToEmailAndLastResult) {
  auto log = InstallRecordingTransport();
  InitializeConfigWithAFake(
      GetUrlForApi(API_KEY, "getOobConfirmationCode"),
      FakeSuccessfulResponse("GetOobConfirmationCodeResponse",
                             "\"email\": \"player@example.com\""));

  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  firebase_auth_->set_language_code("ja-JP");
  ActionCodeSettings settings;
  settings.url = "https://example.com/finishSignIn";
  settings.handle_code_in_app = true;
  settings.ios_bundle_id = "com.example.ios";
  settings.android_package_name = "com.example.android";
  settings.android_install_if_not_available = true;
  settings.android_minimum_version = "12";
  settings.link_domain = "auth.example.com";

  Future<void> future =
      firebase_auth_->SendSignInLinkToEmail("player@example.com", settings);
  WaitForFuture(future);

  Future<void> last_result = firebase_auth_->SendSignInLinkToEmailLastResult();
  EXPECT_EQ(kFutureStatusComplete, last_result.status());
  EXPECT_EQ(kAuthErrorNone, last_result.error());

  const auto recorded = log->Snapshot();
  ASSERT_EQ(1U, recorded.size());
  EXPECT_EQ(GetUrlForApi(API_KEY, "getOobConfirmationCode"), recorded[0].url);
  EXPECT_NE(std::string::npos,
            recorded[0].post_fields.find("\"requestType\": \"EMAIL_SIGNIN\""));
  EXPECT_NE(std::string::npos,
            recorded[0].post_fields.find("\"email\": \"player@example.com\""));
  EXPECT_NE(std::string::npos,
            recorded[0].post_fields.find(
                "\"continueUrl\": \"https://example.com/finishSignIn\""));
  EXPECT_NE(std::string::npos,
            recorded[0].post_fields.find("\"canHandleCodeInApp\": true"));
  EXPECT_NE(std::string::npos, recorded[0].post_fields.find(
                                   "\"iOSBundleId\": \"com.example.ios\""));
  EXPECT_NE(std::string::npos,
            recorded[0].post_fields.find(
                "\"androidPackageName\": \"com.example.android\""));
  EXPECT_NE(std::string::npos,
            recorded[0].post_fields.find("\"androidInstallApp\": true"));
  EXPECT_NE(std::string::npos,
            recorded[0].post_fields.find("\"androidMinimumVersion\": \"12\""));
  EXPECT_NE(std::string::npos, recorded[0].post_fields.find(
                                   "\"linkDomain\": \"auth.example.com\""));
  auto locale_it = recorded[0].header.find("X-Firebase-Locale");
  ASSERT_NE(recorded[0].header.end(), locale_it);
  EXPECT_EQ("ja-JP", locale_it->second);
}

TEST_F(AuthDesktopTest, TestSendSignInLinkToEmailValidationErrors) {
  auto log = InstallRecordingTransport();
  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  ActionCodeSettings valid;
  valid.url = "https://example.com/finish";
  valid.handle_code_in_app = true;

  // Null and empty email.
  WaitForFuture(firebase_auth_->SendSignInLinkToEmail(nullptr, valid),
                kAuthErrorMissingEmail);
  WaitForFuture(firebase_auth_->SendSignInLinkToEmail("", valid),
                kAuthErrorMissingEmail);

  // Empty URL.
  ActionCodeSettings empty_url = valid;
  empty_url.url = "";
  WaitForFuture(
      firebase_auth_->SendSignInLinkToEmail("user@example.com", empty_url),
      kAuthErrorMissingContinueUri);

  // Invalid URL syntax.
  ActionCodeSettings bad_url = valid;
  bad_url.url = "not-a-valid-url";
  WaitForFuture(
      firebase_auth_->SendSignInLinkToEmail("user@example.com", bad_url),
      kAuthErrorInvalidContinueUri);

  // handle_code_in_app == false.
  ActionCodeSettings no_in_app = valid;
  no_in_app.handle_code_in_app = false;
  WaitForFuture(
      firebase_auth_->SendSignInLinkToEmail("user@example.com", no_in_app),
      kAuthErrorFailure);

  // Android install flag without package name.
  ActionCodeSettings android_install_no_pkg = valid;
  android_install_no_pkg.android_install_if_not_available = true;
  WaitForFuture(firebase_auth_->SendSignInLinkToEmail("user@example.com",
                                                      android_install_no_pkg),
                kAuthErrorFailure);

  // Android minimum version without package name.
  ActionCodeSettings android_ver_no_pkg = valid;
  android_ver_no_pkg.android_minimum_version = "10";
  WaitForFuture(firebase_auth_->SendSignInLinkToEmail("user@example.com",
                                                      android_ver_no_pkg),
                kAuthErrorFailure);

  // Client-side validation must prevent any RPC from being sent.
  EXPECT_TRUE(log->Snapshot().empty());
}

TEST_F(AuthDesktopTest, TestSendSignInLinkToEmailBackendErrors) {
  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  ActionCodeSettings settings;
  settings.url = "https://unapproved.example.com/finish";
  settings.handle_code_in_app = true;

  InitializeConfigWithAFake(
      GetUrlForApi(API_KEY, "getOobConfirmationCode"),
      CreateErrorHttpResponse("UNAUTHORIZED_DOMAIN : Domain not whitelisted"));
  WaitForFuture(
      firebase_auth_->SendSignInLinkToEmail("user@example.com", settings),
      kAuthErrorUnauthorizedDomain);

  InitializeConfigWithAFake(
      GetUrlForApi(API_KEY, "getOobConfirmationCode"),
      CreateErrorHttpResponse("INVALID_HOSTING_LINK_DOMAIN"));
  WaitForFuture(
      firebase_auth_->SendSignInLinkToEmail("user@example.com", settings),
      kAuthErrorInvalidLinkDomain);
}

TEST_F(AuthDesktopTest, TestIsSignInWithEmailLink) {
  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  EXPECT_TRUE(firebase_auth_->IsSignInWithEmailLink(
      "https://proj.firebaseapp.com/__/auth/action?apiKey=K&mode=signIn"
      "&oobCode=CODE123"));
  EXPECT_TRUE(firebase_auth_->IsSignInWithEmailLink(
      "https://wrap.page.link/?link=https%3A%2F%2Fproj.firebaseapp.com%2F__"
      "%2Fauth%2Faction%3FapiKey%3DK%26mode%3DsignIn%26oobCode%3DCODE123"));

  EXPECT_FALSE(firebase_auth_->IsSignInWithEmailLink(nullptr));
  EXPECT_FALSE(firebase_auth_->IsSignInWithEmailLink(""));
  EXPECT_FALSE(firebase_auth_->IsSignInWithEmailLink(
      "https://proj.firebaseapp.com/__/auth/action?apiKey=K&mode=resetPassword"
      "&oobCode=CODE123"));
  EXPECT_FALSE(firebase_auth_->IsSignInWithEmailLink(
      "https://proj.firebaseapp.com/__/auth/action?apiKey=K&mode=signIn"));
}

TEST_F(AuthDesktopTest, TestSignInWithEmailLinkAndLastResult) {
  auto log = InstallRecordingTransport();
  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "emailLinkSignin")] =
      FakeSuccessfulResponse("EmailLinkSigninResponse",
                             "\"localId\": \"localid123\","
                             "\"email\": \"testsignin@example.com\","
                             "\"idToken\": \"idtoken123\","
                             "\"refreshToken\": \"refreshtoken123\","
                             "\"expiresIn\": \"3600\","
                             "\"isNewUser\": true");
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = CreateGetAccountInfoFake();
  InitializeConfigWithFakes(fakes);

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);

  const char* const wrapped_link =
      "https://wrap.example.com/?link="
      "https%3A%2F%2Fproj.firebaseapp.com%2F__%2Fauth%2Faction"
      "%3FapiKey%3DMyKey%26mode%3DsignIn%26oobCode%3Doob%2Bcode%2F1";
  AuthResult result = WaitForFuture(firebase_auth_->SignInWithEmailLink(
      "testsignin@example.com", wrapped_link));
  EXPECT_FALSE(result.user.is_anonymous());
  VerifyUser(result.user);
  EXPECT_EQ("password", result.additional_user_info.provider_id);

  Future<AuthResult> last_result =
      firebase_auth_->SignInWithEmailLinkLastResult();
  EXPECT_EQ(kFutureStatusComplete, last_result.status());
  EXPECT_EQ(kAuthErrorNone, last_result.error());

  const auto recorded = log->Snapshot();
  ASSERT_GE(recorded.size(), 1U);
  EXPECT_EQ(GetUrlForApi(API_KEY, "emailLinkSignin"), recorded[0].url);
  EXPECT_NE(std::string::npos, recorded[0].post_fields.find(
                                   "\"email\": \"testsignin@example.com\""));
  EXPECT_NE(std::string::npos,
            recorded[0].post_fields.find("\"oobCode\": \"oob+code/1\""));
  EXPECT_EQ(std::string::npos, recorded[0].post_fields.find("\"idToken\""));
}

TEST_F(AuthDesktopTest, TestSignInWithEmailLinkValidationAndBackendErrors) {
  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  const char* const valid_link =
      "https://proj.firebaseapp.com/__/auth/action?apiKey=K&mode=signIn"
      "&oobCode=CODE123";

  WaitForFuture(firebase_auth_->SignInWithEmailLink(nullptr, valid_link),
                kAuthErrorMissingEmail);
  WaitForFuture(firebase_auth_->SignInWithEmailLink("", valid_link),
                kAuthErrorMissingEmail);
  WaitForFuture(
      firebase_auth_->SignInWithEmailLink("user@example.com", nullptr),
      kAuthErrorInvalidActionCode);
  WaitForFuture(firebase_auth_->SignInWithEmailLink("user@example.com", ""),
                kAuthErrorInvalidActionCode);
  WaitForFuture(firebase_auth_->SignInWithEmailLink("user@example.com",
                                                    "https://example.com/bad"),
                kAuthErrorInvalidActionCode);

  InitializeConfigWithAFake(GetUrlForApi(API_KEY, "emailLinkSignin"),
                            CreateErrorHttpResponse("EXPIRED_OOB_CODE"));
  WaitForFuture(
      firebase_auth_->SignInWithEmailLink("user@example.com", valid_link),
      kAuthErrorExpiredActionCode);

  InitializeConfigWithAFake(GetUrlForApi(API_KEY, "emailLinkSignin"),
                            CreateErrorHttpResponse("INVALID_OOB_CODE"));
  WaitForFuture(
      firebase_auth_->SignInWithEmailLink("user@example.com", valid_link),
      kAuthErrorInvalidActionCode);
}

TEST_F(AuthDesktopTest, TestSignInWithCredentialEmailLinkAndInvalidCopy) {
  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "emailLinkSignin")] =
      FakeSuccessfulResponse("EmailLinkSigninResponse",
                             "\"localId\": \"localid123\","
                             "\"email\": \"testsignin@example.com\","
                             "\"idToken\": \"idtoken123\","
                             "\"refreshToken\": \"refreshtoken123\","
                             "\"expiresIn\": \"3600\"");
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = CreateGetAccountInfoFake();
  InitializeConfigWithFakes(fakes);

  // Error preservation across copy construction, assignment, and self-assign.
  Credential missing_email_cred = EmailAuthProvider::GetCredentialWithLink(
      "", "https://e.com/?mode=signIn&oobCode=C&apiKey=K");
  EXPECT_FALSE(missing_email_cred.is_valid());
  Credential missing_email_copy(missing_email_cred);
  Credential assigned_cred;
  assigned_cred = missing_email_copy;
  Credential* self_ptr = &assigned_cred;
  assigned_cred = *self_ptr;
  WaitForFuture(firebase_auth_->SignInWithCredential(assigned_cred),
                kAuthErrorMissingEmail);
  WaitForFuture(
      firebase_auth_->SignInAndRetrieveDataWithCredential(assigned_cred),
      kAuthErrorMissingEmail);

  Credential bad_link_cred = EmailAuthProvider::GetCredentialWithLink(
      "testsignin@example.com", "https://e.com/notalink");
  Credential bad_link_assigned;
  bad_link_assigned = bad_link_cred;
  WaitForFuture(
      firebase_auth_->SignInAndRetrieveDataWithCredential(bad_link_assigned),
      kAuthErrorInvalidActionCode);

  Credential default_invalid_cred;
  WaitForFuture(firebase_auth_->SignInWithCredential(default_invalid_cred),
                kAuthErrorInvalidCredential);
  WaitForFuture(
      firebase_auth_->SignInAndRetrieveDataWithCredential(default_invalid_cred),
      kAuthErrorInvalidCredential);

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);

  Credential valid_cred = EmailAuthProvider::GetCredentialWithLink(
      "testsignin@example.com",
      "https://proj.firebaseapp.com/__/auth/action?apiKey=K&mode=signIn"
      "&oobCode=CODE123");
  ASSERT_TRUE(valid_cred.is_valid());
  EXPECT_EQ("password", valid_cred.provider());
  AuthResult result = WaitForFuture(
      firebase_auth_->SignInAndRetrieveDataWithCredential(valid_cred));
  EXPECT_EQ("password", result.additional_user_info.provider_id);
  VerifyUser(result.user);
}

TEST_F(AuthDesktopTest,
       TestLinkAnonymousUserWithEmailLinkPersistsAndReloadsNonAnonymous) {
  auto log = InstallRecordingTransport();

  // 1. Sign in anonymously.
  FakeSetT anon_fakes;
  anon_fakes[GetUrlForApi(API_KEY, "signupNewUser")] =
      FakeSuccessfulResponse("SignupNewUserResponse",
                             "\"idToken\": \"anon_token_1\","
                             "\"refreshToken\": \"anon_refresh_1\","
                             "\"expiresIn\": \"3600\","
                             "\"localId\": \"anon_uid_1\"");
  anon_fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = FakeSuccessfulResponse(
      "GetAccountInfoResponse", "\"users\": [{\"localId\": \"anon_uid_1\"}]");
  InitializeConfigWithFakes(anon_fakes);

  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(2);
  AuthResult anon_result = WaitForFuture(firebase_auth_->SignInAnonymously());
  ASSERT_TRUE(anon_result.user.is_valid());
  ASSERT_TRUE(anon_result.user.is_anonymous());
  id_token_listener.VerifyAndReset();
  auth_state_listener.VerifyAndReset();

  // 2. Link with email link credential returning a NEW idToken.
  // Passwordless email-link account has NO passwordHash, only providerUserInfo.
  const std::string linked_account_info =
      FakeSuccessfulResponse("GetAccountInfoResponse",
                             "\"users\": [{"
                             "  \"localId\": \"anon_uid_1\","
                             "  \"email\": \"linked@example.com\","
                             "  \"emailVerified\": true,"
                             "  \"providerUserInfo\": [{"
                             "    \"federatedId\": \"linked@example.com\","
                             "    \"email\": \"linked@example.com\","
                             "    \"providerId\": \"password\""
                             "  }]"
                             "}]");
  FakeSetT link_fakes;
  link_fakes[GetUrlForApi(API_KEY, "emailLinkSignin")] =
      FakeSuccessfulResponse("EmailLinkSigninResponse",
                             "\"localId\": \"anon_uid_1\","
                             "\"email\": \"linked@example.com\","
                             "\"idToken\": \"linked_token_2\","
                             "\"refreshToken\": \"linked_refresh_2\","
                             "\"expiresIn\": \"3600\"");
  link_fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = linked_account_info;
  InitializeConfigWithFakes(link_fakes);

  // IdTokenListener must fire exactly once (no double-fire when token changes).
  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(0);

  Credential link_cred = EmailAuthProvider::GetCredentialWithLink(
      "linked@example.com",
      "https://proj.firebaseapp.com/__/auth/action?apiKey=K&mode=signIn"
      "&oobCode=LINK_OOB_1");
  User current = firebase_auth_->current_user();
  AuthResult linked = WaitForFuture(current.LinkWithCredential(link_cred));
  EXPECT_FALSE(linked.user.is_anonymous());
  EXPECT_EQ("linked@example.com", linked.user.email());
  EXPECT_EQ("password", linked.additional_user_info.provider_id);
  id_token_listener.VerifyAndReset();
  auth_state_listener.VerifyAndReset();

  // Verify emailLinkSignin carried the current user's idToken.
  bool saw_link_request = false;
  for (const auto& req : log->Snapshot()) {
    if (req.url == GetUrlForApi(API_KEY, "emailLinkSignin")) {
      saw_link_request = true;
      EXPECT_NE(std::string::npos,
                req.post_fields.find("\"idToken\": \"anon_token_1\""));
      EXPECT_NE(std::string::npos,
                req.post_fields.find("\"oobCode\": \"LINK_OOB_1\""));
    }
  }
  EXPECT_TRUE(saw_link_request);

  // 3. Reload the passwordless account and verify is_anonymous() stays false.
  WaitForFuture(firebase_auth_->current_user().Reload());
  EXPECT_FALSE(firebase_auth_->current_user().is_anonymous());

  // 4. Linking a second time when provider is already linked fails.
  WaitForFuture(firebase_auth_->current_user().LinkWithCredential(link_cred),
                kAuthErrorProviderAlreadyLinked);

  // 5. Invalid credentials fail cleanly on LinkWithCredential.
  Credential bad_cred =
      EmailAuthProvider::GetCredentialWithLink("linked@example.com", "bad");
  WaitForFuture(firebase_auth_->current_user().LinkWithCredential(bad_cred),
                kAuthErrorInvalidActionCode);
  WaitForFuture(firebase_auth_->current_user().LinkWithCredential(Credential()),
                kAuthErrorInvalidCredential);
}

TEST_F(AuthDesktopTest,
       TestLinkAnonymousUserWithEmailLinkSameTokenFiresIdTokenListenerOnce) {
  FakeSetT anon_fakes;
  anon_fakes[GetUrlForApi(API_KEY, "signupNewUser")] =
      FakeSuccessfulResponse("SignupNewUserResponse",
                             "\"idToken\": \"same_token_1\","
                             "\"refreshToken\": \"anon_refresh_1\","
                             "\"expiresIn\": \"3600\","
                             "\"localId\": \"anon_uid_2\"");
  anon_fakes[GetUrlForApi(API_KEY, "getAccountInfo")] = FakeSuccessfulResponse(
      "GetAccountInfoResponse", "\"users\": [{\"localId\": \"anon_uid_2\"}]");
  InitializeConfigWithFakes(anon_fakes);
  WaitForFuture(firebase_auth_->SignInAnonymously());
  id_token_listener.VerifyAndReset();
  auth_state_listener.VerifyAndReset();

  FakeSetT link_fakes;
  link_fakes[GetUrlForApi(API_KEY, "emailLinkSignin")] =
      FakeSuccessfulResponse("EmailLinkSigninResponse",
                             "\"localId\": \"anon_uid_2\","
                             "\"email\": \"same@example.com\","
                             "\"idToken\": \"same_token_1\","
                             "\"refreshToken\": \"linked_refresh_2\","
                             "\"expiresIn\": \"3600\"");
  link_fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
      FakeSuccessfulResponse("GetAccountInfoResponse",
                             "\"users\": [{"
                             "  \"localId\": \"anon_uid_2\","
                             "  \"email\": \"same@example.com\","
                             "  \"providerUserInfo\": [{"
                             "    \"providerId\": \"password\""
                             "  }]"
                             "}]");
  InitializeConfigWithFakes(link_fakes);

  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(0);
  Credential link_cred = EmailAuthProvider::GetCredentialWithLink(
      "same@example.com",
      "https://proj.firebaseapp.com/__/auth/action?apiKey=K&mode=signIn"
      "&oobCode=LINK_SAME");
  WaitForFuture(firebase_auth_->current_user().LinkWithCredential(link_cred));
  id_token_listener.VerifyAndReset();
  auth_state_listener.VerifyAndReset();
}

TEST_F(AuthDesktopTest, TestReauthenticateWithEmailLinkMatchingAndMismatch) {
  auto log = InstallRecordingTransport();
  FakeSetT sign_in_fakes;
  sign_in_fakes[GetUrlForApi(API_KEY, "emailLinkSignin")] =
      FakeSuccessfulResponse("EmailLinkSigninResponse",
                             "\"localId\": \"localid123\","
                             "\"email\": \"testsignin@example.com\","
                             "\"idToken\": \"idtoken123\","
                             "\"refreshToken\": \"refreshtoken123\","
                             "\"expiresIn\": \"3600\"");
  sign_in_fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
      CreateGetAccountInfoFake();
  InitializeConfigWithFakes(sign_in_fakes);

  Credential cred = EmailAuthProvider::GetCredentialWithLink(
      "testsignin@example.com",
      "https://proj.firebaseapp.com/__/auth/action?apiKey=K&mode=signIn"
      "&oobCode=REAUTH_OOB");
  WaitForFuture(firebase_auth_->SignInAndRetrieveDataWithCredential(cred));
  id_token_listener.VerifyAndReset();
  auth_state_listener.VerifyAndReset();

  // Reauthenticate and ReauthenticateAndRetrieveData with matching UID.
  WaitForFuture(firebase_auth_->current_user().Reauthenticate(cred));
  AuthResult reauth_result = WaitForFuture(
      firebase_auth_->current_user().ReauthenticateAndRetrieveData(cred));
  EXPECT_EQ("localid123", reauth_result.user.uid());
  EXPECT_EQ("password", reauth_result.additional_user_info.provider_id);

  // Reauthentication must omit idToken from emailLinkSignin payload.
  int email_link_sign_in_count = 0;
  for (const auto& req : log->Snapshot()) {
    if (req.url == GetUrlForApi(API_KEY, "emailLinkSignin")) {
      ++email_link_sign_in_count;
      EXPECT_EQ(std::string::npos, req.post_fields.find("\"idToken\""));
    }
  }
  EXPECT_EQ(3, email_link_sign_in_count);

  // Reauthenticate with different UID fails with kAuthErrorUserMismatch.
  FakeSetT mismatch_fakes;
  mismatch_fakes[GetUrlForApi(API_KEY, "emailLinkSignin")] =
      FakeSuccessfulResponse("EmailLinkSigninResponse",
                             "\"localId\": \"other_uid_999\","
                             "\"email\": \"other@example.com\","
                             "\"idToken\": \"other_token\","
                             "\"refreshToken\": \"other_refresh\","
                             "\"expiresIn\": \"3600\"");
  mismatch_fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
      FakeSuccessfulResponse("GetAccountInfoResponse",
                             "\"users\": [{\"localId\": \"other_uid_999\"}]");
  InitializeConfigWithFakes(mismatch_fakes);

  WaitForFuture(firebase_auth_->current_user().Reauthenticate(cred),
                kAuthErrorUserMismatch);
  WaitForFuture(
      firebase_auth_->current_user().ReauthenticateAndRetrieveData(cred),
      kAuthErrorUserMismatch);

  // Invalid credentials fail cleanly on Reauthenticate*.
  Credential bad_cred = EmailAuthProvider::GetCredentialWithLink("", "bad");
  WaitForFuture(firebase_auth_->current_user().Reauthenticate(bad_cred),
                kAuthErrorMissingEmail);
  WaitForFuture(
      firebase_auth_->current_user().ReauthenticateAndRetrieveData(bad_cred),
      kAuthErrorMissingEmail);
  WaitForFuture(firebase_auth_->current_user().Reauthenticate(Credential()),
                kAuthErrorInvalidCredential);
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

}  // namespace auth
}  // namespace firebase
