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
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "app/rest/transport_builder.h"
#include "app/rest/transport_curl.h"
#include "app/rest/transport_mock.h"
#include "app/src/app_identifier.h"
#include "app/src/callback.h"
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

// Controllable in-memory UserSecureInternal that can pause LoadUserData() so
// tests can deterministically order SignOut() / SignIn*() before persistent
// cache loading completes.
class BlockingUserSecureInternal : public app::secure::UserSecureInternal {
 public:
  BlockingUserSecureInternal(std::string initial_data, bool block_on_load)
      : stored_data_(std::move(initial_data)),
        block_on_load_(block_on_load),
        load_started_(0),
        allow_load_finish_(0),
        delete_called_(0),
        save_called_(0) {}

  std::string LoadUserData(const std::string& /*app_name*/) override {
    if (block_on_load_) {
      load_started_.Post();
      allow_load_finish_.Wait();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return stored_data_;
  }

  void SaveUserData(const std::string& /*app_name*/,
                    const std::string& user_data) override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stored_data_ = user_data;
      ++save_count_;
    }
    save_called_.Post();
  }

  void DeleteUserData(const std::string& /*app_name*/) override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stored_data_.clear();
      ++delete_count_;
    }
    delete_called_.Post();
  }

  void DeleteAllData() override {
    std::lock_guard<std::mutex> lock(mutex_);
    stored_data_.clear();
  }

  void WaitForLoadStarted() { load_started_.Wait(); }
  void AllowLoadToFinish() {
    if (!load_released_.exchange(true, std::memory_order_acq_rel)) {
      allow_load_finish_.Post();
    }
  }
  void WaitForDelete() { delete_called_.Wait(); }
  void WaitForSave() { save_called_.Wait(); }

  void ResetForBlockedLoad() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      delete_count_ = 0;
      save_count_ = 0;
      block_on_load_ = true;
    }
    load_released_.store(false, std::memory_order_release);
    while (load_started_.TryWait()) {
    }
    while (delete_called_.TryWait()) {
    }
    while (save_called_.TryWait()) {
    }
  }

  std::string stored_data() {
    std::lock_guard<std::mutex> lock(mutex_);
    return stored_data_;
  }

  int delete_count() {
    std::lock_guard<std::mutex> lock(mutex_);
    return delete_count_;
  }

  int save_count() {
    std::lock_guard<std::mutex> lock(mutex_);
    return save_count_;
  }

 private:
  std::mutex mutex_;
  std::string stored_data_;
  bool block_on_load_;
  int delete_count_ = 0;
  int save_count_ = 0;
  Semaphore load_started_;
  Semaphore allow_load_finish_;
  std::atomic<bool> load_released_{false};
  Semaphore delete_called_;
  Semaphore save_called_;
};

// Ensures a paused BlockingUserSecureInternal::LoadUserData() is always
// released on scope exit so an early ASSERT_* failure cannot deadlock
// TearDown() -> ~UserSecureManager().
class ScopedLoadRelease {
 public:
  explicit ScopedLoadRelease(BlockingUserSecureInternal* storage)
      : storage_(storage) {}
  ~ScopedLoadRelease() {
    if (storage_ != nullptr) {
      storage_->AllowLoadToFinish();
    }
  }

 private:
  BlockingUserSecureInternal* storage_;
};

class CountingTransportMock : public rest::TransportMock {
 public:
  static std::atomic<int>& request_count() {
    static std::atomic<int> count{0};
    return count;
  }

  void PerformInternal(
      rest::Request* request, rest::Response* response,
      flatbuffers::unique_ptr<rest::Controller>* controller_out) override {
    request_count().fetch_add(1, std::memory_order_relaxed);
    rest::TransportMock::PerformInternal(request, response, controller_out);
  }
};

BlockingUserSecureInternal* InstallBlockingPersistenceWithPersistedUser(
    Auth* auth, AuthData* auth_data) {
  auto* auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth->RemoveAuthStateListener(auth_impl->user_data_persist.get());

  // Keep the previous UserDataPersist alive until SaveUserData() below runs on
  // the shared UserSecureManager scheduler, draining any DeleteUserData()
  // enqueued during SetUp()'s initial LoadFinishTriggerListeners().
  auto previous_persist = std::move(auth_impl->user_data_persist);

  auto blocking_storage = std::make_unique<BlockingUserSecureInternal>(
      /*initial_data=*/"", /*block_on_load=*/false);
  BlockingUserSecureInternal* storage_ptr = blocking_storage.get();
  auth_impl->user_data_persist = std::make_unique<UserDataPersist>(
      std::make_unique<app::secure::UserSecureManager>(
          std::move(blocking_storage)));

  // Persist a valid serialized user via the real UserDataPersist serializer.
  SetupAuthDataForPersist(auth_data);
  WaitForFuture(auth_impl->user_data_persist->SaveUserData(auth_data));
  UserView::ClearUser(auth_data);

  storage_ptr->ResetForBlockedLoad();
  {
    MutexLock lock(auth_data->listeners_mutex);
    auth_data->persistent_cache_load_pending.store(true,
                                                   std::memory_order_release);
  }
  auth->AddAuthStateListener(auth_impl->user_data_persist.get());
  return storage_ptr;
}

void DrainAuthScheduler(AuthData* auth_data) {
  auto* auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  Semaphore drained(0);
  auth_impl->scheduler_.Schedule(
      callback::NewCallback([](Semaphore* sem) { sem->Post(); }, &drained));
  drained.Wait();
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
    if (firebase_auth_) {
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
    }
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
  static AuthData* auth_data(Auth* auth) { return auth->auth_data_; }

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

// Regression test for https://github.com/firebase/firebase-cpp-sdk/issues/1771:
// Calling Auth::SignOut() before the asynchronous UserDataPersist load finishes
// must discard the loaded user, avoid refreshing its token, unblock
// Auth::current_user() with an invalid User, and delete persisted storage.
TEST_F(
    AuthDesktopTest,
    SignOutBeforePersistentLoadCompletesDiscardsLoadedUserAndDeletesStorage) {
  // Count any outgoing HTTP requests so we can verify EnsureFreshToken() is not
  // invoked for the discarded persisted user (whose token is expired).
  CountingTransportMock::request_count().store(0, std::memory_order_relaxed);
  rest::SetTransportBuilder([]() -> flatbuffers::unique_ptr<rest::Transport> {
    return flatbuffers::unique_ptr<rest::Transport>(new CountingTransportMock);
  });

  auto* auth_impl = static_cast<AuthImpl*>(auth_data()->auth_impl);
  BlockingUserSecureInternal* storage_ptr =
      InstallBlockingPersistenceWithPersistedUser(firebase_auth_.get(),
                                                  auth_data());
  ASSERT_FALSE(storage_ptr->stored_data().empty());
  id_token_listener.VerifyAndReset();
  auth_state_listener.VerifyAndReset();
  auth_impl->user_data_persist->LoadUserData(auth_data());

  ScopedLoadRelease release_load(storage_ptr);
  // Ensure LoadUserData() is actively in flight before calling SignOut().
  storage_ptr->WaitForLoadStarted();
  firebase_auth_->SignOut();

  // Start current_user() on a worker thread while load is still pending so we
  // also verify CurrentUserBlockListener unblocks cleanly.
  bool observed_valid_user = true;
  std::thread current_user_thread([&]() {
    observed_valid_user = firebase_auth_->current_user().is_valid();
  });

  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  // Allow the delayed LoadUserData() to finish after SignOut().
  storage_ptr->AllowLoadToFinish();
  current_user_thread.join();
  storage_ptr->WaitForDelete();
  DrainAuthScheduler(auth_data());

  EXPECT_FALSE(observed_valid_user);
  EXPECT_FALSE(firebase_auth_->current_user().is_valid());
  EXPECT_FALSE(auth_data()->persistent_cache_load_pending.load(
      std::memory_order_acquire));
  EXPECT_GE(storage_ptr->delete_count(), 1);
  EXPECT_TRUE(storage_ptr->stored_data().empty());
  EXPECT_EQ(
      CountingTransportMock::request_count().load(std::memory_order_relaxed),
      0);
}

// Verifies that signing in after an early SignOut() while the initial
// persistent cache load is still in flight is not overwritten when the delayed
// load completes with the stale persisted user.
TEST_F(AuthDesktopTest,
       SignInAfterEarlySignOutNotOverwrittenByDelayedPersistentLoad) {
  FakeSetT fakes;
  fakes[GetUrlForApi(API_KEY, "signupNewUser")] =
      FakeSuccessfulResponse("SignupNewUserResponse",
                             "\"idToken\": \"idtoken123\","
                             "\"refreshToken\": \"refreshtoken123\","
                             "\"expiresIn\": \"3600\","
                             "\"localId\": \"localid123\"");
  fakes[GetUrlForApi(API_KEY, "getAccountInfo")] =
      FakeSuccessfulResponse("GetAccountInfoResponse",
                             "\"users\": ["
                             "  {"
                             "    \"localId\": \"localid123\","
                             "    \"lastLoginAt\": \"123\","
                             "    \"createdAt\": \"123\""
                             "  }"
                             "]");
  InitializeConfigWithFakes(fakes);

  auto* auth_impl = static_cast<AuthImpl*>(auth_data()->auth_impl);
  BlockingUserSecureInternal* storage_ptr =
      InstallBlockingPersistenceWithPersistedUser(firebase_auth_.get(),
                                                  auth_data());
  ASSERT_FALSE(storage_ptr->stored_data().empty());
  id_token_listener.VerifyAndReset();
  auth_state_listener.VerifyAndReset();
  auth_impl->user_data_persist->LoadUserData(auth_data());

  ScopedLoadRelease release_load(storage_ptr);
  storage_ptr->WaitForLoadStarted();
  firebase_auth_->SignOut();

  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  // Sign in a new user before the delayed persistent load finishes.
  AuthResult result = WaitForFuture(firebase_auth_->SignInAnonymously());
  ASSERT_TRUE(result.user.is_valid());
  ASSERT_EQ(result.user.uid(), "localid123");

  // Release the stale persistent load and wait for both storage tasks and the
  // auth scheduler callback scheduled by HandleLoadedData() to drain.
  storage_ptr->AllowLoadToFinish();
  storage_ptr->WaitForDelete();
  storage_ptr->WaitForSave();

  DrainAuthScheduler(auth_data());

  User current = firebase_auth_->current_user();
  EXPECT_TRUE(current.is_valid());
  EXPECT_EQ(current.uid(), "localid123");
  EXPECT_EQ(storage_ptr->save_count(), 1);
}

// Verifies the happy path for ResetUserIfGenerationMatches(): when no SignOut()
// or SignIn*() intervenes, persistent cache loading restores the persisted user
// and refreshes its expired ID token.
TEST_F(AuthDesktopTest,
       PersistentLoadRestoresUserAndRefreshesExpiredTokenWhenUninterrupted) {
  FakeSetT fakes;
  fakes[std::string("https://securetoken.googleapis.com/v1/token?key=") +
        API_KEY] =
      FakeSuccessfulResponse("SecureTokenResponse",
                             "\"access_token\": \"refreshed_access_token\","
                             "\"expires_in\": \"3600\","
                             "\"token_type\": \"Bearer\","
                             "\"refresh_token\": \"refreshed_refresh_token\","
                             "\"id_token\": \"refreshed_id_token\","
                             "\"user_id\": \"persist_id\","
                             "\"project_id\": \"53101460582\"");
  InitializeConfigWithFakes(fakes);

  CountingTransportMock::request_count().store(0, std::memory_order_relaxed);
  rest::SetTransportBuilder([]() -> flatbuffers::unique_ptr<rest::Transport> {
    return flatbuffers::unique_ptr<rest::Transport>(new CountingTransportMock);
  });

  auto* auth_impl = static_cast<AuthImpl*>(auth_data()->auth_impl);
  BlockingUserSecureInternal* storage_ptr =
      InstallBlockingPersistenceWithPersistedUser(firebase_auth_.get(),
                                                  auth_data());
  ASSERT_FALSE(storage_ptr->stored_data().empty());
  id_token_listener.VerifyAndReset();
  auth_state_listener.VerifyAndReset();
  auth_impl->user_data_persist->LoadUserData(auth_data());

  ScopedLoadRelease release_load(storage_ptr);
  storage_ptr->WaitForLoadStarted();

  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  storage_ptr->AllowLoadToFinish();

  User current = firebase_auth_->current_user();
  DrainAuthScheduler(auth_data());
  EXPECT_TRUE(current.is_valid());
  EXPECT_EQ(current.uid(), "persist_id");
  EXPECT_EQ(current.email(), "test@persist.com");
  EXPECT_EQ(
      CountingTransportMock::request_count().load(std::memory_order_relaxed),
      1);

  std::string token;
  EXPECT_TRUE(firebase_app_->function_registry()->CallFunction(
      ::firebase::internal::FnAuthGetCurrentToken, firebase_app_.get(),
      /*args=*/nullptr, &token));
  EXPECT_EQ(token, "refreshed_id_token");
}

// Verifies the race window where SignOut() runs after AssignLoadedData() has
// applied the persisted user but before the auth scheduler callback executes
// EnsureFreshToken() and LoadFinishTriggerListeners().
TEST_F(
    AuthDesktopTest,
    SignOutAfterAssignLoadedDataBeforeRefreshSkipsRefreshAndDuplicateNotify) {
  CountingTransportMock::request_count().store(0, std::memory_order_relaxed);
  rest::SetTransportBuilder([]() -> flatbuffers::unique_ptr<rest::Transport> {
    return flatbuffers::unique_ptr<rest::Transport>(new CountingTransportMock);
  });

  auto* auth_impl = static_cast<AuthImpl*>(auth_data()->auth_impl);
  BlockingUserSecureInternal* storage_ptr =
      InstallBlockingPersistenceWithPersistedUser(firebase_auth_.get(),
                                                  auth_data());
  ASSERT_FALSE(storage_ptr->stored_data().empty());
  id_token_listener.VerifyAndReset();
  auth_state_listener.VerifyAndReset();

  // Pause auth_impl->scheduler_ so HandleLoadedData()'s scheduled callback
  // cannot run until after SignOut() executes.
  struct SchedulerBlocker {
    Semaphore blocked{0};
    Semaphore allow{0};
    Semaphore done{0};
    std::atomic<bool> released{false};

    void ReleaseAndWait() {
      if (!released.exchange(true, std::memory_order_acq_rel)) {
        allow.Post();
        done.Wait();
      }
    }

    ~SchedulerBlocker() { ReleaseAndWait(); }
  } scheduler_blocker;

  auth_impl->scheduler_.Schedule(callback::NewCallback(
      [](SchedulerBlocker* blocker) {
        blocker->blocked.Post();
        blocker->allow.Wait();
        blocker->done.Post();
      },
      &scheduler_blocker));
  scheduler_blocker.blocked.Wait();

  auth_impl->user_data_persist->LoadUserData(auth_data());

  ScopedLoadRelease release_load(storage_ptr);
  storage_ptr->WaitForLoadStarted();
  storage_ptr->AllowLoadToFinish();

  // Drain UserSecureManager's FIFO scheduler so AssignLoadedData() and
  // HandleLoadedData()'s Schedule() call have completed.
  // Keep barrier_mgr alive until after SignOut()'s DeleteUserData() runs on
  // the shared scheduler so barrier_mgr's RequestData is fully destroyed
  // before barrier_mgr goes out of scope.
  app::secure::UserSecureManager barrier_mgr(
      std::make_unique<BlockingUserSecureInternal>("",
                                                   /*block_on_load=*/false));
  Future<void> barrier_future = barrier_mgr.DeleteUserData("barrier");
  WaitForFuture(barrier_future);

  ASSERT_TRUE(UserView::GetReader(auth_data()).IsValid());

  id_token_listener.ExpectChanges(1);
  auth_state_listener.ExpectChanges(1);

  // SignOut() runs after AssignLoadedData() but before EnsureFreshToken().
  firebase_auth_->SignOut();
  storage_ptr->WaitForDelete();

  // Now allow HandleLoadedData()'s scheduled callback to execute and drain.
  scheduler_blocker.ReleaseAndWait();
  DrainAuthScheduler(auth_data());

  EXPECT_FALSE(firebase_auth_->current_user().is_valid());
  EXPECT_EQ(
      CountingTransportMock::request_count().load(std::memory_order_relaxed),
      0);
  EXPECT_EQ(storage_ptr->delete_count(), 1);
}

// Verifies that if NotifyIdTokenListeners() runs between AssignLoadedData() and
// HandleLoadedData()'s scheduler callback (for example, from
// IdTokenRefreshThread), flipping persistent_cache_load_pending to false before
// AuthStateListeners have run, LoadFinishTriggerListeners() still notifies
// AuthStateListeners so callers blocked in Auth::current_user() unblock.
TEST_F(AuthDesktopTest,
       NotifyIdTokenListenersBeforeLoadFinishDoesNotDeadlockCurrentUser) {
  FakeSetT fakes;
  fakes[std::string("https://securetoken.googleapis.com/v1/token?key=") +
        API_KEY] =
      FakeSuccessfulResponse("SecureTokenResponse",
                             "\"access_token\": \"refreshed_access_token\","
                             "\"expires_in\": \"3600\","
                             "\"token_type\": \"Bearer\","
                             "\"refresh_token\": \"refreshed_refresh_token\","
                             "\"id_token\": \"refreshed_id_token\","
                             "\"user_id\": \"persist_id\","
                             "\"project_id\": \"53101460582\"");
  InitializeConfigWithFakes(fakes);

  auto* auth_impl = static_cast<AuthImpl*>(auth_data()->auth_impl);
  BlockingUserSecureInternal* storage_ptr =
      InstallBlockingPersistenceWithPersistedUser(firebase_auth_.get(),
                                                  auth_data());
  ASSERT_FALSE(storage_ptr->stored_data().empty());
  id_token_listener.VerifyAndReset();
  auth_state_listener.VerifyAndReset();

  // Pause auth_impl->scheduler_ so HandleLoadedData()'s callback waits while
  // we simulate an intervening NotifyIdTokenListeners().
  struct SchedulerBlocker {
    Semaphore blocked{0};
    Semaphore allow{0};
    Semaphore done{0};
    std::atomic<bool> released{false};

    void ReleaseAndWait() {
      if (!released.exchange(true, std::memory_order_acq_rel)) {
        allow.Post();
        done.Wait();
      }
    }

    ~SchedulerBlocker() { ReleaseAndWait(); }
  } scheduler_blocker;

  auth_impl->scheduler_.Schedule(callback::NewCallback(
      [](SchedulerBlocker* blocker) {
        blocker->blocked.Post();
        blocker->allow.Wait();
        blocker->done.Post();
      },
      &scheduler_blocker));
  scheduler_blocker.blocked.Wait();

  auth_impl->user_data_persist->LoadUserData(auth_data());
  ScopedLoadRelease release_load(storage_ptr);
  storage_ptr->WaitForLoadStarted();
  storage_ptr->AllowLoadToFinish();

  // Drain UserSecureManager's FIFO scheduler so AssignLoadedData() and
  // HandleLoadedData()'s Schedule() call have completed.
  app::secure::UserSecureManager barrier_mgr(
      std::make_unique<BlockingUserSecureInternal>("",
                                                   /*block_on_load=*/false));
  Future<void> barrier_future = barrier_mgr.DeleteUserData("barrier");
  WaitForFuture(barrier_future);

  // Start a thread blocked in current_user() on CurrentUserBlockListener.
  size_t initial_listener_count = 0;
  {
    MutexLock lock(auth_data()->listeners_mutex);
    initial_listener_count = auth_data()->listeners.size();
  }
  bool observed_valid_user = false;
  std::string observed_uid;
  std::thread current_user_thread([&]() {
    User user = firebase_auth_->current_user();
    observed_valid_user = user.is_valid();
    if (observed_valid_user) {
      observed_uid = user.uid();
    }
  });
  while (true) {
    {
      MutexLock lock(auth_data()->listeners_mutex);
      if (auth_data()->listeners.size() > initial_listener_count) {
        break;
      }
    }
    std::this_thread::yield();
  }

  // Simulate IdTokenRefreshThread calling NotifyIdTokenListeners() first,
  // which clears persistent_cache_load_pending without notifying
  // AuthStateListeners.
  id_token_listener.ExpectChanges(2);
  auth_state_listener.ExpectChanges(1);
  NotifyIdTokenListeners(auth_data());
  EXPECT_FALSE(auth_data()->persistent_cache_load_pending.load(
      std::memory_order_acquire));

  // Release HandleLoadedData()'s callback and verify current_user() unblocks
  // with the restored user rather than deadlocking.
  scheduler_blocker.ReleaseAndWait();
  current_user_thread.join();
  DrainAuthScheduler(auth_data());
  storage_ptr->WaitForSave();

  EXPECT_TRUE(observed_valid_user);
  EXPECT_EQ(observed_uid, "persist_id");
}

// End-to-end regression test for #1771: persists a user, restarts App/Auth and
// immediately calls SignOut() after GetAuth(), then restarts again to verify
// the persisted user was deleted and is not restored.
TEST_F(AuthDesktopTest,
       SignOutImmediatelyAfterGetAuthDeletesPersistedUserAcrossRestart) {
  // Tear down the fixture's default Auth/App first so each session below is
  // the sole UserSecureManager owner and cleanly joins its shared scheduler on
  // scope exit.
  firebase_auth_.reset();
  firebase_app_.reset();

  // Provide a mock securetoken response in case Session 2's asynchronous load
  // reaches EnsureFreshToken() before SignOut() executes.
  FakeSetT fakes;
  fakes[std::string("https://securetoken.googleapis.com/v1/token?key=") +
        API_KEY] =
      FakeSuccessfulResponse("SecureTokenResponse",
                             "\"access_token\": \"refreshed_access_token\","
                             "\"expires_in\": \"3600\","
                             "\"token_type\": \"Bearer\","
                             "\"refresh_token\": \"refreshed_refresh_token\","
                             "\"id_token\": \"refreshed_id_token\","
                             "\"user_id\": \"persist_id\","
                             "\"project_id\": \"53101460582\"");
  InitializeConfigWithFakes(fakes);

  const char* kAppName = "signout_restart_test_app";
  AppOptions options = testing::MockAppOptions();
  options.set_app_id("com.firebase.test.issue1771");
  options.set_api_key(API_KEY);
  const std::string app_identifier =
      internal::CreateAppIdentifierFromOptions(options);

  // Ensure any persisted entry is cleaned up on exit (including failure paths)
  // so macOS/Windows host keystores are never polluted.
  struct ScopedStorageCleanup {
    std::string app_id;
    std::string app_name;
    ~ScopedStorageCleanup() {
      app::secure::UserSecureManager cleaner("auth", app_id.c_str());
      Future<void> delete_future = cleaner.DeleteUserData(app_name);
      while (delete_future.status() == kFutureStatusPending) {
      }
    }
  } cleanup{app_identifier, kAppName};

  // Session 1: persist a user to secure storage and shut down without signing
  // out.
  {
    std::unique_ptr<App> app(App::Create(options, kAppName));
    std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
    ASSERT_NE(nullptr, auth);
    AuthData* data = auth_data(auth.get());
    ASSERT_TRUE(WaitOnLoadPersistence(data));
    SetupAuthDataForPersist(data);
    auto* auth_impl = static_cast<AuthImpl*>(data->auth_impl);
    WaitForFuture(auth_impl->user_data_persist->SaveUserData(data));
  }

  // Confirm Session 1 actually persisted data so this test cannot pass
  // vacuously on headless CI environments without a working OS keystore.
  {
    app::secure::UserSecureManager verifier("auth", app_identifier.c_str());
    Future<std::string> check_future = verifier.LoadUserData(kAppName);
    while (check_future.status() == kFutureStatusPending) {
    }
    if (check_future.error() == app::secure::kNoEntry) {
      GTEST_SKIP() << "OS secure storage unavailable in this environment.";
    }
    ASSERT_EQ(check_future.error(), app::secure::kSuccess);
  }

  // Session 2: immediately SignOut() right after GetAuth().
  {
    std::unique_ptr<App> app(App::Create(options, kAppName));
    std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
    ASSERT_NE(nullptr, auth);
    auth->SignOut();
    EXPECT_FALSE(auth->current_user().is_valid());

    // Enqueue a LoadUserData() on the shared UserSecureManager scheduler after
    // SignOut() so we deterministically observe that DeleteUserData() ran.
    app::secure::UserSecureManager verifier("auth", app_identifier.c_str());
    {
      Future<std::string> check_future = verifier.LoadUserData(kAppName);
      while (check_future.status() == kFutureStatusPending) {
      }
      EXPECT_EQ(check_future.error(), app::secure::kNoEntry);
    }
    // Destroy Auth before verifier so verifier drops the scheduler refcount to
    // zero and joins the shared worker thread cleanly.
    auth.reset();
    app.reset();
  }

  // Session 3: restart and verify no persisted user is restored.
  {
    std::unique_ptr<App> app(App::Create(options, kAppName));
    std::unique_ptr<Auth> auth(Auth::GetAuth(app.get()));
    ASSERT_NE(nullptr, auth);
    EXPECT_FALSE(auth->current_user().is_valid());
  }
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

}  // namespace auth
}  // namespace firebase
