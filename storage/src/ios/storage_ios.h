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

#ifndef FIREBASE_STORAGE_SRC_IOS_STORAGE_IOS_H_
#define FIREBASE_STORAGE_SRC_IOS_STORAGE_IOS_H_

#include <dispatch/dispatch.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "app/src/cleanup_notifier.h"
#include "app/src/future_manager.h"
#include "app/src/include/firebase/app.h"
#include "app/src/util_ios.h"
#include "storage/src/common/lifetime_gate.h"
#include "storage/src/include/firebase/storage/storage_reference.h"

#ifdef __OBJC__

#import "FirebaseStorage-Swift.h"

// Some missing typedefs not included in Swift header.
typedef NSString *FIRStorageHandle;
typedef void (^FIRStorageVoidDataError)(NSData *_Nullable, NSError *_Nullable);
typedef void (^FIRStorageVoidError)(NSError *_Nullable);
typedef void (^FIRStorageVoidMetadata)(FIRStorageMetadata *_Nullable);
typedef void (^FIRStorageVoidMetadataError)(FIRStorageMetadata *_Nullable,
                                            NSError *_Nullable);
typedef void (^FIRStorageVoidSnapshot)(FIRStorageTaskSnapshot *_Nonnull);
typedef void (^FIRStorageVoidURLError)(NSURL *_Nullable, NSError *_Nullable);
FOUNDATION_EXPORT NSString *const FIRStorageErrorDomain NS_SWIFT_NAME(StorageErrorDomain);

#endif  // __OBJC__

namespace firebase {
namespace storage {
namespace internal {

struct IosOperationState;

// This defines the class FIRStoragePointer, which is a C++-compatible wrapper
// around the FIRStorage Obj-C class.
OBJ_C_PTR_WRAPPER(FIRStorage);

class StorageInternal {
 public:
  StorageInternal(App* _Nonnull app, const char* _Nullable url);

  ~StorageInternal();

  // Get the firebase::App that this Storage was created with.
  App* _Nonnull app() const;

  // Return the URL we were created with.
  const std::string& url() const { return url_; }

  // Get a StorageReference to the root of the bucket.
  StorageReferenceInternal* _Nullable GetReference() const;

  // Get a StorageReference for the specified path.
  StorageReferenceInternal* _Nullable GetReference(const char* _Nullable path) const;

  // Get a StorageReference for the provided URL.
  StorageReferenceInternal* _Nullable GetReferenceFromUrl(const char* _Nullable url) const;

  // Returns the maximum time in seconds to retry a download if a failure
  // occurs.
  double max_download_retry_time() const;
  // Sets the maximum time to retry a download if a failure occurs.
  void set_max_download_retry_time(double max_transfer_retry_seconds);

  // Returns the maximum time in seconds to retry an upload if a failure occurs.
  double max_upload_retry_time() const;
  // Sets the maximum time to retry an upload if a failure occurs.
  void set_max_upload_retry_time(double max_transfer_retry_seconds);

  // Returns the maximum time to retry operations other than upload and
  // download if a failure occurs.
  double max_operation_retry_time() const;
  // Sets the maximum time to retry operations other than upload and download
  // if a failure occurs.
  void set_max_operation_retry_time(double max_transfer_retry_seconds);

  // Configures the Storage SDK to use an emulated backend instead of calling
  // the default remote backend.
  void UseEmulator(const char* _Nullable host, int port);

  FutureManager& future_manager() { return future_manager_; }

  // Whether this object was successfully initialized by the constructor.
  bool initialized() const;

  // When this is deleted, it will clean up all StorageReferences and other
  // objects.
  CleanupNotifier& cleanup() { return cleanup_; }

  // Idempotent teardown hook: cancels active operations, breaks ARC retain
  // cycles, drops pending future handles without firing callbacks, and waits
  // for other threads inside LifetimeGate to exit.
  void Shutdown();

  void set_owner_storage(Storage* _Nullable owner) {
    owner_storage_.store(owner, std::memory_order_release);
  }

  Storage* _Nullable owner_storage() const {
    return owner_storage_.load(std::memory_order_acquire);
  }

  std::shared_ptr<LifetimeGate<StorageInternal>> lifetime_gate() const {
    return lifetime_gate_;
  }

  uint64_t NextOperationId() {
    return next_operation_id_.fetch_add(1, std::memory_order_relaxed);
  }

  bool RegisterOperation(const std::shared_ptr<IosOperationState>& op);
  void UnregisterOperation(uint64_t operation_id);

#ifdef __OBJC__
  using IosStorageFactory = FIRStorage* _Nullable (*)(FIRApp* _Nullable app,
                                                      NSString* _Nullable url);
  // Test-only seam for injecting FIRStorageFake doubles without symbol
  // collisions against FirebaseStorage.framework.
  static void SetStorageFactoryForTesting(IosStorageFactory _Nullable factory);
#endif

 private:
#ifdef __OBJC__
  FIRStorage* _Nullable impl() const { return impl_->get(); }
#endif
  // The firebase::App that this Storage was created with.
  App* _Nonnull app_;

  // Object lifetime managed by Objective C ARC.
  std::unique_ptr<FIRStoragePointer> impl_;

  FutureManager future_manager_;

  std::string url_;

  CleanupNotifier cleanup_;

  std::atomic<Storage* _Nullable> owner_storage_{nullptr};
  std::shared_ptr<LifetimeGate<StorageInternal>> lifetime_gate_;
  std::atomic<uint64_t> next_operation_id_{1};
  std::mutex ops_mutex_;
  std::unordered_map<uint64_t, std::shared_ptr<IosOperationState>> active_ops_;
};

}  // namespace internal
}  // namespace storage
}  // namespace firebase

#endif  // FIREBASE_STORAGE_SRC_IOS_STORAGE_IOS_H_
