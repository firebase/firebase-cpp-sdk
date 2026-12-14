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

#include "storage/src/ios/storage_ios.h"

#include <atomic>
#include <cassert>
#include <utility>

#import <Foundation/Foundation.h>
#import "FirebaseStorage-Swift.h"

#include "app/src/app_ios.h"
#include "app/src/assert.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/future.h"
#include "app/src/log.h"
#include "app/src/reference_counted_future_impl.h"
#include "storage/src/ios/ios_operation_state.h"
#include "storage/src/ios/storage_reference_ios.h"

namespace firebase {
namespace storage {
namespace internal {

namespace {

std::atomic<StorageInternal::IosStorageFactory> g_storage_factory_for_testing{nullptr};

}  // namespace

void StorageInternal::SetStorageFactoryForTesting(IosStorageFactory _Nullable factory) {
  g_storage_factory_for_testing.store(factory, std::memory_order_release);
}

StorageInternal::StorageInternal(App* app, const char* url)
    : app_(app),
      impl_(new FIRStoragePointer(nil)),
      lifetime_gate_(std::make_shared<LifetimeGate<StorageInternal>>(this)) {
  url_ = url ? url : "";
  FIRApp* platform_app = app ? app->GetPlatformApp() : nil;
  IosStorageFactory factory =
      g_storage_factory_for_testing.load(std::memory_order_acquire);
  if (factory != nullptr) {
    NSString* url_ns = url_.empty() ? nil : @(url_.c_str());
    impl_.reset(new FIRStoragePointer(factory(platform_app, url_ns)));
    return;
  }
  if (url_.empty()) {
    impl_.reset(new FIRStoragePointer([FIRStorage storageForApp:platform_app]));
  } else {
    @try {
      impl_.reset(new FIRStoragePointer([FIRStorage storageForApp:platform_app
                                                              URL:@(url_.c_str())]));
    } @catch (NSException* exception) {
      LogWarning("Failed to create storage instance for bucket URL '%s'.  %s",
                 url_.c_str(), exception.reason.UTF8String);
      return;
    }
  }
}

StorageInternal::~StorageInternal() {
  // Defensive shutdown so direct unit-test construction of StorageInternal
  // drains active operations cleanly before FutureManager is destroyed.
  Shutdown();
}

void StorageInternal::Shutdown() {
  owner_storage_.store(nullptr, std::memory_order_release);
  if (!lifetime_gate_->BeginShutdown()) {
    return;
  }

  std::unordered_map<uint64_t, std::shared_ptr<IosOperationState>> ops_to_cancel;
  {
    std::lock_guard<std::mutex> lock(ops_mutex_);
    ops_to_cancel.swap(active_ops_);
  }

  for (auto& entry : ops_to_cancel) {
    const std::shared_ptr<IosOperationState>& op = entry.second;
    FIRStorageObservableTask* local_task = nil;
    StorageFutureHandle local_handle;
    {
      std::lock_guard<std::mutex> lock(op->mutex);
      op->cancelled = true;
      op->completed.store(true, std::memory_order_release);
      if (op->task) {
        local_task = op->task->get();
        op->task.reset();
      }
      local_handle = std::exchange(op->handle, std::monostate{});
      op->future_impl = nullptr;
    }

    if (op->controller_state) {
      CompleteControllerState(op->controller_state, /*has_progress=*/false, 0, -1);
    }
    DetachListenerOperation(op->listener_weak, op->operation_id);
    CancelTaskIfSupported(local_task);
    // Destroy local_handle outside op->mutex while FutureManager is still alive
    // and without firing user completion callbacks.
    local_handle = std::monostate{};
  }
  ops_to_cancel.clear();

  lifetime_gate_->WaitForOtherThreadsAndClear();
}

bool StorageInternal::RegisterOperation(const std::shared_ptr<IosOperationState>& op) {
  if (!op) return false;
  bool accepted = false;
  {
    std::lock_guard<std::mutex> lock(ops_mutex_);
    if (!lifetime_gate_->IsShuttingDown()) {
      active_ops_.emplace(op->operation_id, op);
      accepted = true;
    }
  }
  if (!accepted) {
    StorageFutureHandle local_handle;
    {
      std::lock_guard<std::mutex> lock(op->mutex);
      op->cancelled = true;
      op->completed.store(true, std::memory_order_release);
      local_handle = std::exchange(op->handle, std::monostate{});
      op->future_impl = nullptr;
    }
    if (op->controller_state) {
      CompleteControllerState(op->controller_state, /*has_progress=*/false, 0, -1);
    }
    local_handle = std::monostate{};
  }
  return accepted;
}

void StorageInternal::UnregisterOperation(uint64_t operation_id) {
  std::shared_ptr<IosOperationState> removed;
  {
    std::lock_guard<std::mutex> lock(ops_mutex_);
    auto it = active_ops_.find(operation_id);
    if (it != active_ops_.end()) {
      removed = std::move(it->second);
      active_ops_.erase(it);
    }
  }
  // Release shared_ptr outside ops_mutex_.
}

::firebase::App* StorageInternal::app() const { return app_; }

StorageReferenceInternal* StorageInternal::GetReference() const {
  return new StorageReferenceInternal(
      const_cast<StorageInternal*>(this),
      std::make_unique<FIRStorageReferencePointer>(impl().reference));
}

StorageReferenceInternal* StorageInternal::GetReference(const char* path) const {
  return new StorageReferenceInternal(
      const_cast<StorageInternal*>(this),
      std::make_unique<FIRStorageReferencePointer>([impl() referenceWithPath:@(path)]));
}

StorageReferenceInternal* StorageInternal::GetReferenceFromUrl(const char* url) const {
  FIRStorageReference* reference = nil;
  std::string url_string = url ? url : "";
  @try {
    reference = [impl() referenceForURL:@(url)];
  } @catch (NSException* exception) {
    LogWarning("Unable to get storage reference at URL '%s'.  %s",
               url_string.c_str(), exception.reason.UTF8String);
    return nullptr;
  }
  return new StorageReferenceInternal(
      const_cast<StorageInternal*>(this),
      std::make_unique<FIRStorageReferencePointer>(reference));
}

double StorageInternal::max_download_retry_time() const { return impl().maxDownloadRetryTime; }

void StorageInternal::set_max_download_retry_time(double max_transfer_retry_seconds) {
  impl().maxDownloadRetryTime = max_transfer_retry_seconds;
}

double StorageInternal::max_upload_retry_time() const { return impl().maxUploadRetryTime; }

void StorageInternal::set_max_upload_retry_time(double max_transfer_retry_seconds) {
  impl().maxUploadRetryTime = max_transfer_retry_seconds;
}

double StorageInternal::max_operation_retry_time() const { return impl().maxOperationRetryTime; }

void StorageInternal::set_max_operation_retry_time(double max_transfer_retry_seconds) {
  impl().maxOperationRetryTime = max_transfer_retry_seconds;
}

void StorageInternal::UseEmulator(const char* host, int port) {
  NSCAssert(host && host[0] != '\0', @"Emulator host cannot be null or empty.");
  NSCAssert(port > 0, @"Emulator port must be a positive number.");
  NSString* hostString = [NSString stringWithUTF8String:host];
  [impl() useEmulatorWithHost:hostString port:port];
}

// Whether this object was successfully initialized by the constructor.
bool StorageInternal::initialized() const { return impl() != nil; }

}  // namespace internal
}  // namespace storage
}  // namespace firebase
