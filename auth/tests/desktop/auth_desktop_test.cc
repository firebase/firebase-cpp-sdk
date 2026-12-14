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
#include <ctime>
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
#include "app/src/base64.h"
#include "app/src/function_registry.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/secure/user_secure_internal.h"
#include "app/src/secure/user_secure_manager.h"
#include "app/src/semaphore.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "auth/src/desktop/sign_in_flow.h"
#include "auth/src/desktop/user_desktop.h"
#include "auth/src/include/firebase/auth.h"
#include "auth/src/include/firebase/auth/types.h"
#include "auth/src/include/firebase/auth/user.h"
#include "auth/tests/desktop/fakes.h"
#include "auth/tests/desktop/test_utils.h"
#include "auth/user_data_generated.h"
#include "flatbuffers/flatbuffers.h"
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
};

struct RecordedRequests {
  std::mutex mutex;
  std::vector<RecordedRequest> requests;

  void Record(const std::string& url, const std::string& post_fields) {
    std::lock_guard<std::mutex> lock(mutex);
    requests.push_back({url, post_fields});
  }

  void Clear() {
    std::lock_guard<std::mutex> lock(mutex);
    requests.clear();
  }

  std::vector<RecordedRequest> Snapshot() {
    std::lock_guard<std::mutex> lock(mutex);
    return requests;
  }
};

std::atomic<RecordedRequests*> g_active_recorder{nullptr};

class RecordingTransport : public rest::Transport {
 public:
  void PerformInternal(
      rest::Request* request, rest::Response* response,
      flatbuffers::unique_ptr<rest::Controller>* controller_out) override {
    if (request != nullptr) {
      RecordedRequests* recorder =
          g_active_recorder.load(std::memory_order_acquire);
      if (recorder != nullptr) {
        recorder->Record(request->options().url,
                         request->options().post_fields);
      }
    }
    mock_.PerformInternal(request, response, controller_out);
  }

 private:
  rest::TransportMock mock_;
};

class ScopedRecordingTransport {
 public:
  ScopedRecordingTransport() {
    g_active_recorder.store(&log_, std::memory_order_release);
    rest::SetTransportBuilder([]() -> flatbuffers::unique_ptr<rest::Transport> {
      return flatbuffers::unique_ptr<rest::Transport>(new RecordingTransport());
    });
  }

  ~ScopedRecordingTransport() {
    rest::SetTransportBuilder([]() -> flatbuffers::unique_ptr<rest::Transport> {
      return flatbuffers::unique_ptr<rest::Transport>(
          new rest::TransportMock());
    });
    g_active_recorder.store(nullptr, std::memory_order_release);
  }

  RecordedRequests& log() { return log_; }

 private:
  RecordedRequests log_;
};

class FakeUserSecureInternal
    : public firebase::app::secure::UserSecureInternal {
 public:
  std::string LoadUserData(const std::string& app_name) override {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = storage_.find(app_name);
    return it != storage_.end() ? it->second : std::string();
  }

  void SaveUserData(const std::string& app_name,
                    const std::string& user_data) override {
    std::lock_guard<std::mutex> lock(mutex_);
    storage_[app_name] = user_data;
  }

  void DeleteUserData(const std::string& app_name) override {
    std::lock_guard<std::mutex> lock(mutex_);
    storage_.erase(app_name);
  }

  void DeleteAllData() override {
    std::lock_guard<std::mutex> lock(mutex_);
    storage_.clear();
  }

 private:
  std::mutex mutex_;
  std::map<std::string, std::string> storage_;
};

std::string MakeTenantJwt(const std::string& uid,
                          const std::string& tenant_id) {
  std::string header_b64;
  std::string payload_b64;
  internal::Base64EncodeUrlSafe("{\"alg\":\"RS256\",\"typ\":\"JWT\"}",
                                &header_b64);
  std::string payload = "{\"sub\":\"" + uid + "\"";
  if (!tenant_id.empty()) {
    payload += ",\"firebase\":{\"tenant\":\"" + tenant_id + "\"}";
  }
  payload += "}";
  internal::Base64EncodeUrlSafe(payload, &payload_b64);
  return header_b64 + "." + payload_b64 + ".sig";
}

std::string CreateGetAccountInfoResponseForUser(const std::string& uid,
                                                const std::string& tenant_id) {
  std::string tenant_field;
  if (!tenant_id.empty()) {
    tenant_field = ",\"tenantId\": \"" + tenant_id + "\"";
  }
  return FakeSuccessfulResponse("GetAccountInfoResponse",
                                "\"users\": [{"
                                "  \"localId\": \"" +
                                    uid +
                                    "\","
                                    "  \"email\": \"testsignin@example.com\","
                                    "  \"emailVerified\": false,"
                                    "  \"passwordHash\": \"abcdefg\","
                                    "  \"lastLoginAt\": \"123\","
                                    "  \"createdAt\": \"123\"," +
                                    GetFakeProviderInfo() + tenant_field +
                                    "}]");
}

std::string CreateAnonymousGetAccountInfoResponse(
    const std::string& uid, const std::string& tenant_id) {
  std::string tenant_field;
  if (!tenant_id.empty()) {
    tenant_field = ",\"tenantId\": \"" + tenant_id + "\"";
  }
  return FakeSuccessfulResponse("GetAccountInfoResponse",
                                "\"users\": [{"
                                "  \"localId\": \"" +
                                    uid +
                                    "\","
                                    "  \"lastLoginAt\": \"123\","
                                    "  \"createdAt\": \"123\"" +
                                    tenant_field + "}]");
}

const RecordedRequest* FindRequestByUrlSubstring(
    const std::vector<RecordedRequest>& requests, const std::string& substr) {
  for (const auto& req : requests) {
    if (req.url.find(substr) != std::string::npos) {
      return &req;
    }
  }
  return nullptr;
}

}  // namespace

class AuthDesktopTest : public ::testing::Test {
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

TEST_F(AuthDesktopTest, TenantIdWirePayload_UnauthenticatedRpcsSendTenantId) {
  ScopedRecordingTransport recorder;
  firebase_auth_->set_tenant_id("tenant-wire");
  EXPECT_EQ("tenant-wire", firebase_auth_->tenant_id());

  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "verifyPassword")] = FakeSuccessfulResponse(
      "VerifyPasswordResponse",
      "\"localId\": \"u1\",\"email\": \"a@b.com\",\"idToken\": \"tok1\","
      "\"refreshToken\": \"ref1\",\"expiresIn\": \"3600\"");
  fakes[GetUrlForApi(API_KEY, "signupNewUser")] = FakeSuccessfulResponse(
      "SignupNewUserResponse",
      "\"localId\": \"u2\",\"idToken\": \"tok2\","
      "\"refreshToken\": \"ref2\",\"expiresIn\": \"3600\"");
  fakes[GetUrlForApi(API_KEY, "verifyCustomToken")] = FakeSuccessfulResponse(
      "VerifyCustomTokenResponse",
      "\"localId\": \"u3\",\"idToken\": \"tok3\","
      "\"refreshToken\": \"ref3\",\"expiresIn\": \"3600\"");
  fakes[GetUrlForApi(API_KEY, "verifyAssertion")] = FakeSuccessfulResponse(
      "VerifyAssertionResponse",
      "\"localId\": \"u4\",\"idToken\": \"tok4\",\"providerId\": "
      "\"google.com\","
      "\"refreshToken\": \"ref4\",\"expiresIn\": \"3600\"");
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
      CreateGetAccountInfoResponseForUser("u1", "tenant-wire");
  fakes[GetUrlForApi(API_KEY, "createAuthUri")] = FakeSuccessfulResponse(
      "CreateAuthUriResponse",
      "\"allProviders\": [\"password\"],\"registered\": true");
  fakes[GetUrlForApi(API_KEY, "getOobConfirmationCode")] =
      FakeSuccessfulResponse("GetOobConfirmationCodeResponse",
                             "\"email\": \"a@b.com\"");
  InitializeConfigWithFakes(fakes);

  // 1. SignInWithEmailAndPassword -> verifyPassword sends tenantId,
  //    getAccountInfo omits tenantId.
  recorder.log().Clear();
  WaitForFuture(
      firebase_auth_->SignInWithEmailAndPassword("a@b.com", "password"));
  {
    auto reqs = recorder.log().Snapshot();
    const auto* verify_pwd = FindRequestByUrlSubstring(reqs, "verifyPassword");
    ASSERT_NE(nullptr, verify_pwd);
    EXPECT_NE(std::string::npos,
              verify_pwd->post_fields.find("\"tenantId\": \"tenant-wire\""));
    const auto* acct_info = FindRequestByUrlSubstring(reqs, "getAccountInfo");
    ASSERT_NE(nullptr, acct_info);
    EXPECT_EQ(std::string::npos, acct_info->post_fields.find("tenantId"));
  }

  // 2. CreateUserWithEmailAndPassword -> signupNewUser sends tenantId.
  recorder.log().Clear();
  WaitForFuture(
      firebase_auth_->CreateUserWithEmailAndPassword("a@b.com", "password"));
  {
    auto reqs = recorder.log().Snapshot();
    const auto* sign_up = FindRequestByUrlSubstring(reqs, "signupNewUser");
    ASSERT_NE(nullptr, sign_up);
    EXPECT_NE(std::string::npos,
              sign_up->post_fields.find("\"tenantId\": \"tenant-wire\""));
  }

  // 3. SignInWithCustomToken -> verifyCustomToken sends tenantId.
  recorder.log().Clear();
  WaitForFuture(firebase_auth_->SignInWithCustomToken("custom-token"));
  {
    auto reqs = recorder.log().Snapshot();
    const auto* custom_tok =
        FindRequestByUrlSubstring(reqs, "verifyCustomToken");
    ASSERT_NE(nullptr, custom_tok);
    EXPECT_NE(std::string::npos,
              custom_tok->post_fields.find("\"tenantId\": \"tenant-wire\""));
  }

  // 4. SignInWithCredential (email) -> verifyPassword sends tenantId.
  recorder.log().Clear();
  WaitForFuture(firebase_auth_->SignInWithCredential(
      EmailAuthProvider::GetCredential("a@b.com", "password")));
  {
    auto reqs = recorder.log().Snapshot();
    const auto* verify_pwd = FindRequestByUrlSubstring(reqs, "verifyPassword");
    ASSERT_NE(nullptr, verify_pwd);
    EXPECT_NE(std::string::npos,
              verify_pwd->post_fields.find("\"tenantId\": \"tenant-wire\""));
  }

  // 5. SignInAndRetrieveDataWithCredential (IdP) -> verifyAssertion sends
  //    tenantId.
  recorder.log().Clear();
  WaitForFuture(firebase_auth_->SignInAndRetrieveDataWithCredential(
      GoogleAuthProvider::GetCredential("google-id-token", "")));
  {
    auto reqs = recorder.log().Snapshot();
    const auto* assertion = FindRequestByUrlSubstring(reqs, "verifyAssertion");
    ASSERT_NE(nullptr, assertion);
    EXPECT_NE(std::string::npos,
              assertion->post_fields.find("\"tenantId\": \"tenant-wire\""));
  }

  // 6. SignInAnonymously -> signupNewUser sends tenantId.
  firebase_auth_->SignOut();
  recorder.log().Clear();
  WaitForFuture(firebase_auth_->SignInAnonymously());
  {
    auto reqs = recorder.log().Snapshot();
    const auto* sign_up = FindRequestByUrlSubstring(reqs, "signupNewUser");
    ASSERT_NE(nullptr, sign_up);
    EXPECT_NE(std::string::npos,
              sign_up->post_fields.find("\"tenantId\": \"tenant-wire\""));
  }

  // 7. FetchProvidersForEmail -> createAuthUri sends tenantId.
  recorder.log().Clear();
  WaitForFuture(firebase_auth_->FetchProvidersForEmail("a@b.com"));
  {
    auto reqs = recorder.log().Snapshot();
    const auto* auth_uri = FindRequestByUrlSubstring(reqs, "createAuthUri");
    ASSERT_NE(nullptr, auth_uri);
    EXPECT_NE(std::string::npos,
              auth_uri->post_fields.find("\"tenantId\": \"tenant-wire\""));
  }

  // 8. SendPasswordResetEmail -> getOobConfirmationCode sends tenantId.
  recorder.log().Clear();
  WaitForFuture(firebase_auth_->SendPasswordResetEmail("a@b.com"));
  {
    auto reqs = recorder.log().Snapshot();
    const auto* oob = FindRequestByUrlSubstring(reqs, "getOobConfirmationCode");
    ASSERT_NE(nullptr, oob);
    EXPECT_NE(std::string::npos,
              oob->post_fields.find("\"tenantId\": \"tenant-wire\""));
  }
}

TEST_F(AuthDesktopTest, TenantIdWirePayload_AuthenticatedRpcsOmitTenantId) {
  ScopedRecordingTransport recorder;
  firebase_auth_->set_tenant_id("tenant-wire");

  const std::string kSignUpV1Url =
      std::string(
          "https://identitytoolkit.googleapis.com/v1/accounts:signUp?key=") +
      API_KEY;
  const std::string kSecureTokenUrl =
      std::string("https://securetoken.googleapis.com/v1/token?key=") + API_KEY;

  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "signupNewUser")] = FakeSuccessfulResponse(
      "SignupNewUserResponse",
      "\"localId\": \"u1\",\"idToken\": \"tok1\","
      "\"refreshToken\": \"ref1\",\"expiresIn\": \"3600\"");
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
      CreateGetAccountInfoResponseForUser("u1", "tenant-wire");
  fakes[GetUrlForApi(API_KEY, "setAccountInfo")] =
      FakeSuccessfulResponse("SetAccountInfoResponse",
                             "\"localId\": \"u1\",\"email\": \"a@b.com\","
                             "\"idToken\": \"tok2\",\"refreshToken\": "
                             "\"ref2\",\"expiresIn\": \"3600\"");
  fakes[kSignUpV1Url] = FakeSuccessfulResponse(
      "SignupNewUserResponse",
      "\"localId\": \"u1\",\"idToken\": \"tok3\","
      "\"refreshToken\": \"ref3\",\"expiresIn\": \"3600\"");
  fakes[GetUrlForApi(API_KEY, "verifyAssertion")] = FakeSuccessfulResponse(
      "VerifyAssertionResponse",
      "\"localId\": \"u1\",\"idToken\": \"tok4\",\"providerId\": "
      "\"google.com\","
      "\"refreshToken\": \"ref4\",\"expiresIn\": \"3600\"");
  fakes[GetUrlForApi(API_KEY, "getOobConfirmationCode")] =
      FakeSuccessfulResponse("GetOobConfirmationCodeResponse",
                             "\"email\": \"a@b.com\"");
  fakes[kSecureTokenUrl] = FakeSuccessfulResponse(
      "\"access_token\": \"acc1\",\"expires_in\": \"3600\","
      "\"token_type\": \"Bearer\",\"refresh_token\": \"ref5\","
      "\"id_token\": \"tok5\",\"user_id\": \"u1\",\"project_id\": \"p1\"");
  fakes[GetUrlForApi(API_KEY, "deleteAccount")] =
      FakeSuccessfulResponse("DeleteAccountResponse", "");
  InitializeConfigWithFakes(fakes);

  AuthResult sign_in = WaitForFuture(firebase_auth_->SignInAnonymously());
  User user = sign_in.user;
  ASSERT_TRUE(user.is_valid());

  // All subsequent authenticated user operations must omit tenantId.
  recorder.log().Clear();
  WaitForFuture(user.Reload());
  WaitForFuture(user.UpdatePassword("new-password"));
  User::UserProfile profile;
  profile.display_name = "Updated Name";
  WaitForFuture(user.UpdateUserProfile(profile));
  WaitForFuture(user.LinkWithCredential(
      EmailAuthProvider::GetCredential("a@b.com", "password")));
  WaitForFuture(user.LinkWithCredential(
      GoogleAuthProvider::GetCredential("google-id-token", "")));
  WaitForFuture(user.SendEmailVerification());
  WaitForFuture(user.SendEmailVerificationBeforeUpdatingEmail("new@b.com"));
  WaitForFuture(user.GetToken(true));
  // Reload so provider_data contains "fake_provider_id" before Unlink.
  WaitForFuture(user.Reload());
  WaitForFuture(user.Unlink("fake_provider_id"));
  WaitForFuture(user.Delete());

  const auto reqs = recorder.log().Snapshot();
  ASSERT_NE(nullptr, FindRequestByUrlSubstring(reqs, "getAccountInfo"));
  ASSERT_NE(nullptr, FindRequestByUrlSubstring(reqs, "setAccountInfo"));
  ASSERT_NE(nullptr, FindRequestByUrlSubstring(reqs, "accounts:signUp"));
  ASSERT_NE(nullptr, FindRequestByUrlSubstring(reqs, "verifyAssertion"));
  ASSERT_NE(nullptr, FindRequestByUrlSubstring(reqs, "getOobConfirmationCode"));
  ASSERT_NE(nullptr, FindRequestByUrlSubstring(reqs, "securetoken"));
  ASSERT_NE(nullptr, FindRequestByUrlSubstring(reqs, "deleteAccount"));

  for (const auto& req : reqs) {
    EXPECT_EQ(std::string::npos, req.post_fields.find("tenantId"))
        << "Unexpected tenantId on authenticated RPC " << req.url << ": "
        << req.post_fields;
  }
}

TEST_F(AuthDesktopTest, UserTenantIdPopulatesFromGetAccountInfoAndJwtFallback) {
  const std::string jwt_tenant = MakeTenantJwt("u1", "tenant-from-jwt");

  // 1. Server GetAccountInfoResponse tenantId wins when present.
  {
    FakeSetT fakes;
    fakes[GetUrlForApi(API_KEY, "verifyPassword")] = FakeSuccessfulResponse(
        "VerifyPasswordResponse",
        "\"localId\": \"u1\",\"email\": \"a@b.com\",\"idToken\": \"" +
            jwt_tenant +
            "\",\"refreshToken\": \"ref1\",\"expiresIn\": \"3600\"");
    fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
        CreateGetAccountInfoResponseForUser("u1", "tenant-from-account-info");
    InitializeConfigWithFakes(fakes);

    AuthResult res = WaitForFuture(
        firebase_auth_->SignInWithEmailAndPassword("a@b.com", "password"));
    EXPECT_EQ("tenant-from-account-info", res.user.tenant_id());
    EXPECT_EQ("tenant-from-account-info",
              firebase_auth_->current_user().tenant_id());
  }

  // 2. Falls back to JWT firebase.tenant claim when GetAccountInfo omits it.
  firebase_auth_->SignOut();
  {
    FakeSetT fakes;
    fakes[GetUrlForApi(API_KEY, "verifyPassword")] = FakeSuccessfulResponse(
        "VerifyPasswordResponse",
        "\"localId\": \"u1\",\"email\": \"a@b.com\",\"idToken\": \"" +
            jwt_tenant +
            "\",\"refreshToken\": \"ref1\",\"expiresIn\": \"3600\"");
    fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
        CreateGetAccountInfoResponseForUser("u1", "");
    InitializeConfigWithFakes(fakes);

    AuthResult res = WaitForFuture(
        firebase_auth_->SignInWithEmailAndPassword("a@b.com", "password"));
    EXPECT_EQ("tenant-from-jwt", res.user.tenant_id());
    EXPECT_EQ("tenant-from-jwt", firebase_auth_->current_user().tenant_id());
  }
}

TEST_F(AuthDesktopTest, SignInAnonymouslyIsolatesTenants) {
  ScopedRecordingTransport recorder;

  // Sign in anonymously in tenant-a.
  firebase_auth_->set_tenant_id("tenant-a");
  {
    FakeSetT fakes;
    fakes[GetUrlForApi(API_KEY, "signupNewUser")] = FakeSuccessfulResponse(
        "SignupNewUserResponse",
        "\"localId\": \"anon-a\",\"idToken\": \"" +
            MakeTenantJwt("anon-a", "tenant-a") +
            "\",\"refreshToken\": \"ref-a\",\"expiresIn\": \"3600\"");
    fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
        CreateAnonymousGetAccountInfoResponse("anon-a", "tenant-a");
    InitializeConfigWithFakes(fakes);

    recorder.log().Clear();
    AuthResult res1 = WaitForFuture(firebase_auth_->SignInAnonymously());
    EXPECT_TRUE(res1.user.is_anonymous());
    EXPECT_EQ("anon-a", res1.user.uid());
    EXPECT_EQ("tenant-a", res1.user.tenant_id());
    const auto reqs = recorder.log().Snapshot();
    const auto* sign_up = FindRequestByUrlSubstring(reqs, "signupNewUser");
    ASSERT_NE(nullptr, sign_up);
    EXPECT_NE(std::string::npos,
              sign_up->post_fields.find("\"tenantId\": \"tenant-a\""));
  }

  // Repeating SignInAnonymously with the same tenant reuses the user (0 RPCs).
  recorder.log().Clear();
  AuthResult res_reuse = WaitForFuture(firebase_auth_->SignInAnonymously());
  EXPECT_EQ("anon-a", res_reuse.user.uid());
  EXPECT_EQ("tenant-a", res_reuse.user.tenant_id());
  EXPECT_TRUE(recorder.log().Snapshot().empty());

  // Switching to tenant-b issues a new signupNewUser with tenant-b.
  firebase_auth_->set_tenant_id("tenant-b");
  {
    FakeSetT fakes;
    fakes[GetUrlForApi(API_KEY, "signupNewUser")] = FakeSuccessfulResponse(
        "SignupNewUserResponse",
        "\"localId\": \"anon-b\",\"idToken\": \"" +
            MakeTenantJwt("anon-b", "tenant-b") +
            "\",\"refreshToken\": \"ref-b\",\"expiresIn\": \"3600\"");
    fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
        CreateAnonymousGetAccountInfoResponse("anon-b", "tenant-b");
    InitializeConfigWithFakes(fakes);

    recorder.log().Clear();
    AuthResult res2 = WaitForFuture(firebase_auth_->SignInAnonymously());
    EXPECT_TRUE(res2.user.is_anonymous());
    EXPECT_EQ("anon-b", res2.user.uid());
    EXPECT_EQ("tenant-b", res2.user.tenant_id());
    const auto reqs = recorder.log().Snapshot();
    const auto* sign_up = FindRequestByUrlSubstring(reqs, "signupNewUser");
    ASSERT_NE(nullptr, sign_up);
    EXPECT_NE(std::string::npos,
              sign_up->post_fields.find("\"tenantId\": \"tenant-b\""));
  }

  // Clearing to single-tenant mode issues a new signupNewUser without tenantId.
  firebase_auth_->set_tenant_id(nullptr);
  {
    FakeSetT fakes;
    fakes[GetUrlForApi(API_KEY, "signupNewUser")] = FakeSuccessfulResponse(
        "SignupNewUserResponse",
        "\"localId\": \"anon-root\",\"idToken\": \"" +
            MakeTenantJwt("anon-root", "") +
            "\",\"refreshToken\": \"ref-root\",\"expiresIn\": \"3600\"");
    fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
        CreateAnonymousGetAccountInfoResponse("anon-root", "");
    InitializeConfigWithFakes(fakes);

    recorder.log().Clear();
    AuthResult res3 = WaitForFuture(firebase_auth_->SignInAnonymously());
    EXPECT_TRUE(res3.user.is_anonymous());
    EXPECT_EQ("anon-root", res3.user.uid());
    EXPECT_EQ("", res3.user.tenant_id());
    const auto reqs = recorder.log().Snapshot();
    const auto* sign_up = FindRequestByUrlSubstring(reqs, "signupNewUser");
    ASSERT_NE(nullptr, sign_up);
    EXPECT_EQ(std::string::npos, sign_up->post_fields.find("tenantId"));
  }
}

TEST_F(AuthDesktopTest, ReauthenticateUsesUserTenantIdAfterAuthTenantChanges) {
  ScopedRecordingTransport recorder;
  firebase_auth_->set_tenant_id("tenant-a");

  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "verifyPassword")] = FakeSuccessfulResponse(
      "VerifyPasswordResponse",
      "\"localId\": \"u1\",\"email\": \"a@b.com\",\"idToken\": \"" +
          MakeTenantJwt("u1", "tenant-a") +
          "\",\"refreshToken\": \"ref1\",\"expiresIn\": \"3600\"");
  fakes[GetUrlForApi(API_KEY, "verifyAssertion")] = FakeSuccessfulResponse(
      "VerifyAssertionResponse",
      "\"localId\": \"u1\",\"idToken\": \"" + MakeTenantJwt("u1", "tenant-a") +
          "\",\"providerId\": \"google.com\","
          "\"refreshToken\": \"ref1\",\"expiresIn\": \"3600\"");
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
      CreateGetAccountInfoResponseForUser("u1", "tenant-a");
  InitializeConfigWithFakes(fakes);

  AuthResult sign_in = WaitForFuture(
      firebase_auth_->SignInWithEmailAndPassword("a@b.com", "password"));
  User user = sign_in.user;
  ASSERT_EQ("tenant-a", user.tenant_id());

  // Switch Auth tenant without signing out; reauth must still use user's
  // original tenant ("tenant-a").
  firebase_auth_->set_tenant_id("tenant-other");

  recorder.log().Clear();
  WaitForFuture(user.Reauthenticate(
      EmailAuthProvider::GetCredential("a@b.com", "password")));
  {
    auto reqs = recorder.log().Snapshot();
    const auto* verify_pwd = FindRequestByUrlSubstring(reqs, "verifyPassword");
    ASSERT_NE(nullptr, verify_pwd);
    EXPECT_NE(std::string::npos,
              verify_pwd->post_fields.find("\"tenantId\": \"tenant-a\""));
    EXPECT_EQ(std::string::npos, verify_pwd->post_fields.find("tenant-other"));
  }

  recorder.log().Clear();
  WaitForFuture(user.ReauthenticateAndRetrieveData(
      GoogleAuthProvider::GetCredential("google-id-token", "")));
  {
    auto reqs = recorder.log().Snapshot();
    const auto* assertion = FindRequestByUrlSubstring(reqs, "verifyAssertion");
    ASSERT_NE(nullptr, assertion);
    EXPECT_NE(std::string::npos,
              assertion->post_fields.find("\"tenantId\": \"tenant-a\""));
    EXPECT_EQ(std::string::npos, assertion->post_fields.find("tenant-other"));
  }
}

TEST_F(AuthDesktopTest,
       SameUidDifferentTenantFiresAuthStateChangedAndRejectsCrossTenantReauth) {
  // Initial notification from SetUp() is 1, sign-in tenant-a is 2,
  // sign-in same-UID tenant-b is 3.
  auth_state_listener.ExpectChanges(3);

  // Sign in (uid="u1", tenant="tenant-a").
  firebase_auth_->set_tenant_id("tenant-a");
  {
    FakeSetT fakes;
    fakes[GetUrlForApi(API_KEY, "verifyPassword")] = FakeSuccessfulResponse(
        "VerifyPasswordResponse",
        "\"localId\": \"u1\",\"email\": \"a@b.com\",\"idToken\": \"" +
            MakeTenantJwt("u1", "tenant-a") +
            "\",\"refreshToken\": \"ref-a\",\"expiresIn\": \"3600\"");
    fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
        CreateGetAccountInfoResponseForUser("u1", "tenant-a");
    InitializeConfigWithFakes(fakes);
    AuthResult res = WaitForFuture(
        firebase_auth_->SignInWithEmailAndPassword("a@b.com", "password"));
    EXPECT_EQ("u1", res.user.uid());
    EXPECT_EQ("tenant-a", res.user.tenant_id());
  }

  // Switch to (uid="u1", tenant="tenant-b"): same UID, different tenant MUST
  // fire OnAuthStateChanged.
  firebase_auth_->set_tenant_id("tenant-b");
  {
    FakeSetT fakes;
    fakes[GetUrlForApi(API_KEY, "verifyPassword")] = FakeSuccessfulResponse(
        "VerifyPasswordResponse",
        "\"localId\": \"u1\",\"email\": \"a@b.com\",\"idToken\": \"" +
            MakeTenantJwt("u1", "tenant-b") +
            "\",\"refreshToken\": \"ref-b\",\"expiresIn\": \"3600\"");
    fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
        CreateGetAccountInfoResponseForUser("u1", "tenant-b");
    InitializeConfigWithFakes(fakes);
    AuthResult res = WaitForFuture(
        firebase_auth_->SignInWithEmailAndPassword("a@b.com", "password"));
    EXPECT_EQ("u1", res.user.uid());
    EXPECT_EQ("tenant-b", res.user.tenant_id());
    EXPECT_EQ("tenant-b", firebase_auth_->current_user().tenant_id());
  }

  // Reauthenticating (u1, tenant-b) with backend response for (u1, tenant-a)
  // must fail with kAuthErrorUserMismatch.
  {
    FakeSetT fakes;
    fakes[GetUrlForApi(API_KEY, "verifyPassword")] = FakeSuccessfulResponse(
        "VerifyPasswordResponse",
        "\"localId\": \"u1\",\"email\": \"a@b.com\",\"idToken\": \"" +
            MakeTenantJwt("u1", "tenant-a") +
            "\",\"refreshToken\": \"ref-a\",\"expiresIn\": \"3600\"");
    fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
        CreateGetAccountInfoResponseForUser("u1", "tenant-a");
    InitializeConfigWithFakes(fakes);
    WaitForFuture(firebase_auth_->current_user().Reauthenticate(
                      EmailAuthProvider::GetCredential("a@b.com", "password")),
                  kAuthErrorUserMismatch);
    EXPECT_EQ("tenant-b", firebase_auth_->current_user().tenant_id());
  }
}

TEST_F(AuthDesktopTest, TokenRefreshSelfHealsEmptyTenantIdFromJwt) {
  UserData legacy_user;
  legacy_user.uid = "u1";
  legacy_user.id_token = "legacy-non-jwt-token";
  legacy_user.access_token = "legacy-non-jwt-token";
  legacy_user.refresh_token = "refresh-123";
  legacy_user.tenant_id = "";
  UserView::ResetUser(auth_data(), legacy_user);
  ASSERT_EQ("", firebase_auth_->current_user().tenant_id());

  const std::string refreshed_jwt = MakeTenantJwt("u1", "tenant-healed");
  const std::string kSecureTokenUrl =
      std::string("https://securetoken.googleapis.com/v1/token?key=") + API_KEY;
  InitializeConfigWithAFake(
      kSecureTokenUrl,
      FakeSuccessfulResponse(
          "\"access_token\": \"acc-healed\",\"expires_in\": \"3600\","
          "\"token_type\": \"Bearer\",\"refresh_token\": \"refresh-456\","
          "\"id_token\": \"" +
          refreshed_jwt + "\",\"user_id\": \"u1\",\"project_id\": \"p1\""));

  std::string token =
      WaitForFuture(firebase_auth_->current_user().GetToken(true));
  EXPECT_EQ(refreshed_jwt, token);
  EXPECT_EQ("tenant-healed", firebase_auth_->current_user().tenant_id());
}

TEST_F(AuthDesktopTest, BackendTenantErrorCodesMapCorrectly) {
  const std::pair<const char*, AuthError> kCases[] = {
      {"INVALID_TENANT_ID", kAuthErrorInvalidTenantId},
      {"TENANT_ID_MISMATCH", kAuthErrorTenantIdMismatch},
      {"UNSUPPORTED_TENANT_OPERATION", kAuthErrorUnsupportedTenantOperation},
  };
  for (const auto& tc : kCases) {
    InitializeConfigWithAFake(GetUrlForApi(API_KEY, "verifyPassword"),
                              CreateErrorHttpResponse(tc.first));
    AuthResult res = WaitForFuture(
        firebase_auth_->SignInWithEmailAndPassword("a@b.com", "password"),
        tc.second);
    EXPECT_FALSE(res.user.is_valid());
  }
}

TEST_F(AuthDesktopTest, TenantIdConcurrentReadWriteStress) {
  constexpr int kIterations = 500;
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([this, t]() {
      for (int i = 0; i < kIterations; ++i) {
        switch ((i + t) % 4) {
          case 0:
            firebase_auth_->set_tenant_id("tenant-a");
            break;
          case 1:
            firebase_auth_->set_tenant_id("tenant-b");
            break;
          case 2:
            firebase_auth_->set_tenant_id("");
            break;
          case 3:
            firebase_auth_->set_tenant_id(nullptr);
            break;
        }
      }
    });
  }
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([this]() {
      for (int i = 0; i < kIterations; ++i) {
        const std::string value = firebase_auth_->tenant_id();
        EXPECT_TRUE(value.empty() || value == "tenant-a" ||
                    value == "tenant-b");
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
}

TEST_F(AuthDesktopTest, PersistenceRoundTripRestoresTenantId) {
  auto fake_internal = std::make_unique<FakeUserSecureInternal>();
  UserDataPersist persist(
      std::make_unique<firebase::app::secure::UserSecureManager>(
          std::move(fake_internal)));

  UserData saved_user;
  saved_user.uid = "persist_uid";
  saved_user.email = "persist@example.com";
  saved_user.display_name = "Persist Name";
  saved_user.photo_url = "https://example.com/photo.png";
  saved_user.provider_id = "Firebase";
  saved_user.phone_number = "";
  saved_user.is_anonymous = false;
  saved_user.is_email_verified = true;
  saved_user.id_token = "cached-non-jwt-token";
  saved_user.refresh_token = "persist_refresh";
  saved_user.access_token = "cached-non-jwt-token";
  saved_user.access_token_expiration_date = std::time(nullptr) + 3600;
  saved_user.has_email_password_credential = true;
  saved_user.last_sign_in_timestamp = 67890;
  saved_user.creation_timestamp = 98765;
  saved_user.tenant_id = "tenant-persisted";
  UserView::ResetUser(auth_data(), saved_user);

  Future<void> save_future = persist.SaveUserData(auth_data());
  WaitForFuture(save_future);

  firebase_auth_->SignOut();
  ASSERT_FALSE(firebase_auth_->current_user().is_valid());

  {
    MutexLock lock(auth_data()->listeners_mutex);
    auth_data()->persistent_cache_load_pending.store(true,
                                                     std::memory_order_release);
  }
  Future<std::string> load_future = persist.LoadUserData(auth_data());
  while (load_future.status() == kFutureStatusPending) {
  }
  ASSERT_TRUE(WaitOnLoadPersistence(auth_data()));

  ASSERT_TRUE(firebase_auth_->current_user().is_valid());
  EXPECT_EQ("persist_uid", firebase_auth_->current_user().uid());
  EXPECT_EQ("tenant-persisted", firebase_auth_->current_user().tenant_id());
}

TEST_F(AuthDesktopTest,
       PersistenceLegacyBlobWithoutTenantIdLoadsAndSelfHealsFromJwt) {
  const auto encode_legacy_blob = [](const std::string& uid,
                                     const std::string& id_token) {
    flatbuffers::FlatBufferBuilder builder;
    auto fb_uid = builder.CreateString(uid);
    auto fb_email = builder.CreateString("legacy@example.com");
    auto fb_display = builder.CreateString("");
    auto fb_photo = builder.CreateString("");
    auto fb_provider = builder.CreateString("Firebase");
    auto fb_phone = builder.CreateString("");
    auto fb_id_token = builder.CreateString(id_token);
    auto fb_refresh = builder.CreateString("legacy_refresh");
    auto fb_access = builder.CreateString(id_token);
    auto fb_providers =
        builder.CreateVector<flatbuffers::Offset<UserProviderData>>({});
    // Omit trailing tenant_id (0) to simulate a legacy FlatBuffer vtable.
    auto desktop = CreateUserDataDesktop(
        builder, fb_uid, fb_email, fb_display, fb_photo, fb_provider, fb_phone,
        /*is_anonymous=*/false, /*is_email_verified=*/true, fb_id_token,
        fb_refresh, fb_access, std::time(nullptr) + 3600,
        /*has_email_password_credential=*/true, /*last_sign_in_timestamp=*/100,
        /*creation_timestamp=*/50, fb_providers);
    builder.Finish(desktop);

    std::string raw(reinterpret_cast<const char*>(builder.GetBufferPointer()),
                    builder.GetSize());
    std::string encoded;
    firebase::app::secure::UserSecureManager::BinaryToAscii(raw, &encoded);
    return encoded;
  };

  // Case 1: Legacy blob with non-JWT token loads cleanly with empty tenant_id.
  {
    auto fake_internal = std::make_unique<FakeUserSecureInternal>();
    fake_internal->SaveUserData(
        firebase_app_->name(),
        encode_legacy_blob("legacy_single_uid", "non-jwt-token"));
    UserDataPersist persist(
        std::make_unique<firebase::app::secure::UserSecureManager>(
            std::move(fake_internal)));

    {
      MutexLock lock(auth_data()->listeners_mutex);
      auth_data()->persistent_cache_load_pending.store(
          true, std::memory_order_release);
    }
    Future<std::string> load_future = persist.LoadUserData(auth_data());
    while (load_future.status() == kFutureStatusPending) {
    }
    ASSERT_TRUE(WaitOnLoadPersistence(auth_data()));

    ASSERT_TRUE(firebase_auth_->current_user().is_valid());
    EXPECT_EQ("legacy_single_uid", firebase_auth_->current_user().uid());
    EXPECT_EQ("", firebase_auth_->current_user().tenant_id());
  }

  // Case 2: Legacy blob with multi-tenant JWT self-heals tenant_id.
  firebase_auth_->SignOut();
  {
    auto fake_internal = std::make_unique<FakeUserSecureInternal>();
    fake_internal->SaveUserData(
        firebase_app_->name(),
        encode_legacy_blob("legacy_mt_uid",
                           MakeTenantJwt("legacy_mt_uid", "tenant-legacy")));
    UserDataPersist persist(
        std::make_unique<firebase::app::secure::UserSecureManager>(
            std::move(fake_internal)));

    {
      MutexLock lock(auth_data()->listeners_mutex);
      auth_data()->persistent_cache_load_pending.store(
          true, std::memory_order_release);
    }
    Future<std::string> load_future = persist.LoadUserData(auth_data());
    while (load_future.status() == kFutureStatusPending) {
    }
    ASSERT_TRUE(WaitOnLoadPersistence(auth_data()));

    ASSERT_TRUE(firebase_auth_->current_user().is_valid());
    EXPECT_EQ("legacy_mt_uid", firebase_auth_->current_user().uid());
    EXPECT_EQ("tenant-legacy", firebase_auth_->current_user().tenant_id());
  }
}

}  // namespace auth
}  // namespace firebase
