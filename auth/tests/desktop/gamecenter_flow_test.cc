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

#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/rest/request.h"
#include "app/rest/response.h"
#include "app/rest/transport_builder.h"
#include "app/rest/transport_interface.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/future.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/no_destructor.h"
#include "app/src/reference_counted_future_impl.h"
#include "app/src/secure/user_secure_internal.h"
#include "app/src/secure/user_secure_manager.h"
#include "app/src/semaphore.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "auth/src/common.h"
#include "auth/src/desktop/auth_providers/gamecenter_auth_credential.h"
#include "auth/src/desktop/user_desktop.h"
#include "auth/src/include/firebase/auth.h"
#include "auth/src/include/firebase/auth/credential.h"
#include "auth/src/include/firebase/auth/types.h"
#include "auth/src/include/firebase/auth/user.h"
#include "auth/tests/desktop/test_utils.h"
#include "auth/user_data_generated.h"
#include "flatbuffers/flatbuffers.h"
#include "flatbuffers/stl_emulation.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace firebase {
namespace auth {
namespace {

using test::AuthStateChangesCounter;
using test::IdTokenChangesCounter;
using test::SleepUponDestruction;
using test::WaitForFuture;
using ::testing::HasSubstr;
using ::testing::Not;

struct CapturedRequest {
  std::string url;
  std::string method;
  std::map<std::string, std::string> headers;
  std::string body;
};

struct ScriptedResponse {
  int status_code = 200;
  std::string body;
};

struct TransportState {
  Mutex mutex;
  std::deque<ScriptedResponse> responses;
  std::vector<CapturedRequest> requests;
};

Mutex& GetTransportMutex() {
  static NoDestructor<Mutex> mutex;
  return *mutex;
}

TransportState* g_active_transport_state = nullptr;

class RecordingTransport : public rest::Transport {
 private:
  void PerformInternal(
      rest::Request* request, rest::Response* response,
      flatbuffers::unique_ptr<rest::Controller>* /*controller_out*/) override {
    CapturedRequest captured;
    captured.url = request->options().url;
    captured.method = request->options().method;
    captured.headers = request->options().header;
    request->ReadBodyIntoString(&captured.body);

    ScriptedResponse scripted;
    scripted.status_code = 500;
    scripted.body =
        "{\"error\":{\"code\":500,\"message\":\"UNEXPECTED_REQUEST\"}}";
    {
      MutexLock global_lock(GetTransportMutex());
      if (g_active_transport_state != nullptr) {
        MutexLock state_lock(g_active_transport_state->mutex);
        g_active_transport_state->requests.push_back(std::move(captured));
        if (!g_active_transport_state->responses.empty()) {
          scripted = std::move(g_active_transport_state->responses.front());
          g_active_transport_state->responses.pop_front();
        }
      }
    }

    const std::string status_line =
        "HTTP/1.1 " + std::to_string(scripted.status_code) + " OK\r\n";
    response->ProcessHeader(status_line.c_str(), status_line.size());
    response->ProcessHeader("\r\n", 2);
    if (!scripted.body.empty()) {
      response->ProcessBody(scripted.body.c_str(), scripted.body.size());
    }
    response->MarkCompleted();
    request->MarkCompleted();
  }
};

flatbuffers::unique_ptr<rest::Transport> CreateRecordingTransport() {
  return flatbuffers::unique_ptr<rest::Transport>(new RecordingTransport());
}

struct FakeStorageState {
  Mutex mutex;
  Semaphore save_sem{0};
  std::map<std::string, std::string> data;
};

class InMemoryUserSecureInternal : public app::secure::UserSecureInternal {
 public:
  explicit InMemoryUserSecureInternal(std::shared_ptr<FakeStorageState> state)
      : state_(std::move(state)) {}

  std::string LoadUserData(const std::string& app_name) override {
    MutexLock lock(state_->mutex);
    const auto it = state_->data.find(app_name);
    return it != state_->data.end() ? it->second : std::string();
  }

  void SaveUserData(const std::string& app_name,
                    const std::string& user_data) override {
    {
      MutexLock lock(state_->mutex);
      state_->data[app_name] = user_data;
    }
    state_->save_sem.Post();
  }

  void DeleteUserData(const std::string& app_name) override {
    MutexLock lock(state_->mutex);
    state_->data.erase(app_name);
  }

  void DeleteAllData() override {
    MutexLock lock(state_->mutex);
    state_->data.clear();
  }

 private:
  std::shared_ptr<FakeStorageState> state_;
};

GameCenterAssertion MakeValidAssertion() {
  GameCenterAssertion assertion;
  assertion.team_player_id = "T:team-player-111";
  assertion.game_player_id = "G:game-player-222";
  assertion.public_key_url =
      "https://static.gc.apple.com/public-key/gc-prod-11.cer";
  assertion.signature = "c2lnbmF0dXJlX2RhdGE";
  assertion.salt = "c2FsdF9kYXRh";
  assertion.timestamp = 1735689600123ULL;
  assertion.display_name = "AcePlayer";
  assertion.bundle_id = "com.example.gamecenter.macos";
  return assertion;
}

std::string MakeSignInWithGameCenterSuccessJson(
    const std::string& uid, const std::string& id_token = "gc_id_token",
    const std::string& refresh_token = "gc_refresh_token",
    bool is_new_user = true) {
  return std::string("{") + "\"localId\": \"" + uid + "\"," +
         "\"idToken\": \"" + id_token + "\"," + "\"refreshToken\": \"" +
         refresh_token + "\"," + "\"expiresIn\": \"3600\"," +
         "\"isNewUser\": " + (is_new_user ? "true" : "false") + "," +
         "\"displayName\": \"AcePlayer\"," +
         "\"teamPlayerId\": \"T:team-player-111\"," +
         "\"gamePlayerId\": \"G:game-player-222\"" + "}";
}

std::string MakeGetAccountInfoJson(const std::string& uid,
                                   const std::string& provider_user_info_json) {
  return std::string(
             "{"
             "  \"kind\": \"identitytoolkit#GetAccountInfoResponse\","
             "  \"users\": ["
             "    {"
             "      \"localId\": \"") +
         uid +
         "\","
         "      \"displayName\": \"AcePlayer\","
         "      \"validSince\": \"1700000000\","
         "      \"lastLoginAt\": \"1735689600000\","
         "      \"createdAt\": \"1735689500000\","
         "      \"providerUserInfo\": [" +
         provider_user_info_json +
         "]"
         "    }"
         "  ]"
         "}";
}

std::string MakeGameCenterProviderInfoJson() {
  return "{"
         "  \"providerId\": \"gc.apple.com\","
         "  \"federatedId\": \"G:game-player-222\","
         "  \"rawId\": \"G:game-player-222\","
         "  \"displayName\": \"AcePlayer\""
         "}";
}

std::string MakeBackendErrorJson(const std::string& message) {
  return std::string(
             "{"
             "  \"error\": {"
             "    \"code\": 400,"
             "    \"message\": \"") +
         message +
         "\","
         "    \"errors\": [{\"reason\": \"invalid\"}]"
         "  }"
         "}";
}

class GameCenterFlowTest : public ::testing::Test {
 protected:
  void SetUp() override {
    transport_state_ = std::make_unique<TransportState>();
    {
      MutexLock lock(GetTransportMutex());
      g_active_transport_state = transport_state_.get();
    }
    rest::SetTransportBuilder(CreateRecordingTransport);

    // Use unique AppOptions so this test never collides with OS keychain slots
    // written by other tests running in parallel under ctest -j.
    AppOptions options = testing::MockAppOptions();
    options.set_app_id("com.firebase.test.gamecenter_flow_test");
    options.set_package_name("com.firebase.test.gamecenter_flow_test");
    options.set_project_id("test-gamecenter-flow-project");
    app_.reset(testing::CreateApp(options));
    auth_.reset(Auth::GetAuth(app_.get()));
    ASSERT_NE(auth_.get(), nullptr);

    // Install in-memory persistence immediately to avoid D-Bus/libsecret and
    // drain initial persistent cache load deterministically.
    storage_state_ = std::make_shared<FakeStorageState>();
    UserDataPersist::SetUserSecureManagerForTesting(
        auth_.get(),
        std::make_unique<InMemoryUserSecureInternal>(storage_state_));
    ClearCapturedRequests();
  }

  void TearDown() override {
    // Destroy Auth first to stop scheduler threads before tearing down App and
    // the custom REST transport.
    auth_.reset();
    app_.reset();
    rest::SetTransportBuilder(nullptr);
    {
      MutexLock lock(GetTransportMutex());
      g_active_transport_state = nullptr;
    }
    transport_state_.reset();
  }

  void EnqueueResponse(const std::string& body, int status_code = 200) {
    MutexLock lock(transport_state_->mutex);
    transport_state_->responses.push_back(ScriptedResponse{status_code, body});
  }

  std::vector<CapturedRequest> GetCapturedRequests() {
    MutexLock lock(transport_state_->mutex);
    return transport_state_->requests;
  }

  void ClearCapturedRequests() {
    MutexLock lock(transport_state_->mutex);
    transport_state_->requests.clear();
  }

  std::unique_ptr<TransportState> transport_state_;
  std::shared_ptr<FakeStorageState> storage_state_;
  std::unique_ptr<App> app_;
  std::unique_ptr<Auth> auth_;
};

TEST_F(GameCenterFlowTest, SignInWithCredentialSuccess) {
  EnqueueResponse(MakeSignInWithGameCenterSuccessJson("gc_uid_1"));
  EnqueueResponse(
      MakeGetAccountInfoJson("gc_uid_1", MakeGameCenterProviderInfoJson()));

  AuthStateChangesCounter auth_state_counter;
  IdTokenChangesCounter id_token_counter;
  auth_->AddAuthStateListener(&auth_state_counter);
  auth_->AddIdTokenListener(&id_token_counter);
  // Adding listeners invokes them once with initial state, then once on sign-in
  // (plus token change on sign-in).
  auth_state_counter.ExpectChanges(2);
  id_token_counter.ExpectChanges(2);

  const Credential credential =
      InternalAuthResultProvider::CreateGameCenterCredential(
          MakeValidAssertion());
  {
    SleepUponDestruction sleep_for_listeners;
    const User user = WaitForFuture(auth_->SignInWithCredential(credential));
    EXPECT_TRUE(user.is_valid());
    EXPECT_EQ("gc_uid_1", user.uid());
    EXPECT_FALSE(user.is_anonymous());

    const std::vector<UserInfoInterface> providers = user.provider_data();
    ASSERT_EQ(1U, providers.size());
    EXPECT_EQ(GameCenterAuthProvider::kProviderId, providers[0].provider_id());
  }

  auth_->RemoveAuthStateListener(&auth_state_counter);
  auth_->RemoveIdTokenListener(&id_token_counter);
  auth_state_counter.VerifyAndReset();
  id_token_counter.VerifyAndReset();

  const std::vector<CapturedRequest> requests = GetCapturedRequests();
  ASSERT_EQ(2U, requests.size());
  EXPECT_THAT(requests[0].url, HasSubstr("signInWithGameCenter?key="));
  EXPECT_THAT(requests[1].url, HasSubstr("getAccountInfo?key="));

  const auto bundle_it = requests[0].headers.find("X-Ios-Bundle-Identifier");
  ASSERT_NE(bundle_it, requests[0].headers.end());
  EXPECT_EQ("com.example.gamecenter.macos", bundle_it->second);
  EXPECT_THAT(requests[0].body, Not(HasSubstr("idToken")));
  EXPECT_THAT(requests[0].body, Not(HasSubstr("returnSecureToken")));
}

TEST_F(GameCenterFlowTest, SignInAndRetrieveDataWithCredentialSuccess) {
  EnqueueResponse(MakeSignInWithGameCenterSuccessJson("gc_uid_2"));
  EnqueueResponse(
      MakeGetAccountInfoJson("gc_uid_2", MakeGameCenterProviderInfoJson()));

  const Credential credential =
      InternalAuthResultProvider::CreateGameCenterCredential(
          MakeValidAssertion());
  const AuthResult result =
      WaitForFuture(auth_->SignInAndRetrieveDataWithCredential(credential));

  EXPECT_TRUE(result.user.is_valid());
  EXPECT_EQ("gc_uid_2", result.user.uid());
  EXPECT_EQ(GameCenterAuthProvider::kProviderId,
            result.additional_user_info.provider_id);
  EXPECT_EQ("", result.additional_user_info.user_name);

  const std::vector<CapturedRequest> requests = GetCapturedRequests();
  ASSERT_EQ(2U, requests.size());
  EXPECT_THAT(requests[0].url, HasSubstr("signInWithGameCenter?key="));
  EXPECT_THAT(requests[1].url, HasSubstr("getAccountInfo?key="));
}

TEST_F(GameCenterFlowTest, RejectsMalformedCredentialBeforeNetworkCall) {
  GameCenterAssertion invalid_assertion = MakeValidAssertion();
  invalid_assertion.team_player_id.clear();

  const Credential credential =
      InternalAuthResultProvider::CreateGameCenterCredential(invalid_assertion);
  WaitForFuture(auth_->SignInWithCredential(credential),
                kAuthErrorInvalidCredential);

  EXPECT_TRUE(GetCapturedRequests().empty());
}

TEST_F(GameCenterFlowTest, RejectsOAuthCredentialSpoofingGameCenterProvider) {
  const Credential spoofed_credential =
      OAuthProvider::GetCredential(GameCenterAuthProvider::kProviderId,
                                   "fake_id_token", "fake_access_token");
  ASSERT_TRUE(spoofed_credential.is_valid());
  EXPECT_EQ(GameCenterAuthProvider::kProviderId, spoofed_credential.provider());

  // Sign-in entry points must reject without type confusion or HTTP traffic.
  WaitForFuture(auth_->SignInWithCredential(spoofed_credential),
                kAuthErrorInvalidCredential);
  WaitForFuture(auth_->SignInAndRetrieveDataWithCredential(spoofed_credential),
                kAuthErrorInvalidCredential);
  EXPECT_TRUE(GetCapturedRequests().empty());

  // Sign in anonymously so User::LinkWithCredential and reauth entry points can
  // also be exercised with the spoofed OAuthCredential.
  EnqueueResponse(
      "{"
      "  \"localId\": \"anon_spoof_uid\","
      "  \"idToken\": \"anon_spoof_id_token\","
      "  \"refreshToken\": \"anon_spoof_refresh_token\","
      "  \"expiresIn\": \"3600\""
      "}");
  EnqueueResponse(MakeGetAccountInfoJson("anon_spoof_uid", ""));
  const AuthResult anon_result = WaitForFuture(auth_->SignInAnonymously());
  ASSERT_TRUE(anon_result.user.is_valid());
  ASSERT_TRUE(storage_state_->save_sem.TimedWait(5000));
  ClearCapturedRequests();

  User user = auth_->current_user();
  WaitForFuture(user.LinkWithCredential(spoofed_credential),
                kAuthErrorInvalidCredential);
  WaitForFuture(user.Reauthenticate(spoofed_credential),
                kAuthErrorInvalidCredential);
  WaitForFuture(user.ReauthenticateAndRetrieveData(spoofed_credential),
                kAuthErrorInvalidCredential);
  EXPECT_TRUE(GetCapturedRequests().empty());
}

TEST_F(GameCenterFlowTest, LinkAnonymousUserToGameCenterAndPersistsData) {
  // 1. Sign in anonymously.
  EnqueueResponse(
      "{"
      "  \"localId\": \"anon_uid_1\","
      "  \"idToken\": \"anon_id_token\","
      "  \"refreshToken\": \"anon_refresh_token\","
      "  \"expiresIn\": \"3600\""
      "}");
  EnqueueResponse(MakeGetAccountInfoJson("anon_uid_1", ""));

  const AuthResult anon_result = WaitForFuture(auth_->SignInAnonymously());
  ASSERT_TRUE(anon_result.user.is_valid());
  EXPECT_TRUE(anon_result.user.is_anonymous());
  // Wait for the initial anonymous sign-in save.
  ASSERT_TRUE(storage_state_->save_sem.TimedWait(5000));
  ClearCapturedRequests();

  // 2. Link Game Center credential to the same UID.
  EnqueueResponse(MakeSignInWithGameCenterSuccessJson(
      "anon_uid_1", "linked_id_token", "linked_refresh_token",
      /*is_new_user=*/false));
  EnqueueResponse(
      MakeGetAccountInfoJson("anon_uid_1", MakeGameCenterProviderInfoJson()));

  User user = auth_->current_user();
  const Credential gc_credential =
      InternalAuthResultProvider::CreateGameCenterCredential(
          MakeValidAssertion());
  const AuthResult link_result =
      WaitForFuture(user.LinkWithCredential(gc_credential));

  EXPECT_TRUE(link_result.user.is_valid());
  EXPECT_EQ("anon_uid_1", link_result.user.uid());
  EXPECT_FALSE(link_result.user.is_anonymous());
  ASSERT_EQ(1U, link_result.user.provider_data().size());
  EXPECT_EQ(GameCenterAuthProvider::kProviderId,
            link_result.user.provider_data()[0].provider_id());

  // Verify the link RPC sent the anonymous user's fresh idToken and no
  // returnSecureToken.
  const std::vector<CapturedRequest> requests = GetCapturedRequests();
  ASSERT_EQ(2U, requests.size());
  EXPECT_THAT(requests[0].url, HasSubstr("signInWithGameCenter?key="));
  EXPECT_THAT(requests[0].body, HasSubstr("\"idToken\": \"anon_id_token\""));
  EXPECT_THAT(requests[0].body, Not(HasSubstr("returnSecureToken")));

  // Verify TriggerSaveUserFlow persisted the upgraded user (is_anonymous=false
  // and gc.apple.com in provider_data) even though the UID did not change.
  ASSERT_TRUE(storage_state_->save_sem.TimedWait(5000));
  std::string encoded_saved;
  {
    MutexLock lock(storage_state_->mutex);
    encoded_saved = storage_state_->data[app_->name()];
  }
  ASSERT_FALSE(encoded_saved.empty());

  std::string binary_saved;
  ASSERT_TRUE(app::secure::UserSecureManager::AsciiToBinary(encoded_saved,
                                                            &binary_saved));
  flatbuffers::Verifier verifier(
      reinterpret_cast<const uint8_t*>(binary_saved.data()),
      binary_saved.size());
  ASSERT_TRUE(VerifyUserDataDesktopBuffer(verifier));

  const UserDataDesktop* persisted = GetUserDataDesktop(binary_saved.data());
  ASSERT_NE(persisted, nullptr);
  EXPECT_EQ("anon_uid_1", persisted->uid()->str());
  EXPECT_FALSE(persisted->is_anonymous());
  ASSERT_NE(persisted->provider_data(), nullptr);
  ASSERT_EQ(1U, persisted->provider_data()->size());
  EXPECT_EQ(GameCenterAuthProvider::kProviderId,
            persisted->provider_data()->Get(0)->provider_id()->str());
}

TEST_F(GameCenterFlowTest, LinkFailsPreFlightWhenAlreadyLinked) {
  EnqueueResponse(MakeSignInWithGameCenterSuccessJson("gc_uid_linked"));
  EnqueueResponse(MakeGetAccountInfoJson("gc_uid_linked",
                                         MakeGameCenterProviderInfoJson()));
  WaitForFuture(auth_->SignInWithCredential(
      InternalAuthResultProvider::CreateGameCenterCredential(
          MakeValidAssertion())));
  ClearCapturedRequests();

  User user = auth_->current_user();
  WaitForFuture(user.LinkWithCredential(
                    InternalAuthResultProvider::CreateGameCenterCredential(
                        MakeValidAssertion())),
                kAuthErrorProviderAlreadyLinked);
  EXPECT_TRUE(GetCapturedRequests().empty());
}

TEST_F(GameCenterFlowTest, LinkMapsFederatedUserAlreadyLinkedError) {
  EnqueueResponse(
      "{"
      "  \"localId\": \"anon_uid_2\","
      "  \"idToken\": \"anon_id_token_2\","
      "  \"refreshToken\": \"anon_refresh_token_2\","
      "  \"expiresIn\": \"3600\""
      "}");
  EnqueueResponse(MakeGetAccountInfoJson("anon_uid_2", ""));
  WaitForFuture(auth_->SignInAnonymously());
  ClearCapturedRequests();

  EnqueueResponse(MakeBackendErrorJson("FEDERATED_USER_ID_ALREADY_LINKED"),
                  400);

  User user = auth_->current_user();
  WaitForFuture(user.LinkWithCredential(
                    InternalAuthResultProvider::CreateGameCenterCredential(
                        MakeValidAssertion())),
                kAuthErrorCredentialAlreadyInUse);
}

TEST_F(GameCenterFlowTest, ReauthenticateSuccessAndUserMismatch) {
  EnqueueResponse(MakeSignInWithGameCenterSuccessJson("gc_uid_reauth"));
  EnqueueResponse(MakeGetAccountInfoJson("gc_uid_reauth",
                                         MakeGameCenterProviderInfoJson()));
  WaitForFuture(auth_->SignInWithCredential(
      InternalAuthResultProvider::CreateGameCenterCredential(
          MakeValidAssertion())));
  ClearCapturedRequests();

  // Matching UID succeeds via Reauthenticate.
  EnqueueResponse(MakeSignInWithGameCenterSuccessJson(
      "gc_uid_reauth", "reauth_token_1", "reauth_refresh_1",
      /*is_new_user=*/false));
  EnqueueResponse(MakeGetAccountInfoJson("gc_uid_reauth",
                                         MakeGameCenterProviderInfoJson()));

  User user = auth_->current_user();
  WaitForFuture(user.Reauthenticate(
      InternalAuthResultProvider::CreateGameCenterCredential(
          MakeValidAssertion())));

  std::vector<CapturedRequest> requests = GetCapturedRequests();
  ASSERT_EQ(2U, requests.size());
  EXPECT_THAT(requests[0].url, HasSubstr("signInWithGameCenter?key="));
  EXPECT_THAT(requests[0].body, Not(HasSubstr("idToken")));
  EXPECT_THAT(requests[0].body, Not(HasSubstr("returnSecureToken")));
  ClearCapturedRequests();

  // Matching UID succeeds via ReauthenticateAndRetrieveData.
  EnqueueResponse(MakeSignInWithGameCenterSuccessJson(
      "gc_uid_reauth", "reauth_token_2", "reauth_refresh_2",
      /*is_new_user=*/false));
  EnqueueResponse(MakeGetAccountInfoJson("gc_uid_reauth",
                                         MakeGameCenterProviderInfoJson()));

  const AuthResult reauth_result =
      WaitForFuture(user.ReauthenticateAndRetrieveData(
          InternalAuthResultProvider::CreateGameCenterCredential(
              MakeValidAssertion())));
  EXPECT_EQ("gc_uid_reauth", reauth_result.user.uid());
  EXPECT_EQ(GameCenterAuthProvider::kProviderId,
            reauth_result.additional_user_info.provider_id);
  EXPECT_EQ("", reauth_result.additional_user_info.user_name);
  ClearCapturedRequests();

  // Mismatched UID fails with kAuthErrorUserMismatch and preserves current
  // signed-in user.
  EnqueueResponse(MakeSignInWithGameCenterSuccessJson(
      "different_uid_999", "other_token", "other_refresh",
      /*is_new_user=*/true));
  EnqueueResponse(MakeGetAccountInfoJson("different_uid_999",
                                         MakeGameCenterProviderInfoJson()));

  WaitForFuture(user.Reauthenticate(
                    InternalAuthResultProvider::CreateGameCenterCredential(
                        MakeValidAssertion())),
                kAuthErrorUserMismatch);
  EXPECT_TRUE(auth_->current_user().is_valid());
  EXPECT_EQ("gc_uid_reauth", auth_->current_user().uid());
}

TEST_F(GameCenterFlowTest, UnlinkGameCenterProvider) {
  EnqueueResponse(MakeSignInWithGameCenterSuccessJson("gc_uid_unlink"));
  EnqueueResponse(MakeGetAccountInfoJson("gc_uid_unlink",
                                         MakeGameCenterProviderInfoJson()));
  WaitForFuture(auth_->SignInWithCredential(
      InternalAuthResultProvider::CreateGameCenterCredential(
          MakeValidAssertion())));
  ClearCapturedRequests();

  EnqueueResponse(
      "{"
      "  \"localId\": \"gc_uid_unlink\","
      "  \"displayName\": \"AcePlayer\","
      "  \"providerUserInfo\": []"
      "}");

  User user = auth_->current_user();
  const AuthResult unlink_result =
      WaitForFuture(user.Unlink(GameCenterAuthProvider::kProviderId));
  EXPECT_TRUE(unlink_result.user.is_valid());
  EXPECT_TRUE(unlink_result.user.provider_data().empty());

  const std::vector<CapturedRequest> requests = GetCapturedRequests();
  ASSERT_EQ(1U, requests.size());
  EXPECT_THAT(requests[0].url, HasSubstr("setAccountInfo?key="));
  EXPECT_THAT(requests[0].body, HasSubstr("deleteProvider"));
  EXPECT_THAT(requests[0].body, HasSubstr("gc.apple.com"));
}

TEST_F(GameCenterFlowTest, CleanupInvalidatesLastResultWithoutDeadlock) {
  ReferenceCountedFutureImpl* future_api = GetCredentialFutureImpl();
  ASSERT_NE(future_api, nullptr);

  const SafeFutureHandle<Credential> handle =
      future_api->SafeAlloc<Credential>(kCredentialFn_GameCenterGetCredential);
  Future<Credential> held_future = MakeFuture(future_api, handle);
  const FutureHandleId handle_id = handle.get().id();

  EXPECT_EQ(kFutureStatusPending,
            GameCenterAuthProvider::GetCredentialLastResult().status());

  // Simulate ~Auth() calling CleanupCredentialFutureImpl() while a GameKit
  // async request is still in flight.
  CleanupCredentialFutureImpl();
  EXPECT_EQ(kFutureStatusInvalid,
            GameCenterAuthProvider::GetCredentialLastResult().status());

  // Complete from a background thread using a detached FutureHandle(handle_id)
  // while the caller waits with kWaitTimeoutInfinite.
  std::thread completer([handle_id]() {
    ReferenceCountedFutureImpl* api = GetCredentialFutureImpl();
    const SafeFutureHandle<Credential> detached_handle{FutureHandle(handle_id)};
    Credential cred = InternalAuthResultProvider::CreateGameCenterCredential(
        MakeValidAssertion());
    api->CompleteWithResult(detached_handle, kAuthErrorNone, "", cred);
  });

  EXPECT_TRUE(held_future.Wait(FutureBase::kWaitTimeoutInfinite));
  completer.join();

  EXPECT_EQ(kFutureStatusComplete, held_future.status());
  EXPECT_EQ(kAuthErrorNone, held_future.error());
  ASSERT_NE(held_future.result(), nullptr);
  EXPECT_TRUE(held_future.result()->is_valid());
  EXPECT_EQ(GameCenterAuthProvider::kProviderId,
            held_future.result()->provider());
}

TEST_F(GameCenterFlowTest, ReentrantCleanupInsideOnCompletionDoesNotDeadlock) {
  ReferenceCountedFutureImpl* future_api = GetCredentialFutureImpl();
  const SafeFutureHandle<Credential> handle =
      future_api->SafeAlloc<Credential>(kCredentialFn_GameCenterGetCredential);
  Future<Credential> future = MakeFuture(future_api, handle);

  Semaphore callback_done(0);
  future.OnCompletion([&callback_done](const Future<Credential>& completed) {
    EXPECT_EQ(kAuthErrorNone, completed.error());
    CleanupCredentialFutureImpl();
    callback_done.Post();
  });

  Credential cred = InternalAuthResultProvider::CreateGameCenterCredential(
      MakeValidAssertion());
  future_api->CompleteWithResult(handle, kAuthErrorNone, "", cred);

  EXPECT_TRUE(callback_done.TimedWait(5000));
  EXPECT_EQ(kFutureStatusInvalid,
            GameCenterAuthProvider::GetCredentialLastResult().status());
}

TEST_F(GameCenterFlowTest, ConcurrentGetCredentialLastResultIsThreadSafe) {
  constexpr int kIterations = 200;
  std::atomic<bool> stop{false};

  std::thread reader([&stop]() {
    while (!stop.load(std::memory_order_relaxed)) {
      Future<Credential> last =
          GameCenterAuthProvider::GetCredentialLastResult();
      const FutureStatus status = last.status();
      EXPECT_TRUE(status == kFutureStatusInvalid ||
                  status == kFutureStatusPending ||
                  status == kFutureStatusComplete);
    }
  });

  std::thread cleaner([&stop]() {
    while (!stop.load(std::memory_order_relaxed)) {
      CleanupCredentialFutureImpl();
    }
  });

  ReferenceCountedFutureImpl* future_api = GetCredentialFutureImpl();
  for (int i = 0; i < kIterations; ++i) {
    const SafeFutureHandle<Credential> handle =
        future_api->SafeAlloc<Credential>(
            kCredentialFn_GameCenterGetCredential);
    Future<Credential> held = MakeFuture(future_api, handle);
    future_api->Complete(handle, kAuthErrorCancelled, "cancelled");
    EXPECT_EQ(kFutureStatusComplete, held.status());
  }

  stop.store(true, std::memory_order_relaxed);
  reader.join();
  cleaner.join();
  CleanupCredentialFutureImpl();
}

}  // namespace
}  // namespace auth
}  // namespace firebase
