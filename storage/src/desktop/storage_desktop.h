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

#ifndef FIREBASE_STORAGE_SRC_DESKTOP_STORAGE_DESKTOP_H_
#define FIREBASE_STORAGE_SRC_DESKTOP_STORAGE_DESKTOP_H_

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "app/src/cleanup_notifier.h"
#include "app/src/future_manager.h"
#include "storage/src/common/lifetime_gate.h"
#include "storage/src/desktop/desktop_operation.h"
#include "storage/src/desktop/storage_path.h"
#include "storage/src/desktop/storage_reference_desktop.h"
#include "storage/src/include/firebase/storage/common.h"

namespace firebase {
namespace storage {

class Storage;

namespace internal {

class StorageInternal {
 public:
  // Build a Storage. A nullptr or empty url uses the default getInstance.
  StorageInternal(App* app, const char* url);
  ~StorageInternal();

  // Cancels and drains all in-flight asynchronous operations before
  // StorageReference/Metadata cleanup and FutureManager destruction.
  void Shutdown();

  // Get the firebase::App that this Storage was created with.
  ::firebase::App* app() const { return app_; }

  // Tracks the owning Storage wrapper without calling Storage::GetInstance().
  void set_owner_storage(Storage* owner) {
    owner_storage_.store(owner, std::memory_order_release);
  }
  Storage* owner_storage() const {
    return owner_storage_.load(std::memory_order_acquire);
  }

  // Return the URL we were created with, if we were created with it explicitly.
  std::string url() const { return url_; }

  // Get a StorageReference to the root of the storage bucket.
  StorageReferenceInternal* GetReference();

  // Get a StorageReference for the specified path.
  StorageReferenceInternal* GetReference(const char* path);

  // Get a StorageReference for the provided URL.
  StorageReferenceInternal* GetReferenceFromUrl(const char* url);

  // Returns the maximum time (in seconds) to retry a download if a failure
  // occurs.
  double max_download_retry_time() const;

  // Sets the maximum time (in seconds) to retry a download if a failure occurs.
  void set_max_download_retry_time(double max_download_retry_time);

  // Returns the maximum time (in seconds) to retry an upload if a failure
  // occurs.
  double max_upload_retry_time() const;

  // Sets the maximum time (in seconds) to retry an upload if a failure occurs.
  void set_max_upload_retry_time(double max_upload_retry_time);

  // Returns the maximum time (in seconds) to retry operations other than upload
  // and download if a failure occurs.
  double max_operation_retry_time() const;

  // Sets the maximum time (in seconds) to retry operations other than upload
  // and download if a failure occurs.
  void set_max_operation_retry_time(double max_operation_retry_time);

  // Whether this object was successfully initialized by the constructor.
  bool initialized() const { return app_ != nullptr; }

  // When this is deleted, it will clean up all StorageReferences and other
  // objects.
  FutureManager& future_manager() { return future_manager_; }
  CleanupNotifier& cleanup() { return cleanup_; }

  // Fetches the auth token (if available) from app via the function callback
  // registry. If not available, it returns an empty string.
  std::string GetAuthToken();

  // Get the user agent to send with storage requests.
  const std::string& user_agent() const { return user_agent_; }

  // Configures the Storage SDK to use an emulated backend instead of the
  // default remote backend.
  void UseEmulator(const char* host, int port);

  // Returns the Host for the storage backend.
  std::string get_host() const;

  // Returns the Port for the storage backend.
  int get_port() const;

  // Returns the url scheme currently in use for the storage backend.
  std::string get_scheme() const;

  // Returns an immutable snapshot of endpoint settings for REST URL generation.
  EndpointConfig GetEndpointConfig() const;

  // Lifetime gate guarding asynchronous accesses to StorageInternal.
  const std::shared_ptr<LifetimeGate<StorageInternal>>& lifetime_gate() const {
    return lifetime_gate_;
  }

  CallbackDispatcher& callback_dispatcher() { return callback_dispatcher_; }
  std::weak_ptr<ExecutorState> executor_weak_state() const {
    return executor_.weak_state();
  }

  uint64_t NextOperationId() {
    return next_operation_id_.fetch_add(1, std::memory_order_relaxed);
  }

  void SubmitOperation(std::shared_ptr<DesktopOperation> op) {
    executor_.Submit(std::move(op));
  }

  // Test seams for hermetic unit testing without live network connections.
  void SetTransportFactoryForTesting(TransportFactory factory);
  TransportFactory GetTransportFactory() const;
  void SetRetryBackoffForTesting(std::chrono::milliseconds initial_backoff,
                                 std::chrono::milliseconds max_backoff);
  std::pair<std::chrono::milliseconds, std::chrono::milliseconds>
  GetRetryBackoff() const;
  void SetAppCheckTimeoutForTesting(std::chrono::milliseconds timeout);
  std::chrono::milliseconds GetAppCheckTimeout() const;

 private:
  App* app_ = nullptr;
  std::atomic<Storage*> owner_storage_{nullptr};

  FutureManager future_manager_;
  CleanupNotifier cleanup_;

  std::string url_;
  StoragePath root_;
  std::string user_agent_;

  mutable std::mutex config_mutex_;
  double max_download_retry_time_ = 600.0;
  double max_operation_retry_time_ = 120.0;
  double max_upload_retry_time_ = 600.0;
  std::string host_ = "firebasestorage.googleapis.com";
  std::string scheme_ = "https";
  int port_ = 443;
  bool configured_ = false;
  TransportFactory transport_factory_;
  std::chrono::milliseconds initial_backoff_{1000};
  std::chrono::milliseconds max_backoff_{30000};
  std::chrono::milliseconds app_check_timeout_{10000};

  std::atomic<uint64_t> next_operation_id_{1};
  std::shared_ptr<LifetimeGate<StorageInternal>> lifetime_gate_;
  CallbackDispatcher callback_dispatcher_;
  OperationExecutor executor_;
};

}  // namespace internal
}  // namespace storage
}  // namespace firebase

#endif  // FIREBASE_STORAGE_SRC_DESKTOP_STORAGE_DESKTOP_H_
