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
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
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
#include "auth/src/desktop/rpcs/email_link_sign_in_request.h"
#include "auth/src/desktop/rpcs/email_link_sign_in_response.h"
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
#include "auth/src/email_link_util.h"

namespace firebase {
namespace auth {

namespace {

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
  if (!request) {
    FailPromise(&promise, kAuthErrorInvalidActionCode);
    return promise.LastResult();
  }

  if (provider == kEmailPasswordAuthProviderId) {
    const EmailAuthCredential* email_credential =
        GetEmailCredential(raw_credential);
    if (email_credential && email_credential->IsEmailLink()) {
      CallAsync(auth_data, promise, std::move(request),
                PerformSignInFlow<EmailLinkSignInResponse>);
    } else {
      CallAsync(auth_data, promise, std::move(request),
                PerformSignInFlow<VerifyPasswordResponse>);
    }
  } else {
    CallAsync(auth_data, promise, std::move(request),
              PerformSignInFlow<VerifyAssertionResponse>);
  }

  return promise.LastResult();
}

}  // namespace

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

IdTokenRefreshListener::IdTokenRefreshListener() : token_timestamp_(0) {}

IdTokenRefreshListener::~IdTokenRefreshListener() {}

void IdTokenRefreshListener::OnIdTokenChanged(Auth* auth) {
  if (auth->current_user().is_valid()) {
    {
      MutexLock lock(mutex_);
      token_timestamp_ = internal::GetTimestampEpoch();
    }
    ResetTokenRefreshCounter(auth->auth_data_);
  }
}

uint64_t IdTokenRefreshListener::GetTokenTimestamp() {
  uint64_t token_timestamp;
  {
    MutexLock lock(mutex_);
    token_timestamp = token_timestamp_;
  }
  return token_timestamp;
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
  auth_data->app->function_registry()->RegisterFunction(
      internal::FnAuthGetCurrentToken, Auth::GetAuthTokenForRegistry);
  auth_data->app->function_registry()->RegisterFunction(
      internal::FnAuthGetCurrentUserUid, Auth::GetCurrentUserUidForRegistry);
  auth_data->app->function_registry()->RegisterFunction(
      internal::FnAuthStartTokenListener,
      Auth::StartTokenRefreshThreadForRegistry);
  auth_data->app->function_registry()->RegisterFunction(
      internal::FnAuthStopTokenListener,
      Auth::StopTokenRefreshThreadForRegistry);
  auth_data->app->function_registry()->RegisterFunction(
      internal::FnAuthGetTokenAsync, Auth::GetAuthTokenAsyncForRegistry);
  auth_data->app->function_registry()->RegisterFunction(
      internal::FnAuthAddAuthStateListener,
      Auth::AddAuthStateListenerForRegistry);
  auth_data->app->function_registry()->RegisterFunction(
      internal::FnAuthRemoveAuthStateListener,
      Auth::RemoveAuthStateListenerForRegistry);

  // Load existing UserData
  InitializeUserDataPersist(auth_data);

  InitializeTokenRefresher(auth_data);

  InitializeFunctionRegistryListener(auth_data);
}

void Auth::DestroyPlatformAuth(AuthData* const auth_data) {
  FIREBASE_ASSERT_RETURN_VOID(auth_data);
  auto auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_impl->scheduler_.CancelAllAndShutdownWorkerThread();
  // Unregister from the function registry.
  auth_data->app->function_registry()->UnregisterFunction(
      internal::FnAuthRemoveAuthStateListener);
  auth_data->app->function_registry()->UnregisterFunction(
      internal::FnAuthAddAuthStateListener);
  auth_data->app->function_registry()->UnregisterFunction(
      internal::FnAuthGetCurrentToken);
  auth_data->app->function_registry()->UnregisterFunction(
      internal::FnAuthGetCurrentUserUid);
  auth_data->app->function_registry()->UnregisterFunction(
      internal::FnAuthStartTokenListener);
  auth_data->app->function_registry()->UnregisterFunction(
      internal::FnAuthStopTokenListener);
  auth_data->app->function_registry()->UnregisterFunction(
      internal::FnAuthGetTokenAsync);

  DestroyFunctionRegistryListener(auth_data);

  DestroyTokenRefresher(auth_data);

  DestroyUserDataPersist(auth_data);

  UserView::ClearUser(auth_data);

  delete static_cast<AuthImpl*>(auth_data->auth_impl);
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
  if (credential.error_code_ != kAuthErrorNone) {
    promise.Fail(credential.error_code_,
                 credential.error_message_.empty()
                     ? GetAuthErrorMessage(credential.error_code_)
                     : credential.error_message_.c_str());
    return promise.LastResult();
  }
  if (!credential.is_valid()) {
    FailPromise(&promise, kAuthErrorInvalidCredential);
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
  if (credential.error_code_ != kAuthErrorNone) {
    promise.Fail(credential.error_code_,
                 credential.error_message_.empty()
                     ? GetAuthErrorMessage(credential.error_code_)
                     : credential.error_message_.c_str());
    return promise.LastResult();
  }
  if (!credential.is_valid()) {
    FailPromise(&promise, kAuthErrorInvalidCredential);
    return promise.LastResult();
  }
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
        const auto response =
            GetResponse<CreateAuthUriResponse>(*handle->request);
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
    const auto response =
        GetResponse<GetOobConfirmationCodeResponse>(*handle->request);
    if (response.IsSuccessful()) {
      handle->promise.Complete();
    } else {
      FailPromise(&handle->promise, response.error_code());
    }
  };

  return CallAsync(auth_data_, promise, std::move(request), callback);
}

Future<void> Auth::SendSignInLinkToEmail(
    const char* email, const ActionCodeSettings& action_code_settings) {
  if (!auth_data_) {
    return Future<void>();
  }
  Promise<void> promise(&auth_data_->future_impl,
                        kAuthFn_SendSignInLinkToEmail);
  if (!ValidateEmail(&promise, email)) {
    return promise.LastResult();
  }
  if (action_code_settings.url.empty()) {
    FailPromise(&promise, kAuthErrorMissingContinueUri);
    return promise.LastResult();
  }
  if (!IsValidContinueUrl(action_code_settings.url)) {
    FailPromise(&promise, kAuthErrorInvalidContinueUri);
    return promise.LastResult();
  }
  if (!action_code_settings.handle_code_in_app) {
    promise.Fail(
        kAuthErrorFailure,
        "ActionCodeSettings::handle_code_in_app must be true for email-link "
        "sign-in.");
    return promise.LastResult();
  }
  if (action_code_settings.android_package_name.empty() &&
      (action_code_settings.android_install_if_not_available ||
       !action_code_settings.android_minimum_version.empty())) {
    promise.Fail(
        kAuthErrorFailure,
        "ActionCodeSettings::android_package_name must be non-empty when "
        "android_install_if_not_available or android_minimum_version is set.");
    return promise.LastResult();
  }

  const char* language_code = nullptr;
  auto auth_impl = static_cast<AuthImpl*>(auth_data_->auth_impl);
  if (!auth_impl->language_code.empty()) {
    language_code = auth_impl->language_code.c_str();
  }

  typedef GetOobConfirmationCodeRequest RequestT;
  auto request = RequestT::CreateSendSignInLinkToEmailRequest(
      *auth_data_->app, GetApiKey(*auth_data_), email, action_code_settings,
      language_code);

  const auto callback = [](AuthDataHandle<void, RequestT>* handle) {
    const auto response =
        GetResponse<GetOobConfirmationCodeResponse>(*handle->request);
    if (response.IsSuccessful()) {
      handle->promise.Complete();
    } else {
      FailPromise(&handle->promise, response.error_code());
    }
  };

  return CallAsync(auth_data_, promise, std::move(request), callback);
}

bool Auth::IsSignInWithEmailLink(const char* email_link) const {
  if (!auth_data_ || !email_link || email_link[0] == '\0') {
    return false;
  }
  return ParseEmailLinkOobCode(email_link).has_value();
}

Future<AuthResult> Auth::SignInWithEmailLink(const char* email,
                                             const char* email_link) {
  if (!auth_data_) {
    return Future<AuthResult>();
  }
  Promise<AuthResult> promise(&auth_data_->future_impl,
                              kAuthFn_SignInWithEmailLink);
  if (!ValidateEmail(&promise, email)) {
    return promise.LastResult();
  }
  if (!email_link || email_link[0] == '\0') {
    FailPromise(&promise, kAuthErrorInvalidActionCode);
    return promise.LastResult();
  }
  const std::optional<std::string> oob_code = ParseEmailLinkOobCode(email_link);
  if (!oob_code.has_value()) {
    FailPromise(&promise, kAuthErrorInvalidActionCode);
    return promise.LastResult();
  }

  typedef EmailLinkSignInRequest RequestT;
  auto request = std::unique_ptr<RequestT>(  // NOLINT
      new RequestT(*auth_data_->app, GetApiKey(*auth_data_), email,
                   oob_code->c_str()));

  return CallAsync(auth_data_, promise, std::move(request),
                   PerformSignInFlow<EmailLinkSignInResponse>);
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
  auto auth_impl = static_cast<AuthImpl*>(auth_data_->auth_impl);
  auth_impl->assigned_emulator_url = "";
  auth_impl->assigned_emulator_url.append(host);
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
  auto auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_data->auth->RemoveAuthStateListener(auth_impl->internal_listeners.get());
  auth_impl->internal_listeners.reset(nullptr);
}

void EnableTokenAutoRefresh(AuthData* auth_data) {
  auto auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_impl->token_refresh_thread.EnableAuthRefresh();
}

void DisableTokenAutoRefresh(AuthData* auth_data) {
  // We don't actually directly stop the thread here - we just decrease the ref
  // count and it the thread will remove itself next time it fires, if it is
  // no longer needed.
  auto auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_impl->token_refresh_thread.DisableAuthRefresh();
}

// Called automatically whenever anyone refreshes the auth token.
void ResetTokenRefreshCounter(AuthData* auth_data) {
  auto auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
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
  auto auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
  auth_data->auth->RemoveAuthStateListener(auth_impl->user_data_persist.get());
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

void IdTokenRefreshThread::WakeThread() { wakeup_sem_.Post(); }

IdTokenRefreshThread::IdTokenRefreshThread()
    : ref_count_(0), is_shutting_down_(false), wakeup_sem_(0) {}

// Called once, at startup.
// Should only be used by the Auth object, on construction.
void IdTokenRefreshThread::Initialize(AuthData* auth_data) {
  MutexLock lock(ref_count_mutex_);
  set_is_shutting_down(false);
  auth = auth_data->auth;
  IdTokenListener* listener = &token_refresh_listener_;
  auth->AddIdTokenListener(listener);
  ref_count_ = 0;

  thread_ = firebase::Thread(
      [](IdTokenRefreshThread* refresh_thread) {
        Auth* auth = refresh_thread->auth;
        ExponentialBackoff backoff;

        while (!refresh_thread->is_shutting_down()) {
          // Note:  Make sure to always make future_impl.mutex the innermost
          // lock, to prevent deadlocks!
          refresh_thread->ref_count_mutex_.Acquire();
          auth->auth_data_->future_impl.mutex().Acquire();
          if (auth->auth_data_->user_impl && refresh_thread->ref_count_ > 0) {
            // The internal identifier kInternalFn_GetTokenForRefresher,
            // ensures that we won't mess with the LastResult for the
            // user-facing one.

            uint64_t ms_since_last_refresh =
                internal::GetTimestampEpoch() -
                refresh_thread->token_refresh_listener_.GetTokenTimestamp();

            if (ms_since_last_refresh >= kMsPerTokenRefresh) {
              Future<std::string> future =
                  refresh_thread->auth->auth_data_->current_user
                      .GetTokenInternal(true, kInternalFn_GetTokenForRefresher);
              auth->auth_data_->future_impl.mutex().Release();
              refresh_thread->ref_count_mutex_.Release();

              Semaphore future_sem(0);
              future.OnCompletion(
                  [](const firebase::Future<std::string>& result, void* data) {
                    Semaphore* sem = static_cast<Semaphore*>(data);
                    sem->Post();
                  },
                  &future_sem);
              // We need to wait for this future to finish because otherwise
              // something might force the thread to shut down before the future
              // is completed.
              future_sem.Wait();

              if (future.error() != 0) {
                // Token refresh failed (e.g. network outage). Wait with
                // exponential backoff to prevent tight retry loops and avoid
                // overloading backend servers upon reconnect. Matches Android
                // DefaultTokenRefresher (30s initial, doubling up to 16m max).
                if (!refresh_thread->is_shutting_down()) {
                  refresh_thread->wakeup_sem_.TimedWait(backoff.NextDelayMs());
                }
                continue;
              } else {
                // Refresh succeeded! Reset backoff to minimum interval.
                backoff.Reset();
              }
            } else {
              auth->auth_data_->future_impl.mutex().Release();
              refresh_thread->ref_count_mutex_.Release();
            }

            // Now that we've got a token, wait until it needs to be refreshed.
            while (!refresh_thread->is_shutting_down()) {
              {
                MutexLock lock(refresh_thread->ref_count_mutex_);
                if (refresh_thread->ref_count_ <= 0) break;
              }

              ms_since_last_refresh =
                  internal::GetTimestampEpoch() -
                  refresh_thread->token_refresh_listener_.GetTokenTimestamp();

              // If the timed-wait returns true, then it means we were
              // interrupted early - either it's time to shut down, or we
              // got a new token and should restart the clock.
              if (!refresh_thread->wakeup_sem_.TimedWait(
                      kMsPerTokenRefresh - ms_since_last_refresh)) {
                break;
              }
            }

          } else {
            auth->auth_data_->future_impl.mutex().Release();
            refresh_thread->ref_count_mutex_.Release();

            // No user, so we just wait for something to wake up the thread.
            if (!refresh_thread->is_shutting_down()) {
              refresh_thread->wakeup_sem_.Wait();
            }
          }
        }
      },
      this);
}

// Only called by the system, when it's time to shut down the thread.
// Should only be used by the Auth object, on destruction.
void IdTokenRefreshThread::Destroy() {
  assert(!is_shutting_down());
  set_is_shutting_down(true);
  auth->RemoveIdTokenListener(&token_refresh_listener_);

  // All thread pauses are done via timed-wait semaphores, so this will
  // wake the thread up, whatever it's doing.
  wakeup_sem_.Post();

  assert(thread_.Joinable());
  thread_.Join();
}

void IdTokenRefreshThread::EnableAuthRefresh() {
  {
    MutexLock lock(ref_count_mutex_);
    ref_count_++;
  }
  // Need to force a wakeup so the thread can check if it needs to refresh the
  // auth token now.
  wakeup_sem_.Post();
}

void IdTokenRefreshThread::DisableAuthRefresh() {
  MutexLock lock(ref_count_mutex_);
  ref_count_--;
}

}  // namespace auth
}  // namespace firebase
