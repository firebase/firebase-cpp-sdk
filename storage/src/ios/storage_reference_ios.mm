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

#include "storage/src/ios/storage_reference_ios.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#import <Foundation/Foundation.h>
#import "FirebaseStorage-Swift.h"

#include "app/src/util_ios.h"
#include "storage/src/common/common_internal.h"
#include "storage/src/common/list_result_internal.h"
#include "storage/src/include/firebase/storage.h"
#include "storage/src/include/firebase/storage/common.h"
#include "storage/src/include/firebase/storage/controller.h"
#include "storage/src/include/firebase/storage/list_result.h"
#include "storage/src/include/firebase/storage/metadata.h"
#include "storage/src/ios/controller_ios.h"
#include "storage/src/ios/ios_operation_state.h"
#include "storage/src/ios/listener_ios.h"
#include "storage/src/ios/metadata_ios.h"
#include "storage/src/ios/storage_ios.h"
#include "storage/src/ios/util_ios.h"

namespace firebase {
namespace storage {
namespace internal {

enum StorageReferenceFn {
  kStorageReferenceFnDelete = 0,
  kStorageReferenceFnGetBytes,
  kStorageReferenceFnGetFile,
  kStorageReferenceFnGetDownloadUrl,
  kStorageReferenceFnGetMetadata,
  kStorageReferenceFnUpdateMetadata,
  kStorageReferenceFnPutBytes,
  kStorageReferenceFnPutFile,
  kStorageReferenceFnList,
  kStorageReferenceFnCount,
};

namespace {

NSURL* _Nullable LocalFileUrlFromPath(const char* _Nullable path) {
  if (path == nullptr || path[0] == '\0') {
    return nil;
  }
  NSString* path_string = @(path);
  if (path_string.length == 0) {
    return nil;
  }
  if ([path_string hasPrefix:@"file://"]) {
    return [NSURL URLWithString:path_string];
  }
  return [NSURL fileURLWithPath:path_string];
}

// Extracts task, detaches listener, updates controller_state, enters
// LifetimeGate<StorageInternal>, unregisters op, and invokes complete_fn
// outside all locks with the extracted ReferenceCountedFutureImpl* and
// StorageFutureHandle.
template <typename CompleteFn>
void CompleteIosOperation(const std::shared_ptr<IosOperationState>& op,
                          CompleteFn&& complete_fn) {
  if (!op) return;
  if (op->completed.exchange(true, std::memory_order_acq_rel)) {
    return;
  }

  FIRStorageObservableTask* local_task = nil;
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    if (op->task) {
      local_task = op->task->get();
      op->task.reset();
    }
  }

  DetachListenerOperation(op->listener_weak, op->operation_id);

  if (op->controller_state) {
    bool has_progress = false;
    int64_t final_bytes = 0;
    int64_t final_total = -1;
    if (local_task != nil) {
      NSProgress* progress = local_task.snapshot.progress;
      if (progress != nil) {
        has_progress = true;
        final_bytes = progress.completedUnitCount;
        final_total = progress.totalUnitCount;
      }
    }
    CompleteControllerState(op->controller_state, has_progress, final_bytes,
                            final_total);
  }

  // Enter LifetimeGate BEFORE reading or extracting op->handle/op->future_impl
  // or touching caller-owned buffers.
  auto guard = LifetimeGate<StorageInternal>::TryEnter(op->storage_gate);
  if (!guard) {
    return;
  }

  guard.get()->UnregisterOperation(op->operation_id);

  ReferenceCountedFutureImpl* local_future_impl = nullptr;
  StorageFutureHandle local_handle;
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    local_future_impl = op->future_impl;
    op->future_impl = nullptr;
    local_handle = std::exchange(op->handle, std::monostate{});
  }

  if (local_future_impl == nullptr || !HasStorageFutureHandle(local_handle)) {
    return;
  }

  complete_fn(guard.get(), local_future_impl, local_handle, local_task);
  // Never dereference guard.get() after complete_fn invokes user callbacks.
}

void CompleteIosError(ReferenceCountedFutureImpl* future_impl,
                      StorageFutureHandle& local_handle, Error error_code,
                      const char* error_string) {
  if (auto* h = std::get_if<SafeFutureHandle<void>>(&local_handle)) {
    future_impl->Complete(*h, error_code, error_string);
  } else if (auto* h = std::get_if<SafeFutureHandle<size_t>>(&local_handle)) {
    future_impl->Complete(*h, error_code, error_string);
  } else if (auto* h =
                 std::get_if<SafeFutureHandle<std::string>>(&local_handle)) {
    future_impl->Complete(*h, error_code, error_string);
  } else if (auto* h =
                 std::get_if<SafeFutureHandle<Metadata>>(&local_handle)) {
    future_impl->CompleteWithResult(*h, error_code, error_string,
                                    MetadataInternal::GetInvalidMetadata());
  } else if (auto* h = std::get_if<SafeFutureHandle<StorageListResult>>(
                 &local_handle)) {
    future_impl->CompleteWithResult(*h, error_code, error_string,
                                    StorageListResult());
  }
}

bool IsPreStartCancelled(const std::shared_ptr<IosOperationState>& op) {
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    if (op->cancelled || op->completed.load(std::memory_order_acquire)) {
      return true;
    }
  }
  if (op->controller_state) {
    std::lock_guard<std::mutex> lock(op->controller_state->mutex);
    if (op->controller_state->pending_cancel) {
      return true;
    }
  }
  return false;
}

void FinalizeStartedTask(const std::shared_ptr<IosOperationState>& op,
                         FIRStorageObservableTask* _Nullable task) {
  if (!op || task == nil) return;
  bool should_attach = false;
  bool should_cancel = false;
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    // Check cancellation / shutdown before op->completed because
    // StorageInternal::Shutdown() marks both cancelled and completed while
    // op->task may still be null; cancelling an already-completed task is a
    // safe no-op.
    if (op->cancelled || op->storage_gate->IsShuttingDown()) {
      should_cancel = true;
    } else if (op->completed.load(std::memory_order_acquire)) {
      // Task completed synchronously inline before returning; do not retain it.
    } else {
      op->task = std::make_unique<FIRStorageObservableTaskPointer>(task);
      op->started = true;
      should_attach = true;
    }
  }
  if (should_cancel) {
    CancelTaskIfSupported(task);
  } else if (should_attach) {
    ControllerAttachActions actions;
    if (op->controller_state) {
      actions = AttachControllerTask(op->controller_state, task);
    }
    if (actions.apply_cancel) {
      CancelTaskIfSupported(task);
    } else {
      // Attach listener observers before applying a pending pause so
      // Listener::OnPaused is never missed.
      AttachListenerTask(op->listener_weak, op, task);
      if (actions.apply_pause) {
        PauseTaskIfSupported(task);
      }
    }
  }
}

}  // namespace

StorageReferenceInternal::StorageReferenceInternal(
    StorageInternal* storage, std::unique_ptr<FIRStorageReferencePointer> impl)
    : storage_(storage), impl_(std::move(impl)) {
  if (storage_) {
    storage_->future_manager().AllocFutureApi(this, kStorageReferenceFnCount);
  }
}

StorageReferenceInternal::~StorageReferenceInternal() {
  if (storage_) {
    storage_->future_manager().ReleaseFutureApi(this);
  }
}

StorageReferenceInternal::StorageReferenceInternal(
    const StorageReferenceInternal& other)
    : storage_(other.storage_) {
  impl_.reset(new FIRStorageReferencePointer(*other.impl_));
  if (storage_) {
    storage_->future_manager().AllocFutureApi(this, kStorageReferenceFnCount);
  }
}

StorageReferenceInternal& StorageReferenceInternal::operator=(
    const StorageReferenceInternal& other) {
  if (this == &other) return *this;
  if (storage_ != other.storage_) {
    if (storage_) {
      storage_->future_manager().ReleaseFutureApi(this);
    }
    storage_ = other.storage_;
    if (storage_) {
      storage_->future_manager().AllocFutureApi(this, kStorageReferenceFnCount);
    }
  }
  impl_.reset(new FIRStorageReferencePointer(*other.impl_));
  return *this;
}

StorageReferenceInternal::StorageReferenceInternal(
    StorageReferenceInternal&& other)
    : storage_(other.storage_), impl_(std::move(other.impl_)) {
  other.storage_ = nullptr;
  other.impl_ = std::make_unique<FIRStorageReferencePointer>(nil);
  if (storage_) {
    storage_->future_manager().MoveFutureApi(&other, this);
  }
}

StorageReferenceInternal& StorageReferenceInternal::operator=(
    StorageReferenceInternal&& other) {
  if (this == &other) return *this;
  if (storage_) {
    storage_->future_manager().ReleaseFutureApi(this);
  }
  storage_ = other.storage_;
  impl_ = std::move(other.impl_);
  other.storage_ = nullptr;
  other.impl_ = std::make_unique<FIRStorageReferencePointer>(nil);
  if (storage_) {
    storage_->future_manager().MoveFutureApi(&other, this);
  }
  return *this;
}

StorageReference StorageReferenceInternal::Wrap(
    StorageReferenceInternal* _Nullable internal) {
  return StorageReference(internal);
}

std::shared_ptr<ListenerState> StorageReferenceInternal::ExtractListenerState(
    Listener* _Nullable listener) {
  return (listener != nullptr && listener->impl_ != nullptr)
             ? listener->impl_->state()
             : nullptr;
}

Storage* StorageReferenceInternal::storage() {
  return storage_ ? storage_->owner_storage() : nullptr;
}

StorageReferenceInternal* StorageReferenceInternal::Child(
    const char* path) const {
  if (!storage_ || path == nullptr || impl() == nil) return nullptr;
  return new StorageReferenceInternal(
      storage_,
      std::make_unique<FIRStorageReferencePointer>([impl() child:@(path)]));
}

Future<void> StorageReferenceInternal::Delete() {
  if (!storage_) return Future<void>();
  auto gate_guard =
      LifetimeGate<StorageInternal>::TryEnter(storage_->lifetime_gate());
  if (!gate_guard) return Future<void>();

  ReferenceCountedFutureImpl* future_impl = future();
  SafeFutureHandle<void> handle =
      future_impl->SafeAlloc<void>(kStorageReferenceFnDelete);
  Future<void> result_future = MakeFuture(future_impl, handle);

  auto op = std::make_shared<IosOperationState>(
      storage_->NextOperationId(), storage_->lifetime_gate(), future_impl,
      StorageFutureHandle(std::move(handle)), nullptr,
      std::weak_ptr<ListenerState>());
  if (!storage_->RegisterOperation(op)) {
    return result_future;
  }

  FIRStorageReference* my_impl = impl();
  FIRStorageVoidError completion = ^(NSError* error) {
    CompleteIosOperation(
        op, [error](StorageInternal* /*storage*/,
                    ReferenceCountedFutureImpl* impl_ptr,
                    StorageFutureHandle& local_handle,
                    FIRStorageObservableTask* /*task*/) {
          Error error_code = NSErrorToErrorCode(error);
          const char* error_string = GetErrorMessage(error_code);
          if (auto* h = std::get_if<SafeFutureHandle<void>>(&local_handle)) {
            impl_ptr->Complete(*h, error_code, error_string);
          }
        });
  };
  [my_impl deleteWithCompletion:completion];
  return result_future;
}

Future<void> StorageReferenceInternal::DeleteLastResult() {
  return static_cast<const Future<void>&>(
      future()->LastResult(kStorageReferenceFnDelete));
}

std::string StorageReferenceInternal::bucket() {
  NSString* value = impl().bucket;
  return value != nil && value.UTF8String != nullptr ? std::string(value.UTF8String)
                                                     : std::string();
}

std::string StorageReferenceInternal::full_path() {
  NSString* value = impl().fullPath;
  return std::string("/") +
         (value != nil && value.UTF8String != nullptr
              ? std::string(value.UTF8String)
              : std::string());
}

Future<size_t> StorageReferenceInternal::GetFile(const char* path,
                                                 Listener* listener,
                                                 Controller* controller_out) {
  if (!storage_) return Future<size_t>();
  auto gate_guard =
      LifetimeGate<StorageInternal>::TryEnter(storage_->lifetime_gate());
  if (!gate_guard) return Future<size_t>();

  ReferenceCountedFutureImpl* future_impl = future();
  SafeFutureHandle<size_t> handle =
      future_impl->SafeAlloc<size_t>(kStorageReferenceFnGetFile);
  Future<size_t> result_future = MakeFuture(future_impl, handle);

  // Validate local path synchronously before mutating controller_out.
  if (path == nullptr || path[0] == '\0') {
    future_impl->Complete(handle, kErrorUnknown, "Path cannot be empty.");
    return result_future;
  }
  NSURL* local_file_url = LocalFileUrlFromPath(path);
  if (local_file_url == nil) {
    future_impl->Complete(handle, kErrorUnknown,
                          "Unable to convert provided path to valid URL");
    return result_future;
  }

  FIRStorageReference* my_impl = impl();
  auto ctrl_state = std::make_shared<ControllerState>(
      storage_->lifetime_gate(), my_impl, /*initial_pending_valid=*/true);
  auto listener_state = ExtractListenerState(listener);
  auto op = std::make_shared<IosOperationState>(
      storage_->NextOperationId(), storage_->lifetime_gate(), future_impl,
      StorageFutureHandle(std::move(handle)), ctrl_state, listener_state);
  {
    std::lock_guard<std::mutex> lock(ctrl_state->mutex);
    ctrl_state->operation = op;
  }
  ControllerInternal::Bind(controller_out, ctrl_state);

  if (!storage_->RegisterOperation(op)) {
    return result_future;
  }

  FIRStorageVoidURLError completion = ^(NSURL* url, NSError* error) {
    CompleteIosOperation(
        op, [url, error](StorageInternal* /*storage*/,
                         ReferenceCountedFutureImpl* impl_ptr,
                         StorageFutureHandle& local_handle,
                         FIRStorageObservableTask* local_task) {
          Error error_code = NSErrorToErrorCode(error);
          const char* error_string = GetErrorMessage(error_code);
          auto* h = std::get_if<SafeFutureHandle<size_t>>(&local_handle);
          if (!h) return;
          if (error == nil) {
            size_t bytes_transferred = 0;
            bool got_file_size = false;
            if (url != nil && url.path != nil) {
              NSDictionary<NSFileAttributeKey, id>* attrs =
                  [[NSFileManager defaultManager] attributesOfItemAtPath:url.path
                                                                   error:nil];
              NSNumber* file_size = attrs[NSFileSize];
              if (file_size != nil) {
                bytes_transferred =
                    static_cast<size_t>(file_size.unsignedLongLongValue);
                got_file_size = true;
              }
            }
            if (!got_file_size && local_task != nil &&
                local_task.snapshot.progress != nil) {
              int64_t completed_units =
                  local_task.snapshot.progress.completedUnitCount;
              if (completed_units > 0) {
                bytes_transferred = static_cast<size_t>(completed_units);
              }
            }
            impl_ptr->CompleteWithResult(*h, error_code, error_string,
                                         bytes_transferred);
          } else {
            impl_ptr->Complete(*h, error_code, error_string);
          }
        });
  };

  util::DispatchAsyncSafeMainQueue(^() {
    auto main_guard = LifetimeGate<StorageInternal>::TryEnter(op->storage_gate);
    if (!main_guard) {
      return;
    }
    if (IsPreStartCancelled(op)) {
      CompleteIosOperation(
          op, [](StorageInternal* /*storage*/,
                 ReferenceCountedFutureImpl* impl_ptr,
                 StorageFutureHandle& local_handle,
                 FIRStorageObservableTask* /*task*/) {
            CompleteIosError(impl_ptr, local_handle, kErrorCancelled,
                             GetErrorMessage(kErrorCancelled));
          });
      return;
    }
    FIRStorageDownloadTask* download_task =
        [my_impl writeToFile:local_file_url completion:completion];
    FinalizeStartedTask(op, download_task);
  });

  return result_future;
}

Future<size_t> StorageReferenceInternal::GetFileLastResult() {
  return static_cast<const Future<size_t>&>(
      future()->LastResult(kStorageReferenceFnGetFile));
}

Future<size_t> StorageReferenceInternal::GetBytes(void* buffer,
                                                  size_t buffer_size,
                                                  Listener* listener,
                                                  Controller* controller_out) {
  if (!storage_) return Future<size_t>();
  auto gate_guard =
      LifetimeGate<StorageInternal>::TryEnter(storage_->lifetime_gate());
  if (!gate_guard) return Future<size_t>();

  ReferenceCountedFutureImpl* future_impl = future();
  SafeFutureHandle<size_t> handle =
      future_impl->SafeAlloc<size_t>(kStorageReferenceFnGetBytes);
  Future<size_t> result_future = MakeFuture(future_impl, handle);

  FIRStorageReference* my_impl = impl();
  auto ctrl_state = std::make_shared<ControllerState>(
      storage_->lifetime_gate(), my_impl, /*initial_pending_valid=*/true);
  auto listener_state = ExtractListenerState(listener);
  auto op = std::make_shared<IosOperationState>(
      storage_->NextOperationId(), storage_->lifetime_gate(), future_impl,
      StorageFutureHandle(std::move(handle)), ctrl_state, listener_state);
  {
    std::lock_guard<std::mutex> lock(ctrl_state->mutex);
    ctrl_state->operation = op;
  }
  ControllerInternal::Bind(controller_out, ctrl_state);

  if (!storage_->RegisterOperation(op)) {
    return result_future;
  }

  FIRStorageVoidDataError completion = ^(NSData* _Nullable data,
                                         NSError* _Nullable error) {
    CompleteIosOperation(
        op, [buffer, buffer_size, data, error](
                StorageInternal* /*storage*/,
                ReferenceCountedFutureImpl* impl_ptr,
                StorageFutureHandle& local_handle,
                FIRStorageObservableTask* /*task*/) {
          Error error_code = NSErrorToErrorCode(error);
          const char* error_string = GetErrorMessage(error_code);
          auto* h = std::get_if<SafeFutureHandle<size_t>>(&local_handle);
          if (!h) return;
          if (data != nil) {
            size_t copy_size =
                std::min(static_cast<size_t>(data.length), buffer_size);
            if (copy_size > 0 && buffer != nullptr) {
              std::memcpy(buffer, data.bytes, copy_size);
            }
            impl_ptr->CompleteWithResult(*h, error_code, error_string,
                                         copy_size);
          } else {
            impl_ptr->Complete(*h, error_code, error_string);
          }
        });
  };

  util::DispatchAsyncSafeMainQueue(^() {
    auto main_guard = LifetimeGate<StorageInternal>::TryEnter(op->storage_gate);
    if (!main_guard) {
      return;
    }
    if (IsPreStartCancelled(op)) {
      CompleteIosOperation(
          op, [](StorageInternal* /*storage*/,
                 ReferenceCountedFutureImpl* impl_ptr,
                 StorageFutureHandle& local_handle,
                 FIRStorageObservableTask* /*task*/) {
            CompleteIosError(impl_ptr, local_handle, kErrorCancelled,
                             GetErrorMessage(kErrorCancelled));
          });
      return;
    }
    FIRStorageDownloadTask* download_task =
        [my_impl dataWithMaxSize:static_cast<int64_t>(buffer_size)
                      completion:completion];
    FinalizeStartedTask(op, download_task);
  });

  return result_future;
}

Future<size_t> StorageReferenceInternal::GetBytesLastResult() {
  return static_cast<const Future<size_t>&>(
      future()->LastResult(kStorageReferenceFnGetBytes));
}

Future<std::string> StorageReferenceInternal::GetDownloadUrl() {
  if (!storage_) return Future<std::string>();
  auto gate_guard =
      LifetimeGate<StorageInternal>::TryEnter(storage_->lifetime_gate());
  if (!gate_guard) return Future<std::string>();

  ReferenceCountedFutureImpl* future_impl = future();
  SafeFutureHandle<std::string> handle =
      future_impl->SafeAlloc<std::string>(kStorageReferenceFnGetDownloadUrl);
  Future<std::string> result_future = MakeFuture(future_impl, handle);

  auto op = std::make_shared<IosOperationState>(
      storage_->NextOperationId(), storage_->lifetime_gate(), future_impl,
      StorageFutureHandle(std::move(handle)), nullptr,
      std::weak_ptr<ListenerState>());
  if (!storage_->RegisterOperation(op)) {
    return result_future;
  }

  FIRStorageReference* my_impl = impl();
  FIRStorageVoidURLError completion = ^(NSURL* url, NSError* error) {
    CompleteIosOperation(
        op, [url, error](StorageInternal* /*storage*/,
                         ReferenceCountedFutureImpl* impl_ptr,
                         StorageFutureHandle& local_handle,
                         FIRStorageObservableTask* /*task*/) {
          Error error_code = NSErrorToErrorCode(error);
          const char* error_string = GetErrorMessage(error_code);
          auto* h = std::get_if<SafeFutureHandle<std::string>>(&local_handle);
          if (!h) return;
          if (url != nil && url.absoluteString.UTF8String != nullptr) {
            impl_ptr->CompleteWithResult(
                *h, error_code, error_string,
                std::string(url.absoluteString.UTF8String));
          } else {
            impl_ptr->Complete(*h, error_code, error_string);
          }
        });
  };
  [my_impl downloadURLWithCompletion:completion];
  return result_future;
}

Future<std::string> StorageReferenceInternal::GetDownloadUrlLastResult() {
  return static_cast<const Future<std::string>&>(
      future()->LastResult(kStorageReferenceFnGetDownloadUrl));
}

Future<Metadata> StorageReferenceInternal::GetMetadata() {
  if (!storage_) return Future<Metadata>();
  auto gate_guard =
      LifetimeGate<StorageInternal>::TryEnter(storage_->lifetime_gate());
  if (!gate_guard) return Future<Metadata>();

  ReferenceCountedFutureImpl* future_impl = future();
  SafeFutureHandle<Metadata> handle =
      future_impl->SafeAlloc<Metadata>(kStorageReferenceFnGetMetadata);
  Future<Metadata> result_future = MakeFuture(future_impl, handle);

  auto op = std::make_shared<IosOperationState>(
      storage_->NextOperationId(), storage_->lifetime_gate(), future_impl,
      StorageFutureHandle(std::move(handle)), nullptr,
      std::weak_ptr<ListenerState>());
  if (!storage_->RegisterOperation(op)) {
    return result_future;
  }

  FIRStorageReference* my_impl = impl();
  FIRStorageVoidMetadataError completion = ^(FIRStorageMetadata* metadata,
                                             NSError* error) {
    CompleteIosOperation(
        op, [metadata, error](StorageInternal* storage_ptr,
                              ReferenceCountedFutureImpl* impl_ptr,
                              StorageFutureHandle& local_handle,
                              FIRStorageObservableTask* /*task*/) {
          Error error_code = NSErrorToErrorCode(error);
          const char* error_string = GetErrorMessage(error_code);
          auto* h = std::get_if<SafeFutureHandle<Metadata>>(&local_handle);
          if (!h) return;
          if (metadata != nil) {
            Metadata result = MetadataInternal::AsMetadata(new MetadataInternal(
                storage_ptr,
                std::make_unique<FIRStorageMetadataPointer>(metadata)));
            impl_ptr->Complete<Metadata>(
                *h, error_code, error_string,
                [&result](Metadata* data) { *data = std::move(result); });
          } else {
            impl_ptr->CompleteWithResult(
                *h, error_code, error_string,
                MetadataInternal::GetInvalidMetadata());
          }
        });
  };
  [my_impl metadataWithCompletion:completion];
  return result_future;
}

Future<Metadata> StorageReferenceInternal::GetMetadataLastResult() {
  return static_cast<const Future<Metadata>&>(
      future()->LastResult(kStorageReferenceFnGetMetadata));
}

Future<Metadata> StorageReferenceInternal::UpdateMetadata(
    const Metadata* metadata) {
  if (!storage_) return Future<Metadata>();
  auto gate_guard =
      LifetimeGate<StorageInternal>::TryEnter(storage_->lifetime_gate());
  if (!gate_guard) return Future<Metadata>();

  ReferenceCountedFutureImpl* future_impl = future();
  SafeFutureHandle<Metadata> handle =
      future_impl->SafeAlloc<Metadata>(kStorageReferenceFnUpdateMetadata);
  Future<Metadata> result_future = MakeFuture(future_impl, handle);

  // Snapshot and commit metadata synchronously on the caller thread so caller
  // Metadata can be destroyed immediately after UpdateMetadata() returns.
  Metadata local_metadata;
  if (metadata != nullptr) {
    local_metadata = *metadata;
  }
  FIRStorageMetadata* metadata_snapshot = nil;
  if (local_metadata.is_valid()) {
    local_metadata.internal_->CommitCustomMetadata();
    metadata_snapshot = local_metadata.internal_->impl();
  }

  auto op = std::make_shared<IosOperationState>(
      storage_->NextOperationId(), storage_->lifetime_gate(), future_impl,
      StorageFutureHandle(std::move(handle)), nullptr,
      std::weak_ptr<ListenerState>());
  if (!storage_->RegisterOperation(op)) {
    return result_future;
  }

  FIRStorageReference* my_impl = impl();
  FIRStorageVoidMetadataError completion = ^(FIRStorageMetadata* metadata_impl,
                                             NSError* error) {
    CompleteIosOperation(
        op, [metadata_impl, error](StorageInternal* storage_ptr,
                                   ReferenceCountedFutureImpl* impl_ptr,
                                   StorageFutureHandle& local_handle,
                                   FIRStorageObservableTask* /*task*/) {
          Error error_code = NSErrorToErrorCode(error);
          const char* error_string = GetErrorMessage(error_code);
          auto* h = std::get_if<SafeFutureHandle<Metadata>>(&local_handle);
          if (!h) return;
          if (metadata_impl != nil) {
            Metadata result = MetadataInternal::AsMetadata(new MetadataInternal(
                storage_ptr,
                std::make_unique<FIRStorageMetadataPointer>(metadata_impl)));
            impl_ptr->Complete<Metadata>(
                *h, error_code, error_string,
                [&result](Metadata* data) { *data = std::move(result); });
          } else {
            impl_ptr->CompleteWithResult(
                *h, error_code, error_string,
                MetadataInternal::GetInvalidMetadata());
          }
        });
  };
  [my_impl updateMetadata:metadata_snapshot completion:completion];
  return result_future;
}

Future<Metadata> StorageReferenceInternal::UpdateMetadataLastResult() {
  return static_cast<const Future<Metadata>&>(
      future()->LastResult(kStorageReferenceFnUpdateMetadata));
}

std::string StorageReferenceInternal::name() {
  NSString* value = impl().name;
  return value != nil && value.UTF8String != nullptr ? std::string(value.UTF8String)
                                                     : std::string();
}

StorageReferenceInternal* StorageReferenceInternal::GetParent() {
  if (!storage_ || impl() == nil) return nullptr;
  FIRStorageReference* parent = impl().parent;
  if (parent == nil) return nullptr;
  return new StorageReferenceInternal(
      storage_, std::make_unique<FIRStorageReferencePointer>(parent));
}

Future<Metadata> StorageReferenceInternal::PutBytes(
    const void* buffer, size_t buffer_size, Listener* listener,
    Controller* controller_out) {
  return PutBytes(buffer, buffer_size, nullptr, listener, controller_out);
}

Future<Metadata> StorageReferenceInternal::PutBytes(
    const void* buffer, size_t buffer_size, const Metadata* metadata,
    Listener* listener, Controller* controller_out) {
  if (!storage_) return Future<Metadata>();
  auto gate_guard =
      LifetimeGate<StorageInternal>::TryEnter(storage_->lifetime_gate());
  if (!gate_guard) return Future<Metadata>();

  ReferenceCountedFutureImpl* future_impl = future();
  SafeFutureHandle<Metadata> handle =
      future_impl->SafeAlloc<Metadata>(kStorageReferenceFnPutBytes);
  Future<Metadata> result_future = MakeFuture(future_impl, handle);

  // Copy caller payload and metadata synchronously so callers can free their
  // buffer and Metadata immediately after PutBytes() returns.
  NSData* upload_data =
      (buffer != nullptr && buffer_size > 0)
          ? [NSData dataWithBytes:buffer length:buffer_size]
          : [NSData data];

  FIRStorageMetadata* metadata_impl = nil;
  Metadata local_metadata;
  if (metadata != nullptr) {
    local_metadata = *metadata;
  }
  internal::MetadataSetDefaults(&local_metadata);
  if (local_metadata.is_valid()) {
    local_metadata.internal_->CommitCustomMetadata();
    metadata_impl = local_metadata.internal_->impl();
  }

  FIRStorageReference* my_impl = impl();
  auto ctrl_state = std::make_shared<ControllerState>(
      storage_->lifetime_gate(), my_impl, /*initial_pending_valid=*/true);
  auto listener_state = ExtractListenerState(listener);
  auto op = std::make_shared<IosOperationState>(
      storage_->NextOperationId(), storage_->lifetime_gate(), future_impl,
      StorageFutureHandle(std::move(handle)), ctrl_state, listener_state);
  {
    std::lock_guard<std::mutex> lock(ctrl_state->mutex);
    ctrl_state->operation = op;
  }
  ControllerInternal::Bind(controller_out, ctrl_state);

  if (!storage_->RegisterOperation(op)) {
    return result_future;
  }

  FIRStorageVoidMetadataError completion =
      ^(FIRStorageMetadata* resultant_metadata, NSError* error) {
        CompleteIosOperation(
            op, [resultant_metadata, error](
                    StorageInternal* storage_ptr,
                    ReferenceCountedFutureImpl* impl_ptr,
                    StorageFutureHandle& local_handle,
                    FIRStorageObservableTask* /*task*/) {
              Error error_code = NSErrorToErrorCode(error);
              const char* error_string = GetErrorMessage(error_code);
              auto* h = std::get_if<SafeFutureHandle<Metadata>>(&local_handle);
              if (!h) return;
              if (error == nil && resultant_metadata != nil) {
                Metadata result = MetadataInternal::AsMetadata(
                    new MetadataInternal(
                        storage_ptr,
                        std::make_unique<FIRStorageMetadataPointer>(
                            resultant_metadata)));
                impl_ptr->Complete<Metadata>(
                    *h, error_code, error_string,
                    [&result](Metadata* data) { *data = std::move(result); });
              } else {
                impl_ptr->CompleteWithResult(
                    *h, error_code, error_string,
                    MetadataInternal::GetInvalidMetadata());
              }
            });
      };

  util::DispatchAsyncSafeMainQueue(^() {
    auto main_guard = LifetimeGate<StorageInternal>::TryEnter(op->storage_gate);
    if (!main_guard) {
      return;
    }
    if (IsPreStartCancelled(op)) {
      CompleteIosOperation(
          op, [](StorageInternal* /*storage*/,
                 ReferenceCountedFutureImpl* impl_ptr,
                 StorageFutureHandle& local_handle,
                 FIRStorageObservableTask* /*task*/) {
            CompleteIosError(impl_ptr, local_handle, kErrorCancelled,
                             GetErrorMessage(kErrorCancelled));
          });
      return;
    }
    FIRStorageUploadTask* upload_task = [my_impl putData:upload_data
                                                metadata:metadata_impl
                                              completion:completion];
    FinalizeStartedTask(op, upload_task);
  });

  return result_future;
}

Future<Metadata> StorageReferenceInternal::PutBytesLastResult() {
  return static_cast<const Future<Metadata>&>(
      future()->LastResult(kStorageReferenceFnPutBytes));
}

Future<Metadata> StorageReferenceInternal::PutFile(const char* path,
                                                   Listener* listener,
                                                   Controller* controller_out) {
  return PutFile(path, nullptr, listener, controller_out);
}

Future<Metadata> StorageReferenceInternal::PutFile(const char* path,
                                                   const Metadata* metadata,
                                                   Listener* listener,
                                                   Controller* controller_out) {
  if (!storage_) return Future<Metadata>();
  auto gate_guard =
      LifetimeGate<StorageInternal>::TryEnter(storage_->lifetime_gate());
  if (!gate_guard) return Future<Metadata>();

  ReferenceCountedFutureImpl* future_impl = future();
  SafeFutureHandle<Metadata> handle =
      future_impl->SafeAlloc<Metadata>(kStorageReferenceFnPutFile);
  Future<Metadata> result_future = MakeFuture(future_impl, handle);

  // Validate local path synchronously before mutating controller_out.
  if (path == nullptr || path[0] == '\0') {
    future_impl->CompleteWithResult(handle, kErrorUnknown,
                                    "Path cannot be empty.",
                                    MetadataInternal::GetInvalidMetadata());
    return result_future;
  }
  NSURL* local_file_url = LocalFileUrlFromPath(path);
  if (local_file_url == nil) {
    future_impl->CompleteWithResult(
        handle, kErrorUnknown, "Unable to convert provided path to valid URL",
        MetadataInternal::GetInvalidMetadata());
    return result_future;
  }

  FIRStorageMetadata* metadata_impl = nil;
  Metadata local_metadata;
  if (metadata != nullptr) {
    local_metadata = *metadata;
  }
  internal::MetadataSetDefaults(&local_metadata);
  if (local_metadata.is_valid()) {
    local_metadata.internal_->CommitCustomMetadata();
    metadata_impl = local_metadata.internal_->impl();
  }

  FIRStorageReference* my_impl = impl();
  auto ctrl_state = std::make_shared<ControllerState>(
      storage_->lifetime_gate(), my_impl, /*initial_pending_valid=*/true);
  auto listener_state = ExtractListenerState(listener);
  auto op = std::make_shared<IosOperationState>(
      storage_->NextOperationId(), storage_->lifetime_gate(), future_impl,
      StorageFutureHandle(std::move(handle)), ctrl_state, listener_state);
  {
    std::lock_guard<std::mutex> lock(ctrl_state->mutex);
    ctrl_state->operation = op;
  }
  ControllerInternal::Bind(controller_out, ctrl_state);

  if (!storage_->RegisterOperation(op)) {
    return result_future;
  }

  FIRStorageVoidMetadataError completion =
      ^(FIRStorageMetadata* resultant_metadata, NSError* error) {
        CompleteIosOperation(
            op, [resultant_metadata, error](
                    StorageInternal* storage_ptr,
                    ReferenceCountedFutureImpl* impl_ptr,
                    StorageFutureHandle& local_handle,
                    FIRStorageObservableTask* /*task*/) {
              Error error_code = NSErrorToErrorCode(error);
              const char* error_string = GetErrorMessage(error_code);
              auto* h = std::get_if<SafeFutureHandle<Metadata>>(&local_handle);
              if (!h) return;
              if (error == nil && resultant_metadata != nil) {
                Metadata result = MetadataInternal::AsMetadata(
                    new MetadataInternal(
                        storage_ptr,
                        std::make_unique<FIRStorageMetadataPointer>(
                            resultant_metadata)));
                impl_ptr->Complete<Metadata>(
                    *h, error_code, error_string,
                    [&result](Metadata* data) { *data = std::move(result); });
              } else {
                impl_ptr->CompleteWithResult(
                    *h, error_code, error_string,
                    MetadataInternal::GetInvalidMetadata());
              }
            });
      };

  util::DispatchAsyncSafeMainQueue(^() {
    auto main_guard = LifetimeGate<StorageInternal>::TryEnter(op->storage_gate);
    if (!main_guard) {
      return;
    }
    if (IsPreStartCancelled(op)) {
      CompleteIosOperation(
          op, [](StorageInternal* /*storage*/,
                 ReferenceCountedFutureImpl* impl_ptr,
                 StorageFutureHandle& local_handle,
                 FIRStorageObservableTask* /*task*/) {
            CompleteIosError(impl_ptr, local_handle, kErrorCancelled,
                             GetErrorMessage(kErrorCancelled));
          });
      return;
    }
    // Check file reachability before starting putFile: because missing files
    // can hang in the underlying iOS SDK. Route errors through
    // CompleteIosOperation so controller_state and active_ops_ clean up.
    NSError* file_url_exists_error = nil;
    if (![local_file_url
            checkResourceIsReachableAndReturnError:&file_url_exists_error]) {
      CompleteIosOperation(
          op, [](StorageInternal* /*storage*/,
                 ReferenceCountedFutureImpl* impl_ptr,
                 StorageFutureHandle& local_handle,
                 FIRStorageObservableTask* /*task*/) {
            CompleteIosError(impl_ptr, local_handle, kErrorObjectNotFound,
                             GetErrorMessage(kErrorObjectNotFound));
          });
      return;
    }

    FIRStorageUploadTask* upload_task = [my_impl putFile:local_file_url
                                                metadata:metadata_impl
                                              completion:completion];
    FinalizeStartedTask(op, upload_task);
  });

  return result_future;
}

Future<Metadata> StorageReferenceInternal::PutFileLastResult() {
  return static_cast<const Future<Metadata>&>(
      future()->LastResult(kStorageReferenceFnPutFile));
}

Future<StorageListResult> StorageReferenceInternal::List(
    int max_results_per_page, const char* page_token) {
  if (!storage_) return Future<StorageListResult>();
  auto gate_guard =
      LifetimeGate<StorageInternal>::TryEnter(storage_->lifetime_gate());
  if (!gate_guard) return Future<StorageListResult>();

  ReferenceCountedFutureImpl* future_impl = future();
  SafeFutureHandle<StorageListResult> handle =
      future_impl->SafeAlloc<StorageListResult>(kStorageReferenceFnList);
  Future<StorageListResult> result_future = MakeFuture(future_impl, handle);

  auto op = std::make_shared<IosOperationState>(
      storage_->NextOperationId(), storage_->lifetime_gate(), future_impl,
      StorageFutureHandle(std::move(handle)), nullptr,
      std::weak_ptr<ListenerState>());
  if (!storage_->RegisterOperation(op)) {
    return result_future;
  }

  auto completion = ^(FIRStorageListResult* _Nullable result,
                      NSError* _Nullable error) {
    CompleteIosOperation(
        op, [result, error](StorageInternal* storage_ptr,
                            ReferenceCountedFutureImpl* impl_ptr,
                            StorageFutureHandle& local_handle,
                            FIRStorageObservableTask* /*task*/) {
          Error error_code = NSErrorToErrorCode(error);
          const char* error_string = GetErrorMessage(error_code);
          auto* h = std::get_if<SafeFutureHandle<StorageListResult>>(
              &local_handle);
          if (!h) return;
          if (error == nil && result != nil) {
            std::vector<StorageReference> prefixes;
            std::vector<StorageReference> items;
            NSString* next_page_token = result.pageToken;

            auto process_refs = [&](NSArray<FIRStorageReference*>* refs,
                                    std::vector<StorageReference>& out_vec) {
              for (FIRStorageReference* ref in refs) {
                out_vec.push_back(StorageReferenceInternal::Wrap(
                    new StorageReferenceInternal(
                        storage_ptr,
                        std::make_unique<FIRStorageReferencePointer>(ref))));
              }
            };
            process_refs(result.prefixes, prefixes);
            process_refs(result.items, items);

            auto* list_result_internal = new StorageListResultInternal(
                prefixes, items,
                next_page_token != nil && next_page_token.UTF8String != nullptr
                    ? std::string(next_page_token.UTF8String)
                    : std::string());
            StorageListResult list_result =
                StorageListResultInternal::AsStorageListResult(
                    list_result_internal);
            impl_ptr->Complete<StorageListResult>(
                *h, error_code, error_string,
                [&list_result](StorageListResult* data) {
                  *data = std::move(list_result);
                });
          } else {
            impl_ptr->CompleteWithResult(*h, error_code, error_string,
                                         StorageListResult());
          }
        });
  };

  FIRStorageReference* my_impl = impl();
  NSString* page_token_ns = page_token ? @(page_token) : nil;

  util::DispatchAsyncSafeMainQueue(^() {
    auto main_guard = LifetimeGate<StorageInternal>::TryEnter(op->storage_gate);
    if (!main_guard) {
      return;
    }
    if (page_token_ns != nil) {
      [my_impl listWithMaxResults:max_results_per_page
                        pageToken:page_token_ns
                       completion:completion];
    } else {
      [my_impl listWithMaxResults:max_results_per_page completion:completion];
    }
  });

  return result_future;
}

Future<StorageListResult> StorageReferenceInternal::ListLastResult() {
  return static_cast<const Future<StorageListResult>&>(
      future()->LastResult(kStorageReferenceFnList));
}

ReferenceCountedFutureImpl* StorageReferenceInternal::future() {
  return storage_ ? storage_->future_manager().GetFutureApi(this) : nullptr;
}

}  // namespace internal
}  // namespace storage
}  // namespace firebase
