// Copyright 2016 Google LLC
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

#include "database/src/include/firebase/database.h"

#include <assert.h>

#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

#include "app/src/app_common.h"
#include "app/src/assert.h"
#include "app/src/cleanup_notifier.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/include/firebase/version.h"
#include "app/src/no_destructor.h"
#include "app/src/util.h"

// DatabaseInternal is defined in these 3 files, one implementation for each OS.
#if FIREBASE_PLATFORM_ANDROID
#include "database/src/android/database_android.h"
#elif FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
#include "database/src/ios/database_ios.h"
#elif defined(FIREBASE_TARGET_DESKTOP)
#include "database/src/desktop/database_desktop.h"
#else
#include "database/src/stub/database_stub.h"
#endif  // FIREBASE_PLATFORM_ANDROID, FIREBASE_PLATFORM_IOS,
        // FIREBASE_PLATFORM_TVOS, defined(FIREBASE_TARGET_DESKTOP)

// Register the module initializer.
FIREBASE_APP_REGISTER_CALLBACKS(
    database, { return ::firebase::kInitResultSuccess; },
    {
        // Nothing to tear down.
    },
    false);
FIREBASE_APP_REGISTER_LIBRARY(database, "fire-rtdb",
                              FIREBASE_VERSION_NUMBER_STRING);

namespace firebase {
namespace database {

DEFINE_FIREBASE_VERSION_STRING(FirebaseDatabase);

using internal::DatabaseInternal;

struct DatabaseSlot {
  enum class State {
    kInitializing,
    kActive,
    kShuttingDown,
  };

  State state = State::kActive;
  Database* instance = nullptr;
  DatabaseInternal* tearing_down_internal = nullptr;
};

using DatabaseMap = std::map<std::pair<std::string, std::string>, DatabaseSlot>;

// Function-local static wrapped in NoDestructor so it is constructed on first
// use and never destroyed; a Database owned by a static object can still lock
// it from its destructor during process exit.
static std::mutex& DatabasesMutex() {
  static NoDestructor<std::mutex> mutex;
  return *mutex;
}
static std::condition_variable& DatabasesCv() {
  static NoDestructor<std::condition_variable> cv;
  return *cv;
}
static DatabaseMap* g_databases = nullptr;

namespace internal {
Mutex& DatabaseReferenceConstructorMutex() {
  static NoDestructor<Mutex> mutex;
  return *mutex;
}
}  // namespace internal

namespace {
DatabaseMap::key_type MakeKey(App* app, const std::string& url) {
  return std::make_pair(std::string(app->name()), url);
}
}  // namespace

Database* Database::GetInstance(App* app, const char* url,
                                InitResult* init_result_out) {
  if (!app) {
    LogError("Database::GetInstance(): The app must not be null.");
    return nullptr;
  }
  const DatabaseMap::key_type key = MakeKey(app, std::string(url ? url : ""));
  std::unique_lock<std::mutex> lock(DatabasesMutex());

  while (g_databases != nullptr) {
    DatabaseMap::iterator it = g_databases->find(key);
    if (it == g_databases->end()) {
      break;
    }
    if (it->second.state == DatabaseSlot::State::kShuttingDown) {
      if (it->second.tearing_down_internal != nullptr &&
          it->second.tearing_down_internal->IsOnRepoSchedulerThread()) {
        LogError(
            "Database::GetInstance(): Cannot re-create a Database instance "
            "from its own listener or Future callback while it is shutting "
            "down.");
        if (init_result_out != nullptr) {
          *init_result_out = kInitResultFailedMissingDependency;
        }
        return nullptr;
      }
      DatabasesCv().wait(lock);
      continue;
    }
    if (it->second.state == DatabaseSlot::State::kInitializing) {
      DatabasesCv().wait(lock);
      continue;
    }
    if (init_result_out != nullptr) *init_result_out = kInitResultSuccess;
    return it->second.instance;
  }

  if (!g_databases) {
    g_databases = new DatabaseMap();
  }
  DatabaseSlot init_slot;
  init_slot.state = DatabaseSlot::State::kInitializing;
  (*g_databases)[key] = init_slot;
  // Release DatabasesMutex() before constructing DatabaseInternal / Database
  // because construction acquires App and CleanupNotifier locks, while ~App()
  // holds those locks when calling Database::DeleteInternal().
  lock.unlock();

  Database* database = url ? new Database(app, new DatabaseInternal(app, url))
                           : new Database(app, new DatabaseInternal(app));
  lock.lock();
  if (database->internal_ == nullptr || !database->internal_->initialized()) {
    if (init_result_out != nullptr) {
      *init_result_out = kInitResultFailedMissingDependency;
    }
    if (g_databases != nullptr) {
      DatabaseMap::iterator it = g_databases->find(key);
      if (it != g_databases->end() &&
          it->second.state == DatabaseSlot::State::kInitializing) {
        g_databases->erase(it);
        if (g_databases->empty()) {
          delete g_databases;
          g_databases = nullptr;
        }
      }
    }
    lock.unlock();
    DatabasesCv().notify_all();
    delete database;
    return nullptr;
  }

  database->internal_->set_owner_database(database);
  if (g_databases != nullptr) {
    DatabaseMap::iterator it = g_databases->find(key);
    if (it != g_databases->end() &&
        it->second.state == DatabaseSlot::State::kInitializing) {
      it->second.state = DatabaseSlot::State::kActive;
      it->second.instance = database;
    }
  }
  lock.unlock();
  DatabasesCv().notify_all();
  if (init_result_out != nullptr) *init_result_out = kInitResultSuccess;
  return database;
}

Database* Database::GetInstance(App* app, InitResult* init_result_out) {
  return GetInstance(app, nullptr, init_result_out);
}

Database::Database(::firebase::App* app, internal::DatabaseInternal* internal)
    : internal_(internal) {
  if (internal_->initialized()) {
    CleanupNotifier* app_notifier = CleanupNotifier::FindByOwner(app);
    assert(app_notifier);
    app_notifier->RegisterObject(this, [](void* object) {
      Database* database = reinterpret_cast<Database*>(object);
      Logger* logger = app_common::FindAppLoggerByName(database->app()->name());
      logger->LogWarning(
          "Database object 0x%08x should be deleted before the App 0x%08x it "
          "depends upon.",
          static_cast<int>(reinterpret_cast<intptr_t>(database)),
          static_cast<int>(reinterpret_cast<intptr_t>(database->app())));
      database->DeleteInternal();
    });
  }
}

void Database::DeleteInternal() {
  App* my_app = nullptr;
  std::string url;
  DatabaseInternal* to_delete = nullptr;
  DatabaseMap::key_type key;
  bool was_initialized = false;

  // Phase 1: Detach internal_ and mark the (app, url) cache slot as shutting
  // down while holding DatabasesMutex(), then release DatabasesMutex() before
  // joining background threads or invoking CleanupAll().
  {
    std::lock_guard<std::mutex> lock(DatabasesMutex());
    if (!internal_) return;

    to_delete = internal_;
    internal_ = nullptr;

    // An instance whose initialization failed was never registered with the
    // App's CleanupNotifier or added to g_databases, and app() may be null.
    was_initialized = to_delete->initialized();
    if (was_initialized) {
      my_app = to_delete->GetApp();
      url = to_delete->constructor_url();
      to_delete->set_owner_database(nullptr);
      key = MakeKey(my_app, url);
      if (g_databases != nullptr) {
        DatabaseSlot& slot = (*g_databases)[key];
        slot.state = DatabaseSlot::State::kShuttingDown;
        slot.instance = nullptr;
        slot.tearing_down_internal = to_delete;
      }
    }
  }

  if (!was_initialized) {
    delete to_delete;
    return;
  }

  // Phase 2: Unregister from App, stop all background threads and close
  // LevelDB via Shutdown() BEFORE running CleanupAll(), then delete to_delete
  // and release the cache slot.
  CleanupNotifier* app_notifier = CleanupNotifier::FindByOwner(my_app);
  if (app_notifier != nullptr) {
    app_notifier->UnregisterObject(this);
  }

  to_delete->Shutdown();

  // Clear tearing_down_internal before deleting to_delete so any spurious
  // wakeup in Database::GetInstance() never dereferences freed memory.
  {
    std::lock_guard<std::mutex> lock(DatabasesMutex());
    if (g_databases != nullptr) {
      auto it = g_databases->find(key);
      if (it != g_databases->end()) {
        it->second.tearing_down_internal = nullptr;
      }
    }
  }

  {
    MutexLock db_ref_lock(internal::DatabaseReferenceConstructorMutex());
    to_delete->cleanup().CleanupAll();
  }

  delete to_delete;

  {
    std::lock_guard<std::mutex> lock(DatabasesMutex());
    if (g_databases != nullptr) {
      g_databases->erase(key);
      if (g_databases->empty()) {
        delete g_databases;
        g_databases = nullptr;
      }
    }
  }
  DatabasesCv().notify_all();
}

Database::~Database() { DeleteInternal(); }

Database::Database(const Database& src) {
  FIREBASE_ASSERT_MESSAGE(false,
                          "Can't copy a firebase::database::Database object.");
}

Database& Database::operator=(const Database& src) {
  FIREBASE_ASSERT_MESSAGE(false,
                          "Can't copy a firebase::database::Database object.");
  return *this;
}

App* Database::app() const { return internal_ ? internal_->GetApp() : nullptr; }

const char* Database::url() const {
  return internal_ ? internal_->constructor_url().c_str() : "";
}

DatabaseReference Database::GetReference() const {
  return internal_ ? internal_->GetReference() : DatabaseReference();
}

DatabaseReference Database::GetReference(const char* path) const {
  return internal_ && path ? internal_->GetReference(path)
                           : DatabaseReference();
}

DatabaseReference Database::GetReferenceFromUrl(const char* url) const {
  return internal_ && url ? internal_->GetReferenceFromUrl(url)
                          : DatabaseReference();
}

void Database::GoOffline() {
  if (internal_) internal_->GoOffline();
}

void Database::GoOnline() {
  if (internal_) internal_->GoOnline();
}

void Database::PurgeOutstandingWrites() {
  if (internal_) internal_->PurgeOutstandingWrites();
}

void Database::set_persistence_enabled(bool enabled) {
  if (internal_) internal_->SetPersistenceEnabled(enabled);
}

void Database::set_log_level(LogLevel log_level) {
  if (internal_) internal_->set_log_level(log_level);
}

LogLevel Database::log_level() const {
  return internal_ ? internal_->log_level() : kLogLevelInfo;
}

}  // namespace database
}  // namespace firebase
