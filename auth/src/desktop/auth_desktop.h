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

#ifndef FIREBASE_AUTH_SRC_DESKTOP_AUTH_DESKTOP_H_
#define FIREBASE_AUTH_SRC_DESKTOP_AUTH_DESKTOP_H_

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "app/rest/request.h"
#include "app/src/scheduler.h"
#include "app/src/semaphore.h"
#include "app/src/thread.h"
#include "app/src/time.h"
#include "auth/src/data.h"
#include "auth/src/desktop/user_desktop.h"
#include "auth/src/include/firebase/auth.h"
#include "auth/src/include/firebase/auth/credential.h"

namespace firebase {
namespace auth {

// Token listener used by the IdTokenRefreshThread object. Listens for ID token
// changes and records the timestamp of the last refresh so the thread knows
// when to schedule the next refresh. All functions are thread-safe and locked
// with the mutex.
class IdTokenRefreshListener : public IdTokenListener {
 public:
  IdTokenRefreshListener();
  ~IdTokenRefreshListener();

  void OnIdTokenChanged(Auth* auth) override;
  uint64_t GetTokenTimestamp();

 private:
  // Guards all members of this class.
  Mutex mutex_;
  uint64_t token_timestamp_;
};

// This class handles the full lifecycle of the token refresh thread.  It
// manages thread creation, deletion, activation, deactivation, etc.  It also
// owns the IdTokenRefreshListener object used by the thread to detect changes
// to the auth token.
class IdTokenRefreshThread {
 public:
  IdTokenRefreshThread();

  void Initialize(AuthData* auth_data);
  void Destroy();
  void EnableAuthRefresh();
  void DisableAuthRefresh();
  void WakeThread();

  // Thread-safe getter, for checking if it's time to shut down.
  bool is_shutting_down() {
    bool result;
    {
      MutexLock lock(ref_count_mutex_);
      result = is_shutting_down_;
    }
    return result;
  }

  // Thread-safe setter.
  void set_is_shutting_down(bool value) {
    MutexLock lock(ref_count_mutex_);
    is_shutting_down_ = value;
  }

 private:
  int ref_count_;
  bool is_shutting_down_;

  // Mutex used by the refresher thread when updating refcounts.
  Mutex ref_count_mutex_;

  // Semaphore used for waking up the thread, when it is asleep.
  Semaphore wakeup_sem_;

  IdTokenRefreshListener token_refresh_listener_;

  firebase::Thread thread_;
  Auth* auth;
};

// Facilitates completion of Federated Auth operations on non-mobile
// environments which return AuthResults. Custom application logic fulfills the
// authentication request and uses this completion handle in callbacks. Our
// callbacks observe contextual information in these handles to access to
// trigger the corresponding Future<AuthResult>.
struct AuthResultCompletionHandle {
 public:
  AuthResultCompletionHandle(const SafeFutureHandle<AuthResult>& handle,
                             AuthData* auth_data)
      : future_handle(handle), auth_data(auth_data) {}

  AuthResultCompletionHandle() = delete;

  virtual ~AuthResultCompletionHandle() { auth_data = nullptr; }

  SafeFutureHandle<AuthResult> future_handle;
  AuthData* auth_data;
};

// The callback type for pseudo-AuthStateListeners added via the function
// registry.
using FunctionRegistryCallback = void (*)(void*);

// An AuthStateListener used for managing pseudo-AuthStateListeners added via
// the function registry.
class FunctionRegistryAuthStateListener : public AuthStateListener {
 public:
  void AddListener(FunctionRegistryCallback callback, void* context);

  void RemoveListener(FunctionRegistryCallback callback, void* context);

  void OnAuthStateChanged(Auth* auth) override;

 private:
  using Entry = std::pair<FunctionRegistryCallback, void*>;
  std::vector<Entry> callbacks_;
};

// The desktop-specific Auth implementation.
struct AuthImpl {
  AuthImpl() {}

  // The application's API key.
  std::string api_key;

  // The app name, which is programmatically set. This is not part of app
  // options.
  std::string app_name;

  // Thread responsible for refreshing the auth token periodically.
  IdTokenRefreshThread token_refresh_thread;
  // Instance responsible for user data persistence.
  std::unique_ptr<UserDataPersist> user_data_persist;

  // Firebase-internal auth state listeners added via the function registry
  // are tracked here. This is added as the first AuthStateListener to mimic
  // the behavior of the iOS and Android SDKs which guarantee that all internal
  // listeners are called before any user-supplied ones.
  std::unique_ptr<FunctionRegistryAuthStateListener> internal_listeners;

  // Serializes all REST call from this object.
  scheduler::Scheduler scheduler_;

  // Synchronization primative for tracking sate of FederatedAuth futures.
  Mutex provider_mutex;

  // The current user language code. This can be set to the app’s current
  // language by calling SetLanguageCode.
  std::string language_code;

  std::string assigned_emulator_url;

  // Monotonically incremented under AuthData::future_impl.mutex() whenever the
  // current user state is explicitly modified (SignOut or sign-in). Used by
  // HandleLoadedData() to discard stale persistent-cache loads that raced with
  // an explicit sign-out or sign-in.
  uint64_t user_state_generation = 0;
};

// Constant, describing how often we automatically fetch a new auth token.
// Auth tokens expire after 60 minutes so we refresh slightly before.
const int kMinutesPerTokenRefresh = 58;
const int kMsPerTokenRefresh =
    kMinutesPerTokenRefresh * internal::kMillisecondsPerMinute;
// Exponential backoff parameters when token refresh fails (e.g. network
// outage), matching Android DefaultTokenRefresher.
const int kMinRetryBackoffMs = 30 * 1000;       // 30 seconds base delay
const int kMaxRetryBackoffMs = 16 * 60 * 1000;  // 16 minutes max delay

// Encapsulates deterministic exponential backoff parameters and calculation
// when token refresh fails (e.g. network outage), matching Android
// DefaultTokenRefresher (30s initial, doubling up to 16m max).
class ExponentialBackoff {
 public:
  explicit ExponentialBackoff(int min_delay_ms = kMinRetryBackoffMs,
                              int max_delay_ms = kMaxRetryBackoffMs,
                              double multiplier = 2.0)
      : min_delay_ms_(std::max(0, min_delay_ms)),
        max_delay_ms_(std::max(min_delay_ms_, max_delay_ms)),
        multiplier_(std::max(1.0, multiplier)),
        current_delay_ms_(min_delay_ms_) {}

  // Resets the backoff delay to the initial minimum delay.
  void Reset() { current_delay_ms_ = min_delay_ms_; }

  // Returns the delay to wait for the current retry attempt, and advances
  // the internal delay for subsequent attempts up to max_delay_ms.
  int NextDelayMs() {
    int delay = current_delay_ms_;
    if (static_cast<double>(current_delay_ms_) * multiplier_ >=
        static_cast<double>(max_delay_ms_)) {
      current_delay_ms_ = max_delay_ms_;
    } else {
      current_delay_ms_ = static_cast<int>(current_delay_ms_ * multiplier_);
    }
    return delay;
  }

  // Returns the current delay without advancing it.
  int current_delay_ms() const { return current_delay_ms_; }

 private:
  int min_delay_ms_;
  int max_delay_ms_;
  double multiplier_;
  int current_delay_ms_;
};

void InitializeUserDataPersist(AuthData* auth_data);
void DestroyUserDataPersist(AuthData* auth_data);
void LoadFinishTriggerListeners(AuthData* auth_data,
                                bool skip_if_already_loaded = false);

}  // namespace auth
}  // namespace firebase

#endif  // FIREBASE_AUTH_SRC_DESKTOP_AUTH_DESKTOP_H_
