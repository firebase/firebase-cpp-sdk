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

#include "storage/src/include/firebase/storage.h"

#include <assert.h>
#include <string.h>

#include <cstdint>
#include <map>
#include <string>

#include "app/src/assert.h"
#include "app/src/cleanup_notifier.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/include/firebase/version.h"
#include "app/src/no_destructor.h"
#include "app/src/util.h"
#include "storage/src/common/storage_uri_parser.h"

// StorageInternal is defined in these 3 files, one implementation for each OS.
#if FIREBASE_PLATFORM_ANDROID
#include "storage/src/android/storage_android.h"
#elif FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
#include "storage/src/ios/storage_ios.h"
#else
#include "storage/src/desktop/storage_desktop.h"
#endif  // FIREBASE_PLATFORM_ANDROID, FIREBASE_PLATFORM_IOS,
        // FIREBASE_PLATFORM_TVOS

// Register the module initializer.
FIREBASE_APP_REGISTER_CALLBACKS(
    storage, { return ::firebase::kInitResultSuccess; },
    {
        // Nothing to tear down.
    },
    false);
FIREBASE_APP_REGISTER_LIBRARY(storage, "fire-gcs",
                              FIREBASE_VERSION_NUMBER_STRING);

namespace firebase {
namespace storage {

DEFINE_FIREBASE_VERSION_STRING(FirebaseStorage);

// Function-local static wrapped in NoDestructor so it is constructed on first
// use and never destroyed; a Storage owned by a static object can still lock it
// from its destructor during process exit.
static Mutex& StoragesLock() {
  static NoDestructor<Mutex> mutex;
  return *mutex;
}
static std::map<std::pair<App*, std::string>, Storage*>* g_storages = nullptr;

Storage* Storage::GetInstance(::firebase::App* app,
                              InitResult* init_result_out) {
  return GetInstance(app, nullptr, init_result_out);
}

Storage* Storage::GetInstance(::firebase::App* app, const char* url,
                              InitResult* init_result_out) {
  // URL we use for our global index of Storage instances.
  // If a null URL is given, we look up the App's default storage bucket.
  std::string url_idx;
  if (url != nullptr && strlen(url) > 0) {
    url_idx = url;
  } else {
    url_idx = std::string(internal::kCloudStorageScheme) +
              app->options().storage_bucket();
  }

  // Validate storage URL before acquiring StoragesLock().
  static const char kObjectName[] = "Storage";
  std::string path;
  if (!internal::UriToComponents(url_idx, kObjectName, nullptr, &path)) {
    if (init_result_out != nullptr) {
      *init_result_out = kInitResultFailedMissingDependency;
    }
    return nullptr;
  }
  if (!path.empty()) {
    LogError(
        "Unable to create %s from URL %s. "
        "URL should specify a bucket without a path.",
        kObjectName, url_idx.c_str());
    if (init_result_out != nullptr) {
      *init_result_out = kInitResultFailedMissingDependency;
    }
    return nullptr;
  }

  {
    MutexLock lock(StoragesLock());
    if (g_storages != nullptr) {
      auto it = g_storages->find(std::make_pair(app, url_idx));
      if (it != g_storages->end()) {
        if (init_result_out != nullptr) *init_result_out = kInitResultSuccess;
        return it->second;
      }
    }
  }

  // Construct outside StoragesLock() so StoragesLock() remains a pure leaf lock
  // and never nests app_common or CleanupNotifier locks (avoiding AB-BA cycles
  // with App::~App()).
  Storage* candidate = new Storage(app, url);
  if (!candidate->internal_->initialized()) {
    if (init_result_out != nullptr) {
      *init_result_out = kInitResultFailedMissingDependency;
    }
    delete candidate;
    return nullptr;
  }

  Storage* result = nullptr;
  Storage* duplicate_to_delete = nullptr;
  {
    MutexLock lock(StoragesLock());
    if (!g_storages) {
      g_storages = new std::map<std::pair<App*, std::string>, Storage*>();
    }
    auto key = std::make_pair(app, url_idx);
    auto it = g_storages->find(key);
    if (it != g_storages->end()) {
      result = it->second;
      duplicate_to_delete = candidate;
    } else {
      g_storages->insert(std::make_pair(key, candidate));
      result = candidate;
    }
  }
  delete duplicate_to_delete;
  if (init_result_out != nullptr) *init_result_out = kInitResultSuccess;
  return result;
}

Storage::Storage(::firebase::App* app, const char* url) {
  internal_ = new internal::StorageInternal(app, url);
  internal_->set_owner_storage(this);

  if (internal_->initialized()) {
    CleanupNotifier* app_notifier = CleanupNotifier::FindByOwner(app);
    assert(app_notifier);
    app_notifier->RegisterObject(this, [](void* object) {
      Storage* storage = reinterpret_cast<Storage*>(object);
      App* app_ptr = nullptr;
      {
        MutexLock lock(StoragesLock());
        if (storage->internal_ != nullptr) {
          app_ptr = storage->internal_->app();
        }
      }
      if (app_ptr != nullptr) {
        LogWarning(
            "Storage object 0x%08x should be deleted before the App 0x%08x "
            "it depends upon.",
            static_cast<int>(reinterpret_cast<intptr_t>(storage)),
            static_cast<int>(reinterpret_cast<intptr_t>(app_ptr)));
      }
      storage->DeleteInternal();
    });
  }
}

void Storage::DeleteInternal() {
  internal::StorageInternal* internal_to_delete = nullptr;
  App* app_to_unregister = nullptr;
  bool was_initialized = false;
  {
    MutexLock lock(StoragesLock());
    if (!internal_) return;

    internal_to_delete = internal_;
    internal_ = nullptr;
    was_initialized = internal_to_delete->initialized();
    if (was_initialized) {
      app_to_unregister = internal_to_delete->app();
      std::string url_idx =
          internal_to_delete->url().empty()
              ? std::string(internal::kCloudStorageScheme) +
                    app_to_unregister->options().storage_bucket()
              : internal_to_delete->url();
      if (g_storages) {
        auto it = g_storages->find(std::make_pair(app_to_unregister, url_idx));
        if (it != g_storages->end() && it->second == this) {
          g_storages->erase(it);
        }
        if (g_storages->empty()) {
          delete g_storages;
          g_storages = nullptr;
        }
      }
    }
  }

  // An instance whose initialization failed was never registered with the
  // App's CleanupNotifier or added to g_storages, and app() may be null.
  if (!was_initialized) {
    delete internal_to_delete;
    return;
  }

  CleanupNotifier* app_notifier =
      CleanupNotifier::FindByOwner(app_to_unregister);
  if (app_notifier) {
    app_notifier->UnregisterObject(this);
  }

  // Cancel and drain active asynchronous operations before invalidating
  // StorageReference/Metadata wrappers and destroying FutureManager.
  internal_to_delete->Shutdown();
  internal_to_delete->cleanup().CleanupAll();
  delete internal_to_delete;
}

Storage::~Storage() { DeleteInternal(); }

::firebase::App* Storage::app() {
  return internal_ ? internal_->app() : nullptr;
}

std::string Storage::url() {
  return internal_ ? internal_->url() : std::string();
}

StorageReference Storage::GetReference() const {
  return internal_ ? StorageReference(internal_->GetReference())
                   : StorageReference(nullptr);
}

StorageReference Storage::GetReference(const char* path) const {
  return internal_ ? StorageReference(internal_->GetReference(path))
                   : StorageReference(nullptr);
}

StorageReference Storage::GetReferenceFromUrl(const char* url) const {
  if (!internal_) return StorageReference(nullptr);

  static const char kObjectName[] = "StorageReference";
  // Extract components from this storage object's URL.
  std::string this_bucket = const_cast<Storage*>(this)->GetReference().bucket();
  // Make sure the specified URL is valid.
  std::string bucket;
  bool valid = internal::UriToComponents(std::string(url), kObjectName, &bucket,
                                         nullptr);
  if (valid) {
    if (!this_bucket.empty() && bucket != this_bucket) {
      LogError(
          "Unable to create %s from URL %s. "
          "URL specifies a different bucket (%s) than this instance (%s)",
          kObjectName, url, bucket.c_str(), this_bucket.c_str());
      valid = false;
    }
  }
  return StorageReference(valid ? internal_->GetReferenceFromUrl(url)
                                : nullptr);
}

double Storage::max_download_retry_time() {
  return internal_ ? internal_->max_download_retry_time() : 0;
}

void Storage::set_max_download_retry_time(double max_transfer_retry_seconds) {
  if (internal_)
    internal_->set_max_download_retry_time(max_transfer_retry_seconds);
}

double Storage::max_upload_retry_time() {
  return internal_ ? internal_->max_upload_retry_time() : 0;
}

void Storage::set_max_upload_retry_time(double max_transfer_retry_seconds) {
  if (internal_)
    internal_->set_max_upload_retry_time(max_transfer_retry_seconds);
}

double Storage::max_operation_retry_time() {
  return internal_ ? internal_->max_operation_retry_time() : 0;
}

void Storage::set_max_operation_retry_time(double max_transfer_retry_seconds) {
  if (internal_)
    return internal_->set_max_operation_retry_time(max_transfer_retry_seconds);
}

void Storage::UseEmulator(const char* host, int port) {
  if (internal_) internal_->UseEmulator(host, port);
}

}  // namespace storage
}  // namespace firebase
