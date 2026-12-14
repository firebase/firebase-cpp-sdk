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

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <utility>

#include "app/rest/transport_curl.h"
#include "app/src/app_common.h"
#include "app/src/app_identifier.h"
#include "app/src/assert.h"
#include "app/src/function_registry.h"
#include "app/src/heartbeat/heartbeat_controller_desktop.h"
#include "app/src/include/firebase/app.h"
#include "auth/src/common.h"
#include "auth/src/data.h"
#include "auth/src/desktop/auth_data_handle.h"
#include "auth/src/desktop/auth_util.h"
#include "auth/src/desktop/authentication_result.h"
#include "auth/src/desktop/credential_impl.h"
#include "auth/src/desktop/promise.h"
#include "auth/src/desktop/rpcs/create_auth_uri_request.h"
#include "auth/src/desktop/rpcs/create_auth_uri_response.h"
#include "auth/src/desktop/rpcs/get_account_info_request.h"
#include "auth/src/desktop/rpcs/get_account_info_response.h"
#include "auth/src/desktop/rpcs/get_oob_confirmation_code_request.h"
#include "auth/src/desktop/rpcs/get_oob_confirmation_code_response.h"
#include "auth/src/desktop/rpcs/sign_up_new_user_request.h"
#include "auth/src/desktop/rpcs/sign_up_new_user_response.h"
#include "auth/src/desktop/rpcs/verify_assertion_request.h"
#include "auth/src/desktop/rpcs/verify_assertion_response.h"
#include "auth/src/desktop/rpcs/verify_custom_token_request.h"
#include "auth/src/desktop/rpcs/verify_custom_token_response.h"
#include "auth/src/desktop/rpcs/verify_password_request.h"
#include "auth/src/desktop/rpcs/verify_password_response.h"
#include "auth/src/desktop/sign_in_flow.h"
#include "auth/src/desktop/user_desktop.h"
#include "auth/src/desktop/user_view.h"
#include "auth/src/desktop/validate_credential.h"

namespace firebase {
namespace auth {

namespace {

std::atomic<int> g_min_retry_backoff_override_ms{0};
std::atomic<int> g_max_retry_backoff_override_ms{0};

template <typename ResultT>
Future<ResultT> DoSignInWithCredential(Promise<ResultT> promise,
                                       AuthData* const auth_data,
                                       const std::string& provider,
                                       const void* const raw_credential) {
  FIREBASE_ASSERT_RETURN(Future<ResultT>(), auth_data && raw_credential);

  if (!ValidateCredential(&promise, provider, raw_credential)) {
    return promise.LastResult();
  }

  auto request =
      CreateRequestFromCredential(auth_data, provider, raw_credential);

  if (provider == kEmailPasswordAuthProviderId) {
    CallAsync(auth_data, promise, std::move(request),
              PerformSignInFlow<VerifyPasswordResponse>);
  } else {
    CallAsync(auth_data, promise, std::move(request),
              PerformSignInFlow<VerifyAssertionResponse>);
  }

  return promise.LastResult();
}

}  // namespace

int ComputeRefreshWaitMs(std::time_t expiration_date, std::time_t now_sec) {
  if (expiration_date <= now_sec) {
    return 0;
  }
  const uint64_t delta_sec =
      static_cast<uint64_t>(expiration_date) - static_cast<uint64_t>(now_sec);
  if (delta_sec <= static_cast<uint64_t>(kTokenRefreshLeadSeconds)) {
    return 0;
  }
  constexpr uint64_t kMaxWaitSeconds =
      static_cast<uint64_t>(kMsPerTokenRefresh) /
      static_cast<uint64_t>(internal::kMillisecondsPerSecond);
  const uint64_t wait_sec =
      std::min<uint64_t>(delta_sec - kTokenRefreshLeadSeconds, kMaxWaitSeconds);
  return static_cast<int>(wait_sec * internal::kMillisecondsPerSecond);
}

std::string GetEmulatorUrl(const AuthData& auth_data) {
  if (!auth_data.auth_impl) {
    return "";
  }
  auto* auth_impl = static_cast<AuthImpl*>(auth_data.auth_impl);
  MutexLock lock(auth_impl->emulator_url_mutex_);
  return auth_impl->assigned_emulator_url;
}

void SetTokenRefreshBackoffForTesting(int min_delay_ms, int max_delay_ms) {
  g_min_retry_backoff_override_ms.store(min_delay_ms,
                                        std::memory_order_release);
  g_max_retry_backoff_override_ms.store(max_delay_ms,
                                        std::memory_order_release);
}

void* CreatePlatformAuth(App* const app) {
  FIREBASE_ASSERT_RETURN(nullptr, app);

  AuthImpl* const auth = new AuthImpl();
  auth->api_key = app->options().api_key();
  auth->app_name = app->name();

  // Check environment variables for emulator if set.
  if (std::getenv("USE_AUTH_EMULATOR") != nullptr) {
    auth->assigned_emulator_url.append(kEmulatorLocalHost);
    auth->assigned_emulator_url.append(":");
    if (std::getenv("AUTH_EMULATOR_PORT") == nullptr) {
      auth->assigned_emulator_url.append(kEmulatorPort);
    } else {
      auth->assigned_emulator_url.append(std::getenv("AUTH_EMULATOR_PORT"));
    }
    LogInfo("Using Auth Emulator: %s", auth->assigned_emulator_url.c_str());
  }

  return auth;
}

void InitializeFunctionRegistryListener(AuthData* auth_data);
void DestroyFunctionRegistryListener(AuthData* auth_data);

void LogHeartbeat(Auth* const auth) {
  if (auth && auth->auth_data_ && auth->auth_data_->app) {
    auth->auth_data_->app->LogHeartbeat();
  }
}

void IdTokenRefreshListener::OnIdTokenChanged(Auth* auth) {
  if (auth && auth->auth_data_) {
    ResetTokenRefreshCounter(auth->auth_data_);
  }
}

// This is the static version of GetAuthToken, with a function signature
// appropriate for the function registry.  It basically just calls the public
// GetAuthToken function on the current auth object.
bool Auth::GetAuthTokenForRegistry(App* app, void* /*unused*/, void* out) {
  Auth* auth = Auth::FindAuth(app);
  if (auth) {
    // Make sure the persistent cache is loaded.
    (void)auth->current_user();

    if (out) {
      auto result = static_cast<std::string*>(out);
      result->clear();
      UserView::TryRead(auth->auth_data_, [&](const UserView::Reader& user) {
        *result = user->id_token;
      });
    }
    return true;
  }
  return false;
}

// It basically just calls the public GetToken function on the current user and
// output the Future.
bool Auth::GetAuthTokenAsyncForRegistry(App* app, void* force_refresh,
                                        void* out) {
  Future<std::string>* out_future = static_cast<Future<std::string>*>(out);
  // Reset the future
  if (out_future) *out_future = Future<std::string>();
  bool* in_force_refresh = static_cast<bool*>(force_refresh);

  if (!app) return false;
  assert(force_refresh);

  Auth* auth = Auth::FindAuth(app);
  if (auth) {
    User user = auth->current_user();
    if (user.is_valid()) {
      Future<std::string> future = user.GetTokenInternal(
          *in_force_refresh, kInternalFn_GetTokenForFunctionRegistry);
      if (out_future) {
        *out_future = future;
      }
      return true;
    }
  }
  return false;
}

bool Auth::GetCurrentUserUidForRegistry(App* app, void* /*unused*/, void* out) {
  auto* out_string = static_cast<std::string*>(out);
  if (out_string) {
    // Reset the output regardless of outcome.
    out_string->clear();
  }

  Auth* auth = Auth::FindAuth(app);
  if (!auth) return false;

  User user = auth->current_user();
  if (!user.is_valid()) return false;

  if (out_string) {
    *out_string = user.uid();
  }
  return true;
}

bool Auth::StartTokenRefreshThreadForRegistry(App* app, void* /*unused*/,
                                              void* /*unused*/) {
  Auth* auth = Auth::FindAuth(app);
  if (auth) {
    EnableTokenAutoRefresh(auth->auth_data_);
    return true;
  }
  return false;
}

bool Auth::StopTokenRefreshThreadForRegistry(App* app, void* /*unused*/,
                                             void* /*unused*/) {
  Auth* auth = Auth::FindAuth(app);
  if (auth) {
    DisableTokenAutoRefresh(auth->auth_data_);
    return true;
  }
  return false;
}

using FunctionRegistryCallback = void (*)(void*);

void FunctionRegistryAuthStateListener::AddListener(
    FunctionRegistryCallback callback, void* context) {
  callbacks_.emplace_back(callback, context);
}

void FunctionRegistryAuthStateListener::RemoveListener(
    FunctionRegistryCallback callback, void* context) {
  Entry entry = {callback, context};

  auto iter = std::find(callbacks_.begin(), callbacks_.end(), entry);
  if (iter != callbacks_.end()) {
    callbacks_.erase(iter);
  }
}

void FunctionRegistryAuthStateListener::OnAuthStateChanged(Auth* auth) {
  for (const Entry& entry : callbacks_) {
    entry.first(entry.second);
  }
}

bool Auth::AddAuthStateListenerForRegistry(App* app, void* callback,
                                           void* context) {
  auto typed_callback = reinterpret_cast<FunctionRegistryCallback>(callback);

  Auth* auth = Auth::FindAuth(app);
  if (!auth) return false;

  auto auth_impl = static_cast<AuthImpl*>(auth->auth_data_->auth_impl);
  auth_impl->internal_listeners->AddListener(typed_callback, context);
  return true;
}

bool Auth::RemoveAuthStateListenerForRegistry(App* app, void* callback,
                                              void* context) {
  auto typed_callback = reinterpret_cast<FunctionRegistryCallback>(callback);

  Auth* auth = Auth::FindAuth(app);
  if (!auth) return false;

  auto auth_impl = static_cast<AuthImpl*>(auth->auth_data_->auth_impl);
  auth_impl->internal_listeners->RemoveListener(typed_callback, context);
  return true;
}

void Auth::InitPlatformAuth(AuthData* const auth_data) {
  firebase::rest::InitTransportCurl();
  auto* auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_impl->register_functions_ = [](App* app) {
    auto* registry = app->function_registry();
    if (!registry) {
      return;
    }
    registry->RegisterFunction(internal::FnAuthGetCurrentToken,
                               Auth::GetAuthTokenForRegistry);
    registry->RegisterFunction(internal::FnAuthGetCurrentUserUid,
                               Auth::GetCurrentUserUidForRegistry);
    registry->RegisterFunction(internal::FnAuthStartTokenListener,
                               Auth::StartTokenRefreshThreadForRegistry);
    registry->RegisterFunction(internal::FnAuthStopTokenListener,
                               Auth::StopTokenRefreshThreadForRegistry);
    registry->RegisterFunction(internal::FnAuthGetTokenAsync,
                               Auth::GetAuthTokenAsyncForRegistry);
    registry->RegisterFunction(internal::FnAuthAddAuthStateListener,
                               Auth::AddAuthStateListenerForRegistry);
    registry->RegisterFunction(internal::FnAuthRemoveAuthStateListener,
                               Auth::RemoveAuthStateListenerForRegistry);
  };

  // Register internal listeners before starting asynchronous persistence load
  // so completion callbacks never race with listener installation.
  InitializeTokenRefresher(auth_data);

  InitializeFunctionRegistryListener(auth_data);

  // Load existing UserData last.
  InitializeUserDataPersist(auth_data);
}

void RegisterPlatformAuthFunctions(AuthData* auth_data) {
  if (!auth_data || !auth_data->app || !auth_data->auth_impl) {
    return;
  }
  auto* auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  if (auth_impl->register_functions_) {
    auth_impl->register_functions_(auth_data->app);
  }
}

void UnregisterPlatformAuthFunctions(AuthData* auth_data) {
  if (!auth_data || !auth_data->app) {
    return;
  }
  auto* registry = auth_data->app->function_registry();
  if (!registry) {
    return;
  }
  registry->UnregisterFunction(internal::FnAuthRemoveAuthStateListener);
  registry->UnregisterFunction(internal::FnAuthAddAuthStateListener);
  registry->UnregisterFunction(internal::FnAuthGetCurrentToken);
  registry->UnregisterFunction(internal::FnAuthGetCurrentUserUid);
  registry->UnregisterFunction(internal::FnAuthStartTokenListener);
  registry->UnregisterFunction(internal::FnAuthStopTokenListener);
  registry->UnregisterFunction(internal::FnAuthGetTokenAsync);
}

void CancelPlatformAuth(AuthData* auth_data) {
  if (!auth_data || !auth_data->auth_impl) {
    return;
  }
  auto* auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_impl->token_refresh_thread.RequestShutdown();
  {
    MutexLock lock(auth_impl->active_request_mutex_);
    auth_impl->shutting_down_.store(true, std::memory_order_release);
    for (rest::Transport* transport : auth_impl->active_transports_) {
      if (transport) {
        transport->Cancel();
      }
    }
    for (const std::shared_ptr<Semaphore>& wakeup :
         auth_impl->active_app_check_wakeups_) {
      if (wakeup) {
        wakeup->Post();
      }
    }
  }
}

void Auth::DestroyPlatformAuth(AuthData* const auth_data) {
  FIREBASE_ASSERT_RETURN_VOID(auth_data);
  auto* auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);

  // Join workers in strict dependency order:
  // IdTokenRefreshThread -> local_event_scheduler_ -> scheduler_.
  DestroyTokenRefresher(auth_data);
  auth_impl->local_event_scheduler_.CancelAllAndShutdownWorkerThread();
  auth_impl->scheduler_.CancelAllAndShutdownWorkerThread();

  DestroyUserDataPersist(auth_data);
  DestroyFunctionRegistryListener(auth_data);

  // Clear remaining user listeners while zero background threads exist and
  // auth_impl is still valid.
  auth_data->ClearListeners();

  UserView::ClearUser(auth_data);

  delete auth_impl;
  auth_data->auth_impl = nullptr;
  firebase::rest::CleanupTransportCurl();
}

// RPCs
Future<AuthResult> Auth::SignInWithCustomToken(const char* custom_token) {
  Promise<AuthResult> promise(&auth_data_->future_impl,
                              kAuthFn_SignInWithCustomToken);
  if (!custom_token || strlen(custom_token) == 0) {
    FailPromise(&promise, kAuthErrorInvalidCustomToken);
    return promise.LastResult();
  }

  typedef VerifyCustomTokenRequest RequestT;
  // Note: std::make_unique is not supported by Visual Studio 2012, which is
  // among our target compilers.
  auto request = std::unique_ptr<RequestT>(  // NOLINT
      new RequestT(*auth_data_->app, GetApiKey(*auth_data_), custom_token));

  return CallAsync(auth_data_, promise, std::move(request),
                   PerformSignInFlow<VerifyCustomTokenResponse>);
}

Future<User> Auth::SignInWithCredential(const Credential& credential) {
  Promise<User> promise(&auth_data_->future_impl, kAuthFn_SignInWithCredential);
  if (!ValidateCredential(&promise, credential.provider(), credential.impl_)) {
    return promise.LastResult();
  }

  return DoSignInWithCredential(promise, auth_data_, credential.provider(),
                                credential.impl_);
}

Future<AuthResult> Auth::SignInWithProvider(FederatedAuthProvider* provider) {
  FIREBASE_ASSERT_RETURN(Future<AuthResult>(), provider);

  SafeFutureHandle<AuthResult> handle =
      auth_data_->future_impl.SafeAlloc<AuthResult>(kAuthFn_SignInWithProvider);
  auth_data_->future_impl.CompleteWithResult(
      handle, kAuthErrorUnimplemented,
      "Operation is not supported on non-mobile systems.",
      /*result=*/{});
  return MakeFuture(&auth_data_->future_impl, handle);
}

Future<AuthResult> Auth::SignInAnonymously() {
  Promise<AuthResult> promise(&auth_data_->future_impl,
                              kAuthFn_SignInAnonymously);

  // If user is already signed in anonymously, return immediately.
  bool is_anonymous = false;
  User* api_user_to_return = nullptr;
  UserView::TryRead(auth_data_, [&](const UserView::Reader& reader) {
    is_anonymous = reader->is_anonymous;
    api_user_to_return = &auth_data_->current_user;
  });

  if (is_anonymous) {
    AuthResult auth_result;
    auth_result.user = *api_user_to_return;
    promise.CompleteWithResult(auth_result);
    return promise.LastResult();
  }

  typedef SignUpNewUserRequest RequestT;
  auto request = std::unique_ptr<RequestT>(  // NOLINT
      new RequestT(*auth_data_->app, GetApiKey(*auth_data_)));

  return CallAsync(auth_data_, promise, std::move(request),
                   PerformSignInFlow<SignUpNewUserResponse>);
}

Future<AuthResult> Auth::SignInWithEmailAndPassword(
    const char* const email, const char* const password) {
  Promise<AuthResult> promise(&auth_data_->future_impl,
                              kAuthFn_SignInWithEmailAndPassword);
  if (!ValidateEmailAndPassword(&promise, email, password)) {
    return promise.LastResult();
  }

  typedef VerifyPasswordRequest RequestT;
  auto request = std::unique_ptr<RequestT>(  // NOLINT
      new RequestT(*auth_data_->app, GetApiKey(*auth_data_), email, password));

  return CallAsync(auth_data_, promise, std::move(request),
                   PerformSignInFlow<VerifyPasswordResponse>);
}

Future<AuthResult> Auth::CreateUserWithEmailAndPassword(
    const char* const email, const char* const password) {
  Promise<AuthResult> promise(&auth_data_->future_impl,
                              kAuthFn_CreateUserWithEmailAndPassword);
  if (!ValidateEmailAndPassword(&promise, email, password)) {
    return promise.LastResult();
  }

  typedef SignUpNewUserRequest RequestT;
  auto request = std::unique_ptr<RequestT>(  // NOLINT
      new RequestT(*auth_data_->app, GetApiKey(*auth_data_), email, password,
                   ""));

  return CallAsync(auth_data_, promise, std::move(request),
                   PerformSignInFlow<SignUpNewUserResponse>);
}

Future<AuthResult> Auth::SignInAndRetrieveDataWithCredential(
    const Credential& credential) {
  Promise<AuthResult> promise(&auth_data_->future_impl,
                              kAuthFn_SignInAndRetrieveDataWithCredential);
  return DoSignInWithCredential(promise, auth_data_, credential.provider(),
                                credential.impl_);
}

Future<Auth::FetchProvidersResult> Auth::FetchProvidersForEmail(
    const char* email) {
  Promise<FetchProvidersResult> promise(&auth_data_->future_impl,
                                        kAuthFn_FetchProvidersForEmail);
  if (!ValidateEmail(&promise, email)) {
    return promise.LastResult();
  }

  typedef CreateAuthUriRequest RequestT;
  auto request = std::unique_ptr<RequestT>(  // NOLINT
      new RequestT(*auth_data_->app, GetApiKey(*auth_data_), email));

  const auto callback =
      [](AuthDataHandle<FetchProvidersResult, RequestT>* handle) {
        const auto response = GetResponse<CreateAuthUriResponse>(
            handle->auth_data, *handle->request);
        if (response.IsSuccessful()) {
          FetchProvidersResult result;
          result.providers = response.providers();
          handle->promise.CompleteWithResult(result);
        } else {
          FailPromise(&handle->promise, response.error_code());
        }
      };

  return CallAsync(auth_data_, promise, std::move(request), callback);
}

Future<void> Auth::SendPasswordResetEmail(const char* email) {
  Promise<void> promise(&auth_data_->future_impl,
                        kAuthFn_SendPasswordResetEmail);
  if (!ValidateEmail(&promise, email)) {
    return promise.LastResult();
  }

  const char* language_code = nullptr;
  auto auth_impl = static_cast<AuthImpl*>(auth_data_->auth_impl);
  if (!auth_impl->language_code.empty()) {
    language_code = auth_impl->language_code.c_str();
  }

  typedef GetOobConfirmationCodeRequest RequestT;
  auto request = RequestT::CreateSendPasswordResetEmailRequest(
      *auth_data_->app, GetApiKey(*auth_data_), email, language_code);

  const auto callback = [](AuthDataHandle<void, RequestT>* handle) {
    const auto response = GetResponse<GetOobConfirmationCodeResponse>(
        handle->auth_data, *handle->request);
    if (response.IsSuccessful()) {
      handle->promise.Complete();
    } else {
      FailPromise(&handle->promise, response.error_code());
    }
  };

  return CallAsync(auth_data_, promise, std::move(request), callback);
}

void Auth::SignOut() {
  // No REST request. So we can do this in the main thread.
  AuthenticationResult::SignOut(auth_data_);
}

// AuthStateListener to wait for current_user() until persistent
// cache load is finished.
class CurrentUserBlockListener : public firebase::auth::AuthStateListener {
 public:
  CurrentUserBlockListener() : semaphore_(0) {}
  ~CurrentUserBlockListener() override {}

  void OnAuthStateChanged(Auth* auth) override { semaphore_.Post(); }

  void WaitForEvent() { semaphore_.Wait(); }

 private:
  Semaphore semaphore_;
};

User Auth::current_user() {
  if (!auth_data_) return User(nullptr);

  if (auth_data_->persistent_cache_load_pending.load(
          std::memory_order_acquire)) {
    // Add a listener and wait for the first trigger.
    CurrentUserBlockListener listener;
    AddAuthStateListener(&listener);
    // If the persistent cache has not been loaded, this waits until loading
    // finishes and OnAuthStateChanged() is triggered.
    // If it finished racing with the check above, OnAuthStateChanged() is
    // triggered synchronously inside AddAuthStateListener().
    listener.WaitForEvent();
    RemoveAuthStateListener(&listener);
  }

  {
    MutexLock lock(auth_data_->future_impl.mutex());
    if (auth_data_->user_impl == nullptr) {
      return User(nullptr);
    }
    return auth_data_->current_user;
  }
}

std::string Auth::language_code() const {
  if (!auth_data_) return "";
  auto auth_impl = static_cast<AuthImpl*>(auth_data_->auth_impl);
  return auth_impl->language_code;
}

void Auth::set_language_code(const char* language_code) {
  if (!auth_data_) return;

  auto auth_impl = static_cast<AuthImpl*>(auth_data_->auth_impl);
  std::string code;
  if (language_code != nullptr) {
    code.assign(language_code);
  }
  auth_impl->language_code = code;
}

void Auth::UseAppLanguage() {
  if (!auth_data_) return;
  auto auth_impl = static_cast<AuthImpl*>(auth_data_->auth_impl);
  std::string empty_string;
  auth_impl->language_code.assign(empty_string);
}

void Auth::UseEmulator(std::string host, uint32_t port) {
  if (!auth_data_ || !auth_data_->auth_impl) {
    return;
  }
  auto* auth_impl = static_cast<AuthImpl*>(auth_data_->auth_impl);
  MutexLock lock(auth_impl->emulator_url_mutex_);
  auth_impl->assigned_emulator_url = host;
  auth_impl->assigned_emulator_url.append(":");
  auth_impl->assigned_emulator_url.append(std::to_string(port));
  LogInfo("Using Auth Emulator: %s", auth_impl->assigned_emulator_url.c_str());
}

void InitializeTokenRefresher(AuthData* auth_data) {
  auto auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_impl->token_refresh_thread.Initialize(auth_data);
}

void DestroyTokenRefresher(AuthData* auth_data) {
  auto auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_impl->token_refresh_thread.Destroy();
}

void InitializeFunctionRegistryListener(AuthData* auth_data) {
  auto auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_impl->internal_listeners =
      std::make_unique<FunctionRegistryAuthStateListener>();
  auth_data->auth->AddAuthStateListener(auth_impl->internal_listeners.get());
}

void DestroyFunctionRegistryListener(AuthData* auth_data) {
  auto* auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  if (auth_impl->internal_listeners) {
    auth_data->auth->RemoveAuthStateListener(
        auth_impl->internal_listeners.get());
    auth_impl->internal_listeners.reset();
  }
}

void EnableTokenAutoRefresh(AuthData* auth_data) {
  if (!auth_data || !auth_data->auth_impl) {
    return;
  }
  auto* auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_impl->token_refresh_thread.EnableAuthRefresh();
}

void DisableTokenAutoRefresh(AuthData* auth_data) {
  if (!auth_data || !auth_data->auth_impl) {
    return;
  }
  // We don't actually directly stop the thread here - we just decrease the ref
  // count and it the thread will remove itself next time it fires, if it is
  // no longer needed.
  auto* auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_impl->token_refresh_thread.DisableAuthRefresh();
}

// Called automatically whenever anyone refreshes the auth token.
void ResetTokenRefreshCounter(AuthData* auth_data) {
  if (!auth_data || !auth_data->auth_impl) {
    return;
  }
  auto* auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_impl->token_refresh_thread.WakeThread();
}

void InitializeUserDataPersist(AuthData* auth_data) {
  auto auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_impl->user_data_persist = std::make_unique<UserDataPersist>(
      internal::CreateAppIdentifierFromOptions(auth_data->app->options())
          .c_str());

  auth_data->auth->AddAuthStateListener(auth_impl->user_data_persist.get());
  auth_impl->user_data_persist->LoadUserData(auth_data);
}

void DestroyUserDataPersist(AuthData* auth_data) {
  auto* auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  if (auth_impl->user_data_persist) {
    auth_data->auth->RemoveAuthStateListener(
        auth_impl->user_data_persist.get());
    auth_impl->user_data_persist.reset();
  }
}

void LoadFinishTriggerListeners(AuthData* auth_data) {
  MutexLock destructing_lock(auth_data->destructing_mutex);
  if (auth_data->destructing) {
    // If auth is destructing, abort.
    return;
  }
  // We would have to block other listener changes to protect race condition
  // on how many times a listener should be triggered. We would rely on first
  // listener trigger to flip the persistence loading bit.
  MutexLock lock(auth_data->listeners_mutex);
  NotifyAuthStateListeners(auth_data);
  NotifyIdTokenListeners(auth_data);
}

void IdTokenRefreshThread::WakeThread() {
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    wakeup_requested_ = true;
  }
  cv_.notify_one();
}

IdTokenRefreshThread::IdTokenRefreshThread()
    : ref_count_(0),
      is_shutting_down_(false),
      wakeup_requested_(false),
      auth(nullptr) {}

// Called once, at startup.
// Should only be used by the Auth object, on construction.
void IdTokenRefreshThread::Initialize(AuthData* auth_data) {
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    is_shutting_down_ = false;
    ref_count_ = 0;
    wakeup_requested_ = false;
    auth = auth_data->auth;
  }
  // Release state_mutex_ before AddIdTokenListener() to preserve the
  // listeners_mutex -> state_mutex_ rank order.
  auth->AddIdTokenListener(&token_refresh_listener_);
  // Offset the EnableTokenAutoRefresh() increment performed by
  // AddIdTokenListener() so the internal listener alone does not enable
  // background polling.
  DisableAuthRefresh();

  thread_ = firebase::Thread(
      [](IdTokenRefreshThread* refresh_thread) {
        Auth* auth_ptr = refresh_thread->auth;
        const int min_override =
            g_min_retry_backoff_override_ms.load(std::memory_order_acquire);
        const int max_override =
            g_max_retry_backoff_override_ms.load(std::memory_order_acquire);
        const int min_backoff_ms =
            (min_override > 0) ? min_override : kMinRetryBackoffMs;
        const int max_backoff_ms =
            (max_override > 0) ? max_override : kMaxRetryBackoffMs;
        ExponentialBackoff backoff(min_backoff_ms, max_backoff_ms);

        while (!refresh_thread->is_shutting_down()) {
          // Maintain lock order: state_mutex_ -> future_impl.mutex().
          std::unique_lock<std::mutex> state_lock(refresh_thread->state_mutex_);
          if (refresh_thread->is_shutting_down_) {
            break;
          }
          refresh_thread->wakeup_requested_ = false;
          auth_ptr->auth_data_->future_impl.mutex().Acquire();
          if (auth_ptr->auth_data_->user_impl != nullptr &&
              refresh_thread->ref_count_ > 0) {
            const std::time_t expiration_date =
                static_cast<UserView*>(auth_ptr->auth_data_->user_impl)
                    ->user_data()
                    .access_token_expiration_date;
            const int wait_ms =
                ComputeRefreshWaitMs(expiration_date, std::time(nullptr));

            if (wait_ms == 0) {
              // Use force_refresh == false so this coalesces with startup
              // Phase 2 or concurrent GetToken(false) calls.
              Future<std::string> future =
                  auth_ptr->auth_data_->current_user.GetTokenInternal(
                      /*force_refresh=*/false,
                      kInternalFn_GetTokenForRefresher);
              auth_ptr->auth_data_->future_impl.mutex().Release();
              state_lock.unlock();

              if (future.status() != kFutureStatusInvalid) {
                auto future_sem = std::make_shared<Semaphore>(0);
                future.OnCompletion(
                    [future_sem](
                        const firebase::Future<std::string>& /*result*/) {
                      future_sem->Post();
                    });
                future_sem->Wait();

                if (future.error() != 0) {
                  const int delay_ms = backoff.NextDelayMs();
                  std::unique_lock<std::mutex> wait_lock(
                      refresh_thread->state_mutex_);
                  if (!refresh_thread->is_shutting_down_) {
                    refresh_thread->wakeup_requested_ = false;
                    refresh_thread->cv_.wait_for(
                        wait_lock, std::chrono::milliseconds(delay_ms),
                        [refresh_thread]() {
                          return refresh_thread->is_shutting_down_ ||
                                 refresh_thread->wakeup_requested_;
                        });
                  }
                  continue;
                }
                backoff.Reset();
                std::time_t refreshed_expiration = 0;
                const bool has_user = UserView::TryRead(
                    auth_ptr->auth_data_, [&](const UserView::Reader& user) {
                      refreshed_expiration = user->access_token_expiration_date;
                    });
                if (has_user && ComputeRefreshWaitMs(refreshed_expiration,
                                                     std::time(nullptr)) == 0) {
                  std::unique_lock<std::mutex> wait_lock(
                      refresh_thread->state_mutex_);
                  if (!refresh_thread->is_shutting_down_) {
                    refresh_thread->wakeup_requested_ = false;
                    refresh_thread->cv_.wait_for(
                        wait_lock, std::chrono::milliseconds(min_backoff_ms),
                        [refresh_thread]() {
                          return refresh_thread->is_shutting_down_ ||
                                 refresh_thread->wakeup_requested_;
                        });
                  }
                }
              }
            } else {
              auth_ptr->auth_data_->future_impl.mutex().Release();
              refresh_thread->cv_.wait_for(
                  state_lock, std::chrono::milliseconds(wait_ms),
                  [refresh_thread]() {
                    return refresh_thread->is_shutting_down_ ||
                           refresh_thread->wakeup_requested_;
                  });
            }
          } else {
            auth_ptr->auth_data_->future_impl.mutex().Release();

            // No user or no active listeners, wait for a wakeup.
            refresh_thread->cv_.wait(state_lock, [refresh_thread]() {
              return refresh_thread->is_shutting_down_ ||
                     refresh_thread->wakeup_requested_;
            });
          }
        }
      },
      this);
}

void IdTokenRefreshThread::RequestShutdown() {
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    is_shutting_down_ = true;
    wakeup_requested_ = true;
  }
  cv_.notify_all();
}

// Only called by the system, when it's time to shut down the thread.
// Should only be used by the Auth object, on destruction.
void IdTokenRefreshThread::Destroy() {
  RequestShutdown();
  if (auth) {
    auth->RemoveIdTokenListener(&token_refresh_listener_);
  }

  if (thread_.Joinable()) {
    thread_.Join();
  }
}

void IdTokenRefreshThread::EnableAuthRefresh() {
  bool should_notify = false;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    ref_count_++;
    if (ref_count_ == 1) {
      wakeup_requested_ = true;
      should_notify = true;
    }
  }
  if (should_notify) {
    cv_.notify_one();
  }
}

void IdTokenRefreshThread::DisableAuthRefresh() {
  std::lock_guard<std::mutex> lock(state_mutex_);
  ref_count_--;
}

}  // namespace auth
}  // namespace firebase
