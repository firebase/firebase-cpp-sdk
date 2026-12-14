/*
 * Copyright 2016 Google LLC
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

#include "auth/src/include/firebase/auth.h"

#include <assert.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>

#include "app/src/assert.h"
#include "app/src/cleanup_notifier.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/future.h"
#include "app/src/include/firebase/internal/common.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/include/firebase/version.h"
#include "app/src/no_destructor.h"
#include "app/src/semaphore.h"
#include "app/src/util.h"
#include "auth/src/common.h"
#include "auth/src/data.h"

// Register the module initializer.
FIREBASE_APP_REGISTER_CALLBACKS(
    auth, { return ::firebase::kInitResultSuccess; },
    {
        // Nothing to tear down.
    },
    false);
FIREBASE_APP_REGISTER_LIBRARY(auth, "fire-auth",
                              FIREBASE_VERSION_NUMBER_STRING);

namespace firebase {
namespace auth {

DEFINE_FIREBASE_VERSION_STRING(FirebaseAuth);

// The global map of Apps to Auths. Each App can have at most one Auth,
// and an Auth requires an App. So, the user acquires the Auth via an App
// reference.
// TODO(jsanmiya): Ensure all the Auths are destroyed on shutdown.
// Function-local static wrapped in NoDestructor so it is constructed on first
// use and never destroyed; an Auth owned by a static (e.g. a static
// std::unique_ptr<Auth>) can still remove itself during process exit.
static std::map<App*, Auth*>& Auths() {
  static NoDestructor<std::map<App*, Auth*>> auths;
  return *auths;
}
Mutex* g_auths_mutex = new Mutex();
// Serializes creation of new Auth instances so Auth::GetAuth() does not hold
// *g_auths_mutex while InitPlatformAuth() acquires listeners_mutex (preserving
// strict listeners_mutex -> *g_auths_mutex lock ordering).
Mutex* g_auth_creation_mutex = new Mutex();

struct LiveAuthEntry {
  Auth* auth;
  std::shared_ptr<AuthTeardownState> teardown_state;
};

// Tracks Auth instances registered with CleanupNotifier, keyed by their
// AuthTeardownState* address. Guarded by *g_auths_mutex; keeping teardown_state
// alive in this map until both Auth teardown and any in-flight CleanupNotifier
// callback complete prevents both UAF and Auth* heap-address ABA.
static std::map<void*, LiveAuthEntry>& LiveAuths() {
  static NoDestructor<std::map<void*, LiveAuthEntry>> live_auths;
  return *live_auths;
}

// Must be called with *g_auths_mutex held.
static Auth* FindAuthLocked(App* app) {
  std::map<App*, Auth*>::iterator it = Auths().find(app);
  if (it != Auths().end()) {
    return it->second;
  }
  return nullptr;
}

template <typename T>
static bool ReplaceEntryWithBack(const T& entry, std::vector<T>* v) {
  auto it = std::find(v->begin(), v->end(), entry);
  if (it == v->end()) return false;

  // If it's not already the back element, move the back element onto it.
  if (&(*it) != &(v->back())) {
    *it = std::move(v->back());
  }
  v->pop_back();
  return true;
}

namespace {

using GetAuthDataPtrFn = AuthData** (*)(Auth*);
using DestroyPlatformAuthFn = void (*)(Auth*, AuthData*);

void FinishAuthTeardown(Auth* auth, AuthData* auth_data,
                        const std::shared_ptr<AuthTeardownState>& state,
                        void* cleanup_key, bool from_cleanup_notifier,
                        GetAuthDataPtrFn get_auth_data_ptr,
                        DestroyPlatformAuthFn destroy_platform_auth) {
  {
    MutexLock destructing_lock(auth_data->destructing_mutex);
    auth_data->destructing = true;
  }

  CancelPlatformAuth(auth_data);

  // Make sure we don't have any pending futures in flight before we disappear.
  while (!auth_data->future_impl.IsSafeToDelete()) {
    internal::Sleep(10);
  }

  // Destroy the platform-specific object.
  destroy_platform_auth(auth, auth_data);

  auth_data->ClearListeners();

  bool unregistered_from_notifier = true;
  if (!from_cleanup_notifier) {
    CleanupNotifier* notifier = CleanupNotifier::FindByOwner(auth_data->app);
    if (notifier) {
      unregistered_from_notifier =
          notifier->UnregisterObjectNoWait(cleanup_key);
    }
  }

  AuthData* data_to_delete = nullptr;
  {
    MutexLock lock(*g_auths_mutex);
    AuthData** auth_data_ptr = get_auth_data_ptr(auth);
    data_to_delete = *auth_data_ptr;
    *auth_data_ptr = nullptr;
    auto live_it = LiveAuths().find(cleanup_key);
    if (live_it != LiveAuths().end()) {
      if (from_cleanup_notifier || unregistered_from_notifier) {
        LiveAuths().erase(live_it);
      } else {
        // CleanupAll() already popped our callback before
        // UnregisterObjectNoWait(); keep teardown_state pinned until the
        // in-flight callback arrives and erases this entry.
        live_it->second.auth = nullptr;
      }
    }
    if (Auths().empty()) {
      CleanupCredentialFutureImpl();
    }
  }

  delete data_to_delete;
  state->SignalDone();
}

void DeleteAuthFromDestructor(Auth* auth, GetAuthDataPtrFn get_auth_data_ptr,
                              DestroyPlatformAuthFn destroy_platform_auth) {
  AuthData* auth_data = nullptr;
  std::shared_ptr<AuthTeardownState> state;
  void* cleanup_key = nullptr;
  {
    MutexLock lock(*g_auths_mutex);
    AuthData** auth_data_ptr = get_auth_data_ptr(auth);
    if (!auth_data_ptr || !*auth_data_ptr) {
      return;
    }
    if ((*auth_data_ptr)->deleting) {
      state = (*auth_data_ptr)->teardown_state;
    } else {
      auth_data = *auth_data_ptr;
      auth_data->deleting = true;
      state = auth_data->teardown_state;
      cleanup_key = state.get();

      UnregisterPlatformAuthFunctions(auth_data);

      std::map<App*, Auth*>& auths = Auths();
      auto it = auths.find(auth_data->app);
      if (it != auths.end() && it->second == auth) {
        LogDebug("Deleting Auth %p for App %p", auth, it->first);
        auths.erase(it);
      }
    }
  }

  if (!auth_data) {
    if (state) {
      state->WaitUntilDone();
    }
    return;
  }

  FinishAuthTeardown(auth, auth_data, state, cleanup_key,
                     /*from_cleanup_notifier=*/false, get_auth_data_ptr,
                     destroy_platform_auth);
}

void DeleteAuthFromCleanupNotifier(
    void* cleanup_key, GetAuthDataPtrFn get_auth_data_ptr,
    DestroyPlatformAuthFn destroy_platform_auth) {
  Auth* auth = nullptr;
  AuthData* auth_data = nullptr;
  std::shared_ptr<AuthTeardownState> state;
  {
    MutexLock lock(*g_auths_mutex);
    auto live_it = LiveAuths().find(cleanup_key);
    if (live_it == LiveAuths().end()) {
      return;
    }
    auth = live_it->second.auth;
    state = live_it->second.teardown_state;
    if (!auth) {
      // ~Auth() already finished tearing down and left this entry pinned until
      // this in-flight callback arrived.
      LiveAuths().erase(live_it);
    } else {
      AuthData** auth_data_ptr = get_auth_data_ptr(auth);
      if (!auth_data_ptr || !*auth_data_ptr || (*auth_data_ptr)->deleting) {
        // ~Auth() won teardown; release our registration token now and wait on
        // `state` after releasing *g_auths_mutex.
        LiveAuths().erase(live_it);
      } else {
        LogWarning(
            "Auth object 0x%08x should be deleted before the App 0x%08x it "
            "depends upon.",
            static_cast<int>(reinterpret_cast<intptr_t>(auth)),
            static_cast<int>(
                reinterpret_cast<intptr_t>((*auth_data_ptr)->app)));
        auth_data = *auth_data_ptr;
        auth_data->deleting = true;

        UnregisterPlatformAuthFunctions(auth_data);

        std::map<App*, Auth*>& auths = Auths();
        auto it = auths.find(auth_data->app);
        if (it != auths.end() && it->second == auth) {
          LogDebug("Deleting Auth %p for App %p", auth, it->first);
          auths.erase(it);
        }
      }
    }
  }

  if (!auth_data) {
    if (state) {
      state->WaitUntilDone();
    }
    return;
  }

  FinishAuthTeardown(auth, auth_data, state, cleanup_key,
                     /*from_cleanup_notifier=*/true, get_auth_data_ptr,
                     destroy_platform_auth);
}

}  // namespace

// static
Auth* Auth::GetAuth(App* app, InitResult* init_result_out) {
  // Fast path: return existing Auth without acquiring g_auth_creation_mutex.
  Auth* existing_auth = FindAuth(app);
  if (existing_auth) {
    if (init_result_out != nullptr) *init_result_out = kInitResultSuccess;
    // Log heartbeat data when instance getters are called.
    // See go/firebase-platform-logging-design for more information.
    LogHeartbeat(existing_auth);
    return existing_auth;
  }

  // Slow path: serialize Auth construction without holding *g_auths_mutex
  // across CreatePlatformAuth() and InitPlatformAuth().
  MutexLock creation_lock(*g_auth_creation_mutex);
  existing_auth = FindAuth(app);
  if (existing_auth) {
    if (init_result_out != nullptr) *init_result_out = kInitResultSuccess;
    LogHeartbeat(existing_auth);
    return existing_auth;
  }

  // Create the platform dependent version of Auth.
  void* auth_impl = CreatePlatformAuth(app);
  if (!auth_impl) return nullptr;

  // Create a new Auth and initialize.
  Auth* auth = new Auth(app, auth_impl);
  LogDebug("Creating Auth %p for App %p", auth, app);

  {
    MutexLock lock(*g_auths_mutex);
    // Stick it in the global map so we remember it, and can delete it on
    // shutdown.
    Auths()[app] = auth;
    RegisterPlatformAuthFunctions(auth->auth_data_);
  }

  if (init_result_out) *init_result_out = kInitResultSuccess;
  return auth;
}

// static
Auth* Auth::FindAuth(App* app) {
  MutexLock lock(*g_auths_mutex);
  return FindAuthLocked(app);
}

// Auth uses the pimpl mechanism to hide internal data types from the interface.
Auth::Auth(App* app, void* auth_impl) : auth_data_(new AuthData) {
  FIREBASE_ASSERT(app != nullptr && auth_impl != nullptr);
  auth_data_->app = app;
  auth_data_->auth = this;
  auth_data_->auth_impl = auth_impl;
  auth_data_->user_impl = nullptr;
  auth_data_->detach_listeners_fn = [](AuthData* data) {
    MutexLock lock(data->listeners_mutex);
    while (!data->listeners.empty()) {
      AuthStateListener* listener = data->listeners.back();
      data->listeners.pop_back();
      ReplaceEntryWithBack(data->auth, &listener->auths_);
    }
    while (!data->id_token_listeners.empty()) {
      IdTokenListener* listener = data->id_token_listeners.back();
      data->id_token_listeners.pop_back();
      ReplaceEntryWithBack(data->auth, &listener->auths_);
    }
  };
  InitPlatformAuth(auth_data_);

  static const char* kApiIdentifier = "Auth";
  auth_data_->future_api_id = CreateApiIdentifier(kApiIdentifier, this);

  void* cleanup_key = auth_data_->teardown_state.get();
  {
    MutexLock lock(*g_auths_mutex);
    LiveAuths()[cleanup_key] = LiveAuthEntry{this, auth_data_->teardown_state};
  }

  // Cleanup this object if app is destroyed.
  CleanupNotifier* notifier = CleanupNotifier::FindByOwner(app);
  assert(notifier);
  notifier->RegisterObject(cleanup_key, [](void* object) {
    DeleteAuthFromCleanupNotifier(
        object, [](Auth* a) { return &a->auth_data_; },
        [](Auth* a, AuthData* data) { a->DestroyPlatformAuth(data); });
  });
}

void Auth::DeleteInternal() {
  DeleteAuthFromDestructor(
      this, [](Auth* a) { return &a->auth_data_; },
      [](Auth* a, AuthData* data) { a->DestroyPlatformAuth(data); });
}

Auth::~Auth() { DeleteInternal(); }

// Always non-nullptr since set in constructor.
App& Auth::app() {
  FIREBASE_ASSERT(auth_data_ != nullptr);
  return *auth_data_->app;
}

template <typename T>
static bool PushBackIfMissing(const T& entry, std::vector<T>* v) {
  auto it = std::find(v->begin(), v->end(), entry);
  if (it != v->end()) return false;

  v->push_back(entry);
  return true;
}

// Store a unique listener of type T in a listener_vector and unique auth
// object in auth_vector.  Both vectors must be in sync, i.e addition must
// either succeed or fail otherwise this method asserts.
// Return whether the listener is added.
template <typename T>
static bool AddListener(T listener, std::vector<T>* listener_vector, Auth* auth,
                        std::vector<Auth*>* auth_vector) {
  // Add to array of listeners if not already there.
  const bool listener_added = PushBackIfMissing(listener, listener_vector);
  // Add auth to array of Auths if not already there.
  const bool auth_added = PushBackIfMissing(auth, auth_vector);

  // The listener and Auth should either point at each other or not point
  // at each other.
  FIREBASE_ASSERT_RETURN(false, listener_added == auth_added);
  (void)auth_added;

  return listener_added;
}

void Auth::AddAuthStateListener(AuthStateListener* listener) {
  if (!auth_data_) return;
  // Would have to lock mutex till the method ends to protect on race
  // conditions.
  MutexLock lock(auth_data_->listeners_mutex);
  bool added =
      AddListener(listener, &auth_data_->listeners, this, &listener->auths_);

  // If the listener is registered successfully and persistent cache has been
  // loaded, trigger OnAuthStateChanged() immediately.  Otherwise, wait until
  // the cache is loaded, through AuthStateListener event.
  if (added && !auth_data_->persistent_cache_load_pending.load(
                   std::memory_order_acquire)) {
    listener->OnAuthStateChanged(this);
  }
}

void Auth::AddIdTokenListener(IdTokenListener* listener) {
  if (!auth_data_) return;
  // Would have to lock mutex till the method ends to protect on race
  // conditions.
  MutexLock lock(auth_data_->listeners_mutex);
  bool added = AddListener(listener, &auth_data_->id_token_listeners, this,
                           &listener->auths_);
  // AddListener is valid even if the listener is already registered.
  // This makes sure that we only increase the reference count if a listener
  // was actually added.
  if (added) {
    // If the listener is registered successfully and persistent cache has been
    // loaded, trigger OnAuthStateChanged() immediately.  Otherwise, wait until
    // the cache is loaded, through AuthStateListener event
    if (!auth_data_->persistent_cache_load_pending.load(
            std::memory_order_acquire)) {
      listener->OnIdTokenChanged(this);
    }
    EnableTokenAutoRefresh(auth_data_);
  }
}

// Remove a listener of type T from listener_vector and unique auth object in
// auth_vector.  Both vectors must be in sync, i.e addition must either
// succeed or fail otherwise this method asserts.
template <typename T>
static void RemoveListener(T listener, std::vector<T>* listener_vector,
                           Auth* auth, std::vector<Auth*>* auth_vector,
                           Mutex* mutex) {
  MutexLock lock(*mutex);
  // Remove `listener` from our vector of listeners.
  ReplaceEntryWithBack(listener, listener_vector);
  // Remove this Auth from the listener's vector of Auths.
  // This ensures the listener doesn't try to unregister itself again when it is
  // destroyed.
  ReplaceEntryWithBack(auth, auth_vector);
}

void Auth::RemoveAuthStateListener(AuthStateListener* listener) {
  if (!auth_data_) return;
  RemoveListener(listener, &auth_data_->listeners, this, &listener->auths_,
                 &auth_data_->listeners_mutex);
}

void Auth::RemoveIdTokenListener(IdTokenListener* listener) {
  if (!auth_data_) return;
  MutexLock lock(auth_data_->listeners_mutex);
  size_t listener_count = auth_data_->id_token_listeners.size();
  RemoveListener(listener, &auth_data_->id_token_listeners, this,
                 &listener->auths_, &auth_data_->listeners_mutex);
  // RemoveListener is valid even if the listener is not registered.
  // This makes sure that we only decrease the reference count if a listener
  // was actually removed.
  if (auth_data_->id_token_listeners.size() < listener_count) {
    DisableTokenAutoRefresh(auth_data_);
  }
}

AuthStateListener::~AuthStateListener() {
  // Removing the listener edits the auths list, hence the while loop.
  while (!auths_.empty()) {
    (*auths_.begin())->RemoveAuthStateListener(this);
  }
}

IdTokenListener::~IdTokenListener() {
  // Removing the listener edits the auths list, hence the while loop.
  while (!auths_.empty()) {
    (*auths_.begin())->RemoveIdTokenListener(this);
  }
}

template <typename T>
static inline bool VectorContains(const T& entry, const std::vector<T>& v) {
  return std::find(v.begin(), v.end(), entry) != v.end();
}

// Generate a method that notifies a vector of listeners using listeners_method.
#define AUTH_NOTIFY_LISTENERS(notify_method_name, notification_name,           \
                              listeners_vector, notification_method)           \
  void notify_method_name(AuthData* auth_data) {                               \
    MutexLock lock(auth_data->listeners_mutex);                                \
                                                                               \
    /* Auth should have loaded persistent cache if exists when the listener */ \
    /* event is triggered for the first time. */                               \
    auth_data->persistent_cache_load_pending.store(false,                      \
                                                   std::memory_order_release); \
                                                                               \
    /* Make a copy of the listener list in case it gets modified during */     \
    /* notification_method(). Note that modification is possible because */    \
    /* the same thread is allowed to reaquire the `listeners_mutex` */         \
    /* multiple times. */                                                      \
    auto listeners = auth_data->listeners_vector;                              \
    LogDebug(notification_name " changed. Notifying %d listeners.",            \
             listeners.size());                                                \
                                                                               \
    for (auto it = listeners.begin(); it != listeners.end(); ++it) {           \
      /* Skip any listeners that have been removed in notification_method() */ \
      /* on earlier iterations of this loop. */                                \
      auto* listener = *it;                                                    \
      if (!VectorContains(listener, auth_data->listeners_vector)) {            \
        continue;                                                              \
      }                                                                        \
                                                                               \
      /* Notify the listener. */                                               \
      listener->notification_method(auth_data->auth);                          \
    }                                                                          \
  }

AUTH_NOTIFY_LISTENERS(NotifyAuthStateListeners, "Auth state", listeners,
                      OnAuthStateChanged);

AUTH_NOTIFY_LISTENERS(NotifyIdTokenListeners, "ID token", id_token_listeners,
                      OnIdTokenChanged);

AUTH_RESULT_FN(Auth, FetchProvidersForEmail, Auth::FetchProvidersResult)
AUTH_RESULT_FN(Auth, SendPasswordResetEmail, void)

AUTH_RESULT_FN(Auth, SignInWithCustomToken, AuthResult)

AUTH_RESULT_FN(Auth, SignInAndRetrieveDataWithCredential, AuthResult)

AUTH_RESULT_FN(Auth, SignInAnonymously, AuthResult)

AUTH_RESULT_FN(Auth, SignInWithEmailAndPassword, AuthResult)

AUTH_RESULT_FN(Auth, CreateUserWithEmailAndPassword, AuthResult)

}  // namespace auth
}  // namespace firebase
