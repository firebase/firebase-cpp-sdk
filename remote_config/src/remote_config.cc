// Copyright 2019 Google LLC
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

#include "remote_config/src/include/firebase/remote_config.h"

#include <cassert>
#include <cstdint>

#include "app/src/cleanup_notifier.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/no_destructor.h"
#include "app/src/semaphore.h"
#include "app/src/time.h"
#include "include/firebase/remote_config.h"
#include "remote_config/src/common.h"

// RemoteConfigInternal is defined in these 3 files, one implementation for each
// OS.
#if FIREBASE_PLATFORM_ANDROID
#include "remote_config/src/android/remote_config_android.h"
#elif FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
#include "remote_config/src/ios/remote_config_ios.h"
#else
#include "remote_config/src/desktop/remote_config_desktop.h"
#endif  // FIREBASE_PLATFORM_ANDROID, FIREBASE_PLATFORM_IOS,
        // FIREBASE_PLATFORM_TVOS

namespace firebase {
namespace remote_config {

// The global map of Apps to RemoteConfigs.
//
// The mutex is a function-local static wrapped in NoDestructor so it is ready
// in any initialization order and never destroyed before static-owned
// RemoteConfig instances tear down. The map itself is lazily allocated on
// insert and deleted when empty so no CRT heap nodes (such as MSVC std::map
// sentinel/proxy nodes) remain allocated at exit.
using RemoteConfigMap = std::map<App*, RemoteConfig*>;

static RemoteConfigMap* g_remote_configs = nullptr;

static Mutex& RemoteConfigsMutex() {
  static NoDestructor<Mutex> mutex;
  return *mutex;
}

// Must be called with RemoteConfigsMutex() held.
static RemoteConfig* FindRemoteConfigLocked(App* app) {
  if (g_remote_configs == nullptr) return nullptr;
  RemoteConfigMap::iterator it = g_remote_configs->find(app);
  if (it != g_remote_configs->end()) {
    return it->second;
  }
  return nullptr;
}

RemoteConfig* RemoteConfig::GetInstance(App* app) {
  MutexLock lock(RemoteConfigsMutex());
  // Return the RemoteConfig if it already exists.
  RemoteConfig* existing_rc = FindRemoteConfigLocked(app);
  if (existing_rc) {
    return existing_rc;
  }

  // Create a new RemoteConfig and initialize.
  RemoteConfig* rc = new RemoteConfig(app);
  LogDebug("Creating RemoteConfig %p for App %s", rc, app->name());

  if (rc->InitInternal()) {
    // Cleanup this object if app is destroyed.
    CleanupNotifier* notifier = CleanupNotifier::FindByOwner(app);
    assert(notifier);
    notifier->RegisterObject(rc, [](void* object) {
      RemoteConfig* rc = reinterpret_cast<RemoteConfig*>(object);
      LogWarning(
          "Remote Config object 0x%08x should be deleted before the App 0x%08x "
          "it depends upon.",
          static_cast<int>(reinterpret_cast<intptr_t>(rc)),
          static_cast<int>(reinterpret_cast<intptr_t>(rc->app())));
      rc->DeleteInternal();
    });

    if (g_remote_configs == nullptr) {
      g_remote_configs = new RemoteConfigMap();
    }
    (*g_remote_configs)[app] = rc;
    return rc;
  }

  delete rc;
  return nullptr;
}

RemoteConfig* RemoteConfig::FindRemoteConfig(App* app) {
  MutexLock lock(RemoteConfigsMutex());
  return FindRemoteConfigLocked(app);
}

void RemoteConfig::DeleteInternal() {
  MutexLock lock(RemoteConfigsMutex());
  if (!internal_) return;

  // An instance whose initialization failed was never registered with the
  // App's CleanupNotifier, added to RemoteConfigs(), or left holding JNI/iOS
  // class references.
  if (!internal_->Initialized()) {
    delete internal_;
    internal_ = nullptr;
    return;
  }

  CleanupNotifier* notifier = CleanupNotifier::FindByOwner(app());
  assert(notifier);
  notifier->UnregisterObject(this);

  internal_->Cleanup();
  delete internal_;
  internal_ = nullptr;

  // Remove rc from g_remote_configs and free the map when empty.
  if (g_remote_configs != nullptr) {
    g_remote_configs->erase(app());
    if (g_remote_configs->empty()) {
      delete g_remote_configs;
      g_remote_configs = nullptr;
    }
  }
}

RemoteConfig::RemoteConfig(App* app) {
  FIREBASE_ASSERT(app != nullptr);
  app_ = app;
  internal_ = new internal::RemoteConfigInternal(*app);
}

RemoteConfig::~RemoteConfig() { DeleteInternal(); }

bool RemoteConfig::InitInternal() { return internal_->Initialized(); }

Future<ConfigInfo> RemoteConfig::EnsureInitialized() {
  return internal_->EnsureInitialized();
}

Future<ConfigInfo> RemoteConfig::EnsureInitializedLastResult() {
  return internal_->EnsureInitializedLastResult();
}

Future<bool> RemoteConfig::Activate() { return internal_->Activate(); }

Future<bool> RemoteConfig::ActivateLastResult() {
  return internal_->ActivateLastResult();
}

Future<bool> RemoteConfig::FetchAndActivate() {
  return internal_->FetchAndActivate();
}

Future<bool> RemoteConfig::FetchAndActivateLastResult() {
  return internal_->FetchAndActivateLastResult();
}

Future<void> RemoteConfig::Fetch() {
  return Fetch(GetConfigSettings().minimum_fetch_interval_in_milliseconds /
               firebase::internal::kMillisecondsPerSecond);
}

Future<void> RemoteConfig::Fetch(uint64_t cache_expiration_in_seconds) {
  return internal_->Fetch(cache_expiration_in_seconds);
}

Future<void> RemoteConfig::FetchLastResult() {
  return internal_->FetchLastResult();
}

#if defined(__ANDROID__)
Future<void> RemoteConfig::SetDefaults(int defaults_resource_id) {
  return internal_->SetDefaults(defaults_resource_id);
}
#endif  // __ANDROID__

Future<void> RemoteConfig::SetDefaults(const ConfigKeyValueVariant* defaults,
                                       size_t number_of_defaults) {
  return internal_->SetDefaults(defaults, number_of_defaults);
}

Future<void> RemoteConfig::SetDefaults(const ConfigKeyValue* defaults,
                                       size_t number_of_defaults) {
  return internal_->SetDefaults(defaults, number_of_defaults);
}

Future<void> RemoteConfig::SetDefaultsLastResult() {
  return internal_->SetDefaultsLastResult();
}

Future<void> RemoteConfig::SetConfigSettings(ConfigSettings settings) {
  return internal_->SetConfigSettings(settings);
}

ConfigSettings RemoteConfig::GetConfigSettings() {
  return internal_->GetConfigSettings();
}

Future<void> RemoteConfig::SetConfigSettingsLastResult() {
  return internal_->SetConfigSettingsLastResult();
}

Future<void> RemoteConfig::SetCustomSignals(
    const std::map<std::string, Variant>& custom_signals) {
  return internal_->SetCustomSignals(custom_signals);
}

Future<void> RemoteConfig::SetCustomSignalsLastResult() {
  return internal_->SetCustomSignalsLastResult();
}

bool RemoteConfig::GetBoolean(const char* key) {
  return GetBoolean(key, static_cast<ValueInfo*>(nullptr));
}

bool RemoteConfig::GetBoolean(const char* key, ValueInfo* info) {
  return internal_->GetBoolean(key, info);
}

int64_t RemoteConfig::GetLong(const char* key) {
  return GetLong(key, static_cast<ValueInfo*>(nullptr));
}

int64_t RemoteConfig::GetLong(const char* key, ValueInfo* info) {
  return internal_->GetLong(key, info);
}

double RemoteConfig::GetDouble(const char* key) {
  return GetDouble(key, static_cast<ValueInfo*>(nullptr));
}

double RemoteConfig::GetDouble(const char* key, ValueInfo* info) {
  return internal_->GetDouble(key, info);
}

std::string RemoteConfig::GetString(const char* key) {
  return GetString(key, static_cast<ValueInfo*>(nullptr));
}

std::string RemoteConfig::GetString(const char* key, ValueInfo* info) {
  return internal_->GetString(key, info);
}

std::vector<unsigned char> RemoteConfig::GetData(const char* key) {
  return GetData(key, static_cast<ValueInfo*>(nullptr));
}

std::vector<unsigned char> RemoteConfig::GetData(const char* key,
                                                 ValueInfo* info) {
  return internal_->GetData(key, info);
}

std::vector<std::string> RemoteConfig::GetKeysByPrefix(const char* prefix) {
  return internal_->GetKeysByPrefix(prefix);
}

std::vector<std::string> RemoteConfig::GetKeys() {
  return internal_->GetKeys();
}

std::map<std::string, Variant> RemoteConfig::GetAll() {
  return internal_->GetAll();
}

// TODO(b/147143718): Change to a more descriptive name.
const ConfigInfo RemoteConfig::GetInfo() { return internal_->GetInfo(); }

ConfigUpdateListenerRegistration RemoteConfig::AddOnConfigUpdateListener(
    std::function<void(ConfigUpdate&&, RemoteConfigError)>
        config_update_listener) {
  return internal_->AddOnConfigUpdateListener(config_update_listener);
}

}  // namespace remote_config
}  // namespace firebase
