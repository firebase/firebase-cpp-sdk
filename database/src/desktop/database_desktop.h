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

#ifndef FIREBASE_DATABASE_SRC_DESKTOP_DATABASE_DESKTOP_H_
#define FIREBASE_DATABASE_SRC_DESKTOP_DATABASE_DESKTOP_H_

#include <stdint.h>

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/src/cleanup_notifier.h"
#include "app/src/future_manager.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/logger.h"
#include "app/src/safe_reference.h"
#include "app/src/scheduler.h"
#include "database/src/common/query_spec.h"
#include "database/src/desktop/connection/host_info.h"
#include "database/src/desktop/connection/persistent_connection.h"
#include "database/src/desktop/core/event_registration.h"
#include "database/src/desktop/core/indexed_variant.h"
#include "database/src/desktop/core/repo.h"
#include "database/src/desktop/push_child_name_generator.h"
#include "database/src/desktop/query_desktop.h"
#include "database/src/desktop/transaction_data.h"
#include "database/src/desktop/util_desktop.h"
#include "database/src/include/firebase/database/database_reference.h"

namespace firebase {
namespace database {
namespace internal {

// For constructing, copying or moving DatabaseReferences atomically.
Mutex& DatabaseReferenceConstructorMutex();

typedef int64_t WriteId;

class SingleValueListener : public ValueListener {
 public:
  SingleValueListener(ReferenceCountedFutureImpl* future,
                      SafeFutureHandle<DataSnapshot> handle);
  ~SingleValueListener() override;
  void OnValueChanged(const DataSnapshot& snapshot) override;
  void OnCancelled(const Error& error_code, const char* error_message) override;

 private:
  ReferenceCountedFutureImpl* future_;
  SafeFutureHandle<DataSnapshot> handle_;
};

struct ActiveListenerRegistry {
  struct DrainingEntry {
    EventRegistration::ListenerKind kind;
    QuerySpec query_spec;
    const void* listener_ptr;
    std::shared_ptr<EventRegistration> registration;
  };

  std::map<QuerySpec,
           std::map<ValueListener*, std::shared_ptr<EventRegistration>>>
      value_registrations;
  std::map<QuerySpec,
           std::map<ChildListener*, std::shared_ptr<EventRegistration>>>
      child_registrations;

  // Registrations removed or server-cancelled while any callback thread is
  // still executing on them. Entries are erased by exact pointer identity
  // (entry.registration.get() == reg.get()) only when
  // !reg->HasAnyActiveCallback().
  std::vector<DrainingEntry> draining;
};

// This is the desktop implementation of Database.
class DatabaseInternal {
 public:
  explicit DatabaseInternal(App* app);

  DatabaseInternal(App* app, const char* url);

  ~DatabaseInternal();

  // Stops all background threads (WebSocket I/O and Repo scheduler), closes
  // LevelDB, and clears active listener registrations. Idempotent.
  void Shutdown();

  bool is_shutting_down() const {
    return shutting_down_.load(std::memory_order_acquire);
  }

  void set_owner_database(Database* owner) {
    owner_database_.store(owner, std::memory_order_release);
  }
  Database* owner_database() const {
    return owner_database_.load(std::memory_order_acquire);
  }

  void set_scheduler_thread_id(std::thread::id id) {
    scheduler_thread_id_.store(id, std::memory_order_release);
  }
  bool IsOnRepoSchedulerThread() const {
    return scheduler_thread_id_.load(std::memory_order_acquire) ==
           std::this_thread::get_id();
  }

  App* GetApp();

  DatabaseReference GetReference();

  DatabaseReference GetReference(const char* path);

  DatabaseReference GetReferenceFromUrl(const char* url);

  void GoOffline();

  void GoOnline();

  void PurgeOutstandingWrites();

  const char* GetSdkVersion();

  void SetPersistenceEnabled(bool enabled);

  bool persistence_enabled() const { return persistence_enabled_; }

  // Set the logging verbosity.
  void set_log_level(LogLevel log_level);

  // Get the logging verbosity.
  LogLevel log_level() const;

  FutureManager& future_manager() { return future_manager_; }

  // Whether this object was successfully initialized by the constructor.
  bool initialized() const { return app_ != nullptr; }

  const char* database_url() const { return database_url_.c_str(); }

  CleanupNotifier& cleanup() { return cleanup_; }

  bool RegisterValueListener(const QuerySpec& spec, ValueListener* listener,
                             std::shared_ptr<EventRegistration> registration);
  bool RegisterChildListener(const QuerySpec& spec, ChildListener* listener,
                             std::shared_ptr<EventRegistration> registration);

  void RemoveValueListener(const QuerySpec& spec, ValueListener* listener);
  void RemoveAllValueListeners(const QuerySpec& spec);
  void RemoveChildListener(const QuerySpec& spec, ChildListener* listener);
  void RemoveAllChildListeners(const QuerySpec& spec);

  // Moves matching active user registration into draining before OnCancelled.
  // Returns true iff an entry was inserted into draining.
  bool BeginServerCancel(const std::shared_ptr<EventRegistration>& reg);
  void FinishServerCancel(const std::shared_ptr<EventRegistration>& reg);

  // Erases draining entries matching reg.get() iff
  // !reg->HasAnyActiveCallback().
  void PruneDrainingRegistration(const std::shared_ptr<EventRegistration>& reg);

  size_t DrainingRegistrationCountForTesting();

  PushChildNameGenerator& name_generator() { return name_generator_; }

  typedef firebase::internal::SafeReference<DatabaseInternal> ThisRef;
  typedef firebase::internal::SafeReferenceLock<DatabaseInternal> ThisRefLock;

  // Call from transaction response to handle the response result.
  void HandleTransactionResponse(const connection::ResponsePtr& ptr);

  // The url that was passed to the constructor.
  const std::string& constructor_url() const { return constructor_url_; }

  Repo* repo() {
    std::lock_guard<std::mutex> lock(repo_mutex_);
    return repo_.get();
  }

  Logger* logger() { return &logger_; }

 private:
  void EnsureRepo();

  template <typename ListenerT>
  void RemoveSingleListener(
      std::map<QuerySpec,
               std::map<ListenerT*, std::shared_ptr<EventRegistration>>>&
          registrations_map,
      EventRegistration::ListenerKind kind, const QuerySpec& spec,
      ListenerT* listener);

  template <typename ListenerT>
  void RemoveAllListeners(
      std::map<QuerySpec,
               std::map<ListenerT*, std::shared_ptr<EventRegistration>>>&
          registrations_map,
      EventRegistration::ListenerKind kind, const QuerySpec& spec);

  App* app_;
  std::atomic<Database*> owner_database_{nullptr};
  std::atomic<bool> shutting_down_{false};
  std::atomic<std::thread::id> scheduler_thread_id_{};

  // Destroyed LAST: DataSnapshots inside FutureManager backings unregister
  // from cleanup_ during ~FutureManager().
  CleanupNotifier cleanup_;

  // Destroyed AFTER listener_registry_ and repo_: all SingleValueListeners,
  // TransactionData, OnDisconnectResponses, and queued SafeFutureHandles are
  // destroyed while FutureManager is still alive.
  FutureManager future_manager_;

  Mutex listener_mutex_;
  ActiveListenerRegistry listener_registry_;

  // Needed to generate names that are guarenteed to be unique.
  PushChildNameGenerator name_generator_;

  std::string database_url_;

  // The url passed to the constructor (or "" if none was passed).
  // We keep it so that we can find the database in our cache.
  std::string constructor_url_;

  std::string api_client_;

  bool persistence_enabled_ = false;

  // The logger for this instance of the database.
  Logger logger_;

  std::mutex repo_mutex_;
  std::condition_variable repo_cv_;
  bool repo_initializing_ = false;
  // Destroyed FIRST via Shutdown(): stops WebSocket, joins scheduler, closes
  // LevelDB, and drops SyncTree references while future_manager_ is alive.
  std::unique_ptr<Repo> repo_;
};

}  // namespace internal
}  // namespace database
}  // namespace firebase

#endif  // FIREBASE_DATABASE_SRC_DESKTOP_DATABASE_DESKTOP_H_
