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

#include "database/src/desktop/database_desktop.h"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <map>
#include <memory>
#include <queue>
#include <stack>
#include <unordered_map>
#include <utility>
#include <vector>

#include "app/src/app_common.h"
#include "app/src/assert.h"
#include "app/src/function_registry.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/future.h"
#include "app/src/reference_counted_future_impl.h"
#include "app/src/variant_util.h"
#include "database/src/desktop/core/indexed_variant.h"
#include "database/src/desktop/data_snapshot_desktop.h"
#include "database/src/desktop/database_reference_desktop.h"
#include "database/src/desktop/mutable_data_desktop.h"
#include "database/src/desktop/util_desktop.h"
#include "database/src/include/firebase/database/common.h"
#include "database/src/include/firebase/database/database_reference.h"

namespace firebase {

namespace database {
namespace internal {

namespace {

struct AppPersistenceState {
  explicit AppPersistenceState(App* app) : app(app) {}
  App* app;
  std::unordered_map<std::string, bool> by_url;
};

std::string NormalizeDatabaseUrl(const std::string& url) {
  ParseUrl parser;
  if (parser.Parse(url) != ParseUrl::kParseOk) {
    return url;
  }
  std::string normalized_host = parser.hostname;
  std::transform(
      normalized_host.begin(), normalized_host.end(), normalized_host.begin(),
      [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return std::string(parser.secure ? "https://" : "http://") + normalized_host;
}

// Leaf lock guarding GetPersistenceEnabledMap(). Never acquire another lock
// while holding g_persistence_enabled_mutex. Intentionally leaked so it
// outlives static teardown.
Mutex* g_persistence_enabled_mutex = new Mutex();

std::unordered_map<App*, std::unique_ptr<AppPersistenceState>>*
GetPersistenceEnabledMap() {
  static auto* persistence_enabled_map =
      new std::unordered_map<App*, std::unique_ptr<AppPersistenceState>>();
  return persistence_enabled_map;
}

}  // namespace

SingleValueListener::SingleValueListener(ReferenceCountedFutureImpl* future,
                                         SafeFutureHandle<DataSnapshot> handle)
    : future_(future), handle_(handle) {}

SingleValueListener::~SingleValueListener() {}

void SingleValueListener::OnValueChanged(const DataSnapshot& snapshot) {
  future_->CompleteWithResult<DataSnapshot>(handle_, kErrorNone, "", snapshot);
}

void SingleValueListener::OnCancelled(const Error& error_code,
                                      const char* error_message) {
  future_->Complete(handle_, error_code, error_message);
}

DatabaseInternal::DatabaseInternal(App* app)
    : DatabaseInternal(app, app ? app->options().database_url() : "") {
  constructor_url_ = std::string();
}

DatabaseInternal::DatabaseInternal(App* app, const char* url)
    : app_(app),
      cleanup_(),
      future_manager_(),
      listener_mutex_(),
      listener_registry_(),
      name_generator_(),
      database_url_(url),
      constructor_url_(url),
      api_client_(),
      persistence_enabled_(false),
      logger_(app_common::FindAppLoggerByName(app->name())),
      repo_mutex_(),
      repo_cv_(),
      repo_initializing_(false),
      repo_(nullptr) {
  assert(app);
  assert(url);
  const char* ua = App::GetUserAgent();
  api_client_ = ua ? ua : "";

  {
    // Restore persistence_enabled_ for this (App, URL) if it was configured
    // on a prior Database instance.
    MutexLock lock(*g_persistence_enabled_mutex);
    auto* persistence_map = GetPersistenceEnabledMap();
    auto app_it = persistence_map->find(app_);
    if (app_it != persistence_map->end()) {
      const auto& by_url = app_it->second->by_url;
      auto url_it = by_url.find(NormalizeDatabaseUrl(database_url_));
      if (url_it != by_url.end()) {
        persistence_enabled_ = url_it->second;
      }
    }
  }

  // Spin up the token auto-update thread in Auth.
  app_->function_registry()->CallFunction(
      ::firebase::internal::FnAuthStartTokenListener, app_, nullptr, nullptr);
}

DatabaseInternal::~DatabaseInternal() {
  Shutdown();
  {
    MutexLock db_ref_lock(DatabaseReferenceConstructorMutex());
    cleanup_.CleanupAll();
  }

  // If initialization failed, there is nothing to clean up.
  if (app_ == nullptr) return;

  app_->function_registry()->CallFunction(
      ::firebase::internal::FnAuthStopTokenListener, app_, nullptr, nullptr);
}

void DatabaseInternal::Shutdown() {
  shutting_down_.store(true, std::memory_order_release);
  owner_database_.store(nullptr, std::memory_order_release);

  Repo* repo_to_shutdown = nullptr;
  {
    std::unique_lock<std::mutex> lock(repo_mutex_);
    repo_cv_.wait(lock, [this]() { return !repo_initializing_; });
    repo_to_shutdown = repo_.get();
  }

  if (repo_to_shutdown != nullptr) {
    repo_to_shutdown->Shutdown();
  }

  std::unique_ptr<Repo> repo_to_delete;
  {
    std::lock_guard<std::mutex> lock(repo_mutex_);
    repo_to_delete = std::move(repo_);
  }
  repo_to_delete.reset();

  {
    MutexLock lock(listener_mutex_);
    for (auto& spec_entry : listener_registry_.value_registrations) {
      for (auto& kv : spec_entry.second) {
        if (kv.second) {
          kv.second->MarkRemoved();
        }
      }
    }
    for (auto& spec_entry : listener_registry_.child_registrations) {
      for (auto& kv : spec_entry.second) {
        if (kv.second) {
          kv.second->MarkRemoved();
        }
      }
    }
    for (auto& entry : listener_registry_.draining) {
      if (entry.registration) {
        entry.registration->MarkRemoved();
      }
    }
    listener_registry_.value_registrations.clear();
    listener_registry_.child_registrations.clear();
    listener_registry_.draining.clear();
  }
}

App* DatabaseInternal::GetApp() { return app_; }

DatabaseReference DatabaseInternal::GetReference() {
  EnsureRepo();
  return DatabaseReference(new DatabaseReferenceInternal(
      const_cast<DatabaseInternal*>(this), Path()));
}

DatabaseReference DatabaseInternal::GetReference(const char* path) {
  EnsureRepo();
  return DatabaseReference(new DatabaseReferenceInternal(
      const_cast<DatabaseInternal*>(this), Path(path)));
}

DatabaseReference DatabaseInternal::GetReferenceFromUrl(const char* url) {
  EnsureRepo();
  ParseUrl parser;
  auto result = parser.Parse(url);
  if (parser.Parse(url) != ParseUrl::kParseOk) {
    logger_.LogError("Url is not valid: %s", url);
  }

  if (result != ParseUrl::kParseOk) {
    return DatabaseReference();
  }

  connection::HostInfo host_info(parser.hostname.c_str(), parser.ns.c_str(),
                                 parser.secure);

  if (host_info.ToString() != database_url()) {
    logger_.LogError(
        "The hostname of this url (%s) is different from the database url "
        "(%s)",
        url, database_url());
    return DatabaseReference();
  }

  return DatabaseReference(new DatabaseReferenceInternal(
      const_cast<DatabaseInternal*>(this), Path(parser.path)));
}

void DatabaseInternal::GoOffline() {
  if (is_shutting_down()) {
    return;
  }
  EnsureRepo();
  Repo* r = repo();
  if (r == nullptr || !r->is_initialized()) {
    return;
  }
  Repo::ThisRef repo_ref = r->this_ref();
  Repo::ThisRefLock lock(&repo_ref);
  Repo* locked_repo = lock.GetReference();
  if (locked_repo != nullptr && locked_repo->connection() != nullptr) {
    locked_repo->connection()->ScheduleInterrupt();
  }
}

void DatabaseInternal::GoOnline() {
  if (is_shutting_down()) {
    return;
  }
  EnsureRepo();
  Repo* r = repo();
  if (r == nullptr || !r->is_initialized()) {
    return;
  }
  Repo::ThisRef repo_ref = r->this_ref();
  Repo::ThisRefLock lock(&repo_ref);
  Repo* locked_repo = lock.GetReference();
  if (locked_repo != nullptr && locked_repo->connection() != nullptr) {
    locked_repo->connection()->ScheduleResume();
  }
}

void DatabaseInternal::PurgeOutstandingWrites() {
  if (is_shutting_down()) {
    return;
  }
  EnsureRepo();
  Repo* r = repo();
  if (r == nullptr || !r->is_initialized()) {
    return;
  }
  r->scheduler().Schedule([ref = r->this_ref()]() mutable {
    Repo::ThisRefLock lock(&ref);
    Repo* locked_repo = lock.GetReference();
    if (locked_repo != nullptr) {
      locked_repo->PurgeOutstandingWrites();
    }
  });
}

static std::string* g_sdk_version = nullptr;
const char* DatabaseInternal::GetSdkVersion() {
  if (g_sdk_version == nullptr) {
    g_sdk_version = new std::string("Firebase Realtime Database 0.0.1");
  }
  return g_sdk_version->c_str();
}

void DatabaseInternal::SetPersistenceEnabled(bool enabled) {
  AppPersistenceState* state_to_register = nullptr;
  {
    std::lock_guard<std::mutex> lock(repo_mutex_);
    // Only set persistence if the repo has not yet been initialized.
    if (repo_ || repo_initializing_) {
      return;
    }
    persistence_enabled_ = enabled;
    MutexLock persistence_lock(*g_persistence_enabled_mutex);
    auto* persistence_map = GetPersistenceEnabledMap();
    auto it = persistence_map->find(app_);
    if (it == persistence_map->end()) {
      auto state = std::make_unique<AppPersistenceState>(app_);
      state_to_register = state.get();
      it = persistence_map->emplace(app_, std::move(state)).first;
    }
    it->second->by_url[NormalizeDatabaseUrl(database_url_)] = enabled;
  }

  // Register cleanup outside repo_mutex_ and g_persistence_enabled_mutex so
  // CleanupNotifier::CleanupAll() (which holds its own mutex while invoking
  // callbacks) cannot invert lock order with g_persistence_enabled_mutex.
  if (state_to_register != nullptr) {
    CleanupNotifier* app_notifier = CleanupNotifier::FindByOwner(app_);
    if (app_notifier != nullptr) {
      app_notifier->RegisterObject(state_to_register, [](void* object) {
        auto* state = static_cast<AppPersistenceState*>(object);
        App* app = state->app;
        MutexLock lock(*g_persistence_enabled_mutex);
        GetPersistenceEnabledMap()->erase(app);
      });
    }
  }
}

void DatabaseInternal::set_log_level(LogLevel log_level) {
  logger_.SetLogLevel(log_level);
}

LogLevel DatabaseInternal::log_level() const { return logger_.GetLogLevel(); }

bool DatabaseInternal::RegisterValueListener(
    const internal::QuerySpec& spec, ValueListener* listener,
    std::shared_ptr<EventRegistration> registration) {
  if (listener == nullptr || registration == nullptr) {
    return false;
  }
  MutexLock lock(listener_mutex_);
  if (is_shutting_down()) {
    return false;
  }
  auto& listeners = listener_registry_.value_registrations[spec];
  auto result = listeners.emplace(listener, std::move(registration));
  return result.second;
}

bool DatabaseInternal::RegisterChildListener(
    const internal::QuerySpec& spec, ChildListener* listener,
    std::shared_ptr<EventRegistration> registration) {
  if (listener == nullptr || registration == nullptr) {
    return false;
  }
  MutexLock lock(listener_mutex_);
  if (is_shutting_down()) {
    return false;
  }
  auto& listeners = listener_registry_.child_registrations[spec];
  auto result = listeners.emplace(listener, std::move(registration));
  return result.second;
}

template <typename ListenerT>
void DatabaseInternal::RemoveSingleListener(
    std::map<QuerySpec,
             std::map<ListenerT*, std::shared_ptr<EventRegistration>>>&
        registrations_map,
    EventRegistration::ListenerKind kind, const QuerySpec& spec,
    ListenerT* listener) {
  std::shared_ptr<EventRegistration> extracted;
  bool has_active_callback = false;
  std::vector<std::shared_ptr<EventRegistration>> to_wait;

  {
    MutexLock lock(listener_mutex_);
    auto spec_it = registrations_map.find(spec);
    if (spec_it != registrations_map.end()) {
      auto listener_it = spec_it->second.find(listener);
      if (listener_it != spec_it->second.end()) {
        extracted = std::move(listener_it->second);
        spec_it->second.erase(listener_it);
        if (spec_it->second.empty()) {
          registrations_map.erase(spec_it);
        }
        has_active_callback = extracted->MarkRemovedAndHasAnyActiveCallback();
      }
    }

    const void* listener_key = static_cast<const void*>(listener);
    for (const auto& entry : listener_registry_.draining) {
      if (entry.kind == kind && entry.query_spec == spec &&
          entry.listener_ptr == listener_key) {
        to_wait.push_back(entry.registration);
      }
    }

    if (extracted && has_active_callback) {
      listener_registry_.draining.push_back(
          ActiveListenerRegistry::DrainingEntry{kind, spec, listener_key,
                                                extracted});
      to_wait.push_back(extracted);
    }
  }

  for (const auto& reg : to_wait) {
    reg->CancelAndWait();
  }

  if (extracted && !is_shutting_down()) {
    Repo* r = repo();
    if (r != nullptr && r->is_initialized()) {
      r->scheduler().Schedule([ref = r->this_ref(), reg = extracted]() mutable {
        Repo::ThisRefLock lock(&ref);
        Repo* locked_repo = lock.GetReference();
        if (locked_repo != nullptr) {
          locked_repo->RemoveEventCallback(reg);
        }
      });
    }
  }

  if (has_active_callback) {
    PruneDrainingRegistration(extracted);
  }
}

template <typename ListenerT>
void DatabaseInternal::RemoveAllListeners(
    std::map<QuerySpec,
             std::map<ListenerT*, std::shared_ptr<EventRegistration>>>&
        registrations_map,
    EventRegistration::ListenerKind kind, const QuerySpec& spec) {
  std::vector<std::shared_ptr<EventRegistration>> extracted;
  std::vector<std::shared_ptr<EventRegistration>> inserted_draining;
  std::vector<std::shared_ptr<EventRegistration>> to_wait;

  {
    MutexLock lock(listener_mutex_);
    auto spec_it = registrations_map.find(spec);
    if (spec_it != registrations_map.end()) {
      extracted.reserve(spec_it->second.size());
      for (auto& kv : spec_it->second) {
        extracted.push_back(std::move(kv.second));
      }
      registrations_map.erase(spec_it);
    }

    for (const auto& entry : listener_registry_.draining) {
      if (entry.kind == kind && entry.query_spec == spec) {
        to_wait.push_back(entry.registration);
      }
    }

    for (const auto& reg : extracted) {
      if (reg->MarkRemovedAndHasAnyActiveCallback()) {
        listener_registry_.draining.push_back(
            ActiveListenerRegistry::DrainingEntry{kind, spec,
                                                  reg->listener_key(), reg});
        inserted_draining.push_back(reg);
        to_wait.push_back(reg);
      }
    }
  }

  for (const auto& reg : to_wait) {
    reg->CancelAndWait();
  }

  if (!extracted.empty() && !is_shutting_down()) {
    Repo* r = repo();
    if (r != nullptr && r->is_initialized()) {
      r->scheduler().Schedule(
          [ref = r->this_ref(), regs = std::move(extracted)]() mutable {
            Repo::ThisRefLock lock(&ref);
            Repo* locked_repo = lock.GetReference();
            if (locked_repo != nullptr) {
              locked_repo->RemoveEventCallbacks(std::move(regs));
            }
          });
    }
  }

  for (const auto& reg : inserted_draining) {
    PruneDrainingRegistration(reg);
  }
}

void DatabaseInternal::RemoveValueListener(const internal::QuerySpec& spec,
                                           ValueListener* listener) {
  RemoveSingleListener(listener_registry_.value_registrations,
                       EventRegistration::ListenerKind::kValue, spec, listener);
}

void DatabaseInternal::RemoveAllValueListeners(
    const internal::QuerySpec& spec) {
  RemoveAllListeners(listener_registry_.value_registrations,
                     EventRegistration::ListenerKind::kValue, spec);
}

void DatabaseInternal::RemoveChildListener(const internal::QuerySpec& spec,
                                           ChildListener* listener) {
  RemoveSingleListener(listener_registry_.child_registrations,
                       EventRegistration::ListenerKind::kChild, spec, listener);
}

void DatabaseInternal::RemoveAllChildListeners(
    const internal::QuerySpec& spec) {
  RemoveAllListeners(listener_registry_.child_registrations,
                     EventRegistration::ListenerKind::kChild, spec);
}

bool DatabaseInternal::BeginServerCancel(
    const std::shared_ptr<EventRegistration>& reg) {
  if (!reg) {
    return false;
  }
  const EventRegistration::ListenerKind kind = reg->listener_kind();
  if (kind == EventRegistration::ListenerKind::kInternal) {
    return false;
  }
  const QuerySpec& spec = reg->query_spec();
  const void* key = reg->listener_key();
  MutexLock lock(listener_mutex_);
  if (kind == EventRegistration::ListenerKind::kValue) {
    auto spec_it = listener_registry_.value_registrations.find(spec);
    if (spec_it == listener_registry_.value_registrations.end()) {
      return false;
    }
    auto* listener = static_cast<ValueListener*>(const_cast<void*>(key));
    auto listener_it = spec_it->second.find(listener);
    if (listener_it == spec_it->second.end() ||
        listener_it->second.get() != reg.get()) {
      return false;
    }
    spec_it->second.erase(listener_it);
    if (spec_it->second.empty()) {
      listener_registry_.value_registrations.erase(spec_it);
    }
  } else if (kind == EventRegistration::ListenerKind::kChild) {
    auto spec_it = listener_registry_.child_registrations.find(spec);
    if (spec_it == listener_registry_.child_registrations.end()) {
      return false;
    }
    auto* listener = static_cast<ChildListener*>(const_cast<void*>(key));
    auto listener_it = spec_it->second.find(listener);
    if (listener_it == spec_it->second.end() ||
        listener_it->second.get() != reg.get()) {
      return false;
    }
    spec_it->second.erase(listener_it);
    if (spec_it->second.empty()) {
      listener_registry_.child_registrations.erase(spec_it);
    }
  } else {
    return false;
  }

  listener_registry_.draining.push_back(
      ActiveListenerRegistry::DrainingEntry{kind, spec, key, reg});
  return true;
}

void DatabaseInternal::FinishServerCancel(
    const std::shared_ptr<EventRegistration>& reg) {
  PruneDrainingRegistration(reg);
}

void DatabaseInternal::PruneDrainingRegistration(
    const std::shared_ptr<EventRegistration>& reg) {
  if (!reg ||
      reg->listener_kind() == EventRegistration::ListenerKind::kInternal) {
    return;
  }
  MutexLock lock(listener_mutex_);
  if (reg->HasAnyActiveCallback()) {
    return;
  }
  auto& draining = listener_registry_.draining;
  draining.erase(
      std::remove_if(
          draining.begin(), draining.end(),
          [&reg](const ActiveListenerRegistry::DrainingEntry& entry) {
            return entry.registration.get() == reg.get();
          }),
      draining.end());
}

size_t DatabaseInternal::DrainingRegistrationCountForTesting() {
  MutexLock lock(listener_mutex_);
  return listener_registry_.draining.size();
}

void DatabaseInternal::EnsureRepo() {
  bool persistence_enabled = false;
  {
    std::unique_lock<std::mutex> lock(repo_mutex_);
    repo_cv_.wait(lock, [this]() { return !repo_initializing_; });
    if (repo_ != nullptr || is_shutting_down()) {
      return;
    }
    repo_initializing_ = true;
    persistence_enabled = persistence_enabled_;
  }

  // Construct Repo outside repo_mutex_ because HostInfo acquires g_app_mutex,
  // while ~App() holds g_app_mutex when invoking DatabaseInternal::Shutdown().
  auto new_repo =
      std::make_unique<Repo>(app_, this, database_url_.c_str(), &logger_,
                             persistence_enabled, api_client_);
  {
    std::lock_guard<std::mutex> lock(repo_mutex_);
    if (!is_shutting_down()) {
      repo_ = std::move(new_repo);
    }
    repo_initializing_ = false;
    repo_cv_.notify_all();
  }
  if (new_repo != nullptr) {
    new_repo->Shutdown();
    new_repo.reset();
  }
}

}  // namespace internal
}  // namespace database
}  // namespace firebase
