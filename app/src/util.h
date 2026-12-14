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

#ifndef FIREBASE_APP_SRC_UTIL_H_
#define FIREBASE_APP_SRC_UTIL_H_

#include <map>
#include <string>
#include <vector>

#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/internal/common.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/include/google_play_services/availability.h"
#include "app/src/reference_counted_future_impl.h"

namespace firebase {

// Macros that allow Android code to easily fail initialization if Google Play
// services is unavailable.

#if FIREBASE_PLATFORM_ANDROID
// Return kInitResultFailedMissingDependency if Google Play is unavailable.
#define FIREBASE_UTIL_RETURN_FAILURE_IF_GOOGLE_PLAY_UNAVAILABLE(app) \
  if (::google_play_services::CheckAvailability((app).GetJNIEnv(),   \
                                                (app).activity()) != \
      ::google_play_services::kAvailabilityAvailable) {              \
    return ::firebase::kInitResultFailedMissingDependency;           \
  }

// Return null if Google Play is unavailable. Also, if output is non-null, set
// *output to kInitResultFailedMissingDependency.
#define FIREBASE_UTIL_RETURN_NULL_IF_GOOGLE_PLAY_UNAVAILABLE(app, output) \
  if (::google_play_services::CheckAvailability((app).GetJNIEnv(),        \
                                                (app).activity()) !=      \
      ::google_play_services::kAvailabilityAvailable) {                   \
    if ((output) != nullptr)                                              \
      *(output) = ::firebase::kInitResultFailedMissingDependency;         \
    return nullptr;                                                       \
  }
#else  // !FIREBASE_PLATFORM_ANDROID
// No-ops on other platforms. Consume the variables to prevent warnings.
#define FIREBASE_UTIL_RETURN_FAILURE_IF_GOOGLE_PLAY_UNAVAILABLE(x) \
  {                                                                \
    (void)(x);                                                     \
  }
#define FIREBASE_UTIL_RETURN_NULL_IF_GOOGLE_PLAY_UNAVAILABLE(x, y) \
  {                                                                \
    (void)(x);                                                     \
    (void)(y);                                                     \
  }
#endif  // FIREBASE_PLATFORM_ANDROID

// Macro that silences switch case fallthrough warnings when using certain
// compilers.
// For example:
// switch (foo) {
//   case YesIWantThisToFallThrough:
//     FIREBASE_CASE_FALLTHROUGH;
//   case AndDoThis:
//     // some stuff with bar
//     break;
// }
#if __clang__
#define FIREBASE_CASE_FALLTHROUGH [[clang::fallthrough]]
#else
#define FIREBASE_CASE_FALLTHROUGH
#endif  // __clang__

// Class that allows modules to register for callbacks when instances of
// firebase::App are created and destroyed.
// Callbacks are called on the thread that created / destroyed the app.
class AppCallback {
 public:
  // Method which initializes a Firebase module.
  typedef InitResult (*Created)(firebase::App* app);
  // Method which terminates / shuts down a Firebase module.
  typedef void (*Destroyed)(firebase::App* app);

  // Initialize a module instance.
  //
  // Module auto-initialization is determined by the enabled flag.
  // Most products should default to false, except for App Check which
  // needs to be aware of App creation, and may not require user calls.
  // Module initialization can be enabled on a case by case basis using
  // SetEnabledByName() before creating an App object, for example:
  // SetEnabledByName("analytics", true);
  AppCallback(const char* module_name, Created created, Destroyed destroyed,
              bool enabled_by_default)
      : module_name_(module_name),
        created_(created),
        destroyed_(destroyed),
        enabled_by_default_(enabled_by_default),
        enabled_(enabled_by_default) {
    AddCallback(this);
  }

  // Get the name of the module associated with this callback class.
  const char* module_name() const { return module_name_; }

  // Get whether this is enabled.
  bool enabled() const { return enabled_; }

  // Enable / disable this callback object.
  // NOTE: Use of this method is perilous!  This method should only disable
  // a callback *before* any App instances are created otherwise it's possible
  // to get into a state where a module is initialized and will never be torn
  // down.
  //
  // Disabling a callback also stops its library from being registered (see
  // SetLibrary()). The Unity SDK links every module into one library and
  // disables the modules that an application does not use, so a disabled
  // module must not report itself as in use.
  void set_enabled(bool enable) {
    enabled_ = enable;
    library_registration_enabled_ = enable;
  }

  // Set the library name and version that this module reports in the Firebase
  // user agent (see App::RegisterLibrary()). The library is registered each
  // time an App is created, before the App logs a heartbeat, so that heartbeats
  // list every module linked into the application.
  //
  // This only has an effect on desktop. On Android and iOS the underlying
  // platform SDKs register their own libraries.
  //
  // Both strings must outlive this object.
  void SetLibrary(const char* name, const char* version) {
    library_name_ = name;
    library_version_ = version;
  }

  // Calls AppCallback::SetLibrary() when constructed, so that a library can be
  // set from a static initializer. Use FIREBASE_APP_REGISTER_LIBRARY() instead
  // of instantiating this directly.
  struct LibraryRegistration {
    LibraryRegistration(AppCallback* callback, const char* name,
                        const char* version) {
      if (callback != nullptr) {
        callback->SetLibrary(name, version);
      }
    }
  };

  // Called by firebase::App when an instance is created.
  static void NotifyAllAppCreated(
      firebase::App* app, std::map<std::string, InitResult>* results = nullptr);

  // Called by firebase::App when an App instance is about to be destroyed.
  static void NotifyAllAppDestroyed(firebase::App* app);

  // Enable a module callback by name.
  static void SetEnabledByName(const char* name, bool enable);

  // Determine whether a module callback is enabled, by name.
  static bool GetEnabledByName(const char* name);

  // Enable / disable all callbacks.
  static void SetEnabledAll(bool enable);

  // Restore every callback to its initial enabled_by_default state and
  // re-enable library registration. Intended for tests that mutate callback
  // state with SetEnabledByName() or SetEnabledAll().
  static void ResetAllToDefaults();

 private:
  // Called by App when an instance is created.
  InitResult NotifyAppCreated(firebase::App* app) const {
    return created_ ? created_(app) : kInitResultSuccess;
  }

  // Called by App when an App instance is about to be destroyed.
  void NotifyAppDestroyed(firebase::App* app) const {
    if (destroyed_) destroyed_(app);
  }

  // Register this module's library in the Firebase user agent, if one was set
  // with SetLibrary() and the module has not been disabled.
  void RegisterLibrary() const;

  // Add a callback class to the list.
  // NOTE: This is *not* synchronized as it's not possible to use Mutex
  // from static constructors on some platforms.
  static void AddCallback(AppCallback* callback);

 private:
  // Name of the module associated with this callback.
  const char* module_name_;
  // Called when an app has just been created.
  Created created_;
  // Called when an app is about to be destroyed.
  Destroyed destroyed_;
  // Initial value of enabled_ passed to the constructor.
  const bool enabled_by_default_;
  // Whether this callback is enabled.
  bool enabled_;
  // Library name and version reported in the Firebase user agent, if any.
  const char* library_name_ = nullptr;
  const char* library_version_ = nullptr;
  // Whether the library is registered when an App is created. This is true
  // until the callback is explicitly disabled with set_enabled().
  bool library_registration_enabled_ = true;
  // Next registered callback in the intrusive list sorted by module_name_.
  AppCallback* next_ = nullptr;

  // Head of the global intrusive list of callbacks, sorted by module_name_.
  // Avoids heap allocations during static initialization that would otherwise
  // stay live until process exit.
  static AppCallback* callbacks_head_;
};

// Register app callbacks for a module.
//
// This can be used to initialize a module when an app is created and tear it
// down on destruction.
//
// For example:
// FIREBASE_APP_REGISTER_CALLBACKS(\
//   analytics,
//   {
//     if (app == ::firebase::App::GetInstance()) {
//       firebase::analytics::Initialize(*app);
//     }
//     return kInitResultSuccess;
//   },
//   {
//     if (app == ::firebase::App::GetInstance()) {
//       firebase::analytics::Terminate();
//     }
//   });
#define FIREBASE_APP_REGISTER_CALLBACKS(module_name, created_code,             \
                                        destroyed_code, enabled_by_default)    \
  namespace firebase {                                                         \
  static InitResult module_name##Created(::firebase::App* app) {               \
    created_code;                                                              \
  }                                                                            \
  static void module_name##Destroyed(::firebase::App* app) { destroyed_code; } \
  static ::firebase::AppCallback module_name##_app_callback(                   \
      #module_name, module_name##Created, module_name##Destroyed,              \
      enabled_by_default);                                                     \
  /* This is a global symbol that is referenced from all compilation units */  \
  /* that include this module. */                                              \
  void* FIREBASE_APP_REGISTER_CALLBACKS_INITIALIZER_NAME(module_name)          \
      FIREBASE_APP_KEEP_SYMBOL = &module_name##_app_callback;                  \
  } /* namespace firebase */

// Register the library that a module reports in the Firebase user agent on
// desktop. See AppCallback::SetLibrary().
//
// This must follow FIREBASE_APP_REGISTER_CALLBACKS() for the same module in
// the same source file.
//
// For example:
// FIREBASE_APP_REGISTER_LIBRARY(auth, "fire-auth",
//                               FIREBASE_VERSION_NUMBER_STRING);
#if FIREBASE_PLATFORM_DESKTOP
#define FIREBASE_APP_REGISTER_LIBRARY(module_name, library_name,         \
                                      library_version)                   \
  namespace firebase {                                                   \
  static const ::firebase::AppCallback::LibraryRegistration              \
      module_name##_library_registration(&module_name##_app_callback,    \
                                         library_name, library_version); \
  } /* namespace firebase */
#else
// The Android and iOS SDKs register their own libraries.
#define FIREBASE_APP_REGISTER_LIBRARY(module_name, library_name, \
                                      library_version)
#endif  // FIREBASE_PLATFORM_DESKTOP

// Helper class to provide easy management and static access of
// ReferenceCountedFutureImpls for modules.
class StaticFutureData {
 public:
  explicit StaticFutureData(int num_functions) : api_(num_functions) {}
  ~StaticFutureData() {}

  ReferenceCountedFutureImpl* api() { return &api_; }

  // Cleanup StaticFutureData for the specified module.
  static void CleanupFutureDataForModule(const void* module_identifier);
  // Get the StaticFutureData instance for the specified module.  Creates a new
  // one if none already exists.
  static StaticFutureData* GetFutureDataForModule(const void* module_identifier,
                                                  int num_functions);

 private:
  ReferenceCountedFutureImpl api_;

  // Static storage of StaticFutureDatas per module.  Keyed on a void pointer
  // that should be declared in the module to serve as a unique identifier.
  static std::map<const void*, StaticFutureData*>* s_future_datas_;

  static StaticFutureData* CreateNewData(const void* module_identifier,
                                         int num_functions);
};

// Platform independent function to split a string based on specified character
// delimiter. Returns a vector of constituent parts.
std::vector<std::string> SplitString(const std::string& s, char delimiter);

// Helper function to combine a string and other object into a unique
// identifier. Primarily used to manage listening to JNI Tasks on Android.
// Note that repeated calls are expected to return different values.
std::string CreateApiIdentifier(const char* api_id, void* object);

}  // namespace firebase

#endif  // FIREBASE_APP_SRC_UTIL_H_
