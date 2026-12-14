// Copyright 2026 Google LLC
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

#ifndef FIREBASE_STORAGE_SRC_IOS_IOS_OPERATION_STATE_H_
#define FIREBASE_STORAGE_SRC_IOS_IOS_OPERATION_STATE_H_

#ifndef __OBJC__
#error "ios_operation_state.h must only be included from Objective-C++ (.mm) files."
#endif

#import <Foundation/Foundation.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "app/src/reference_counted_future_impl.h"
#include "app/src/util_ios.h"
#include "storage/src/common/lifetime_gate.h"
#include "storage/src/common/storage_future_handle.h"
#include "storage/src/include/firebase/storage/listener.h"
#include "storage/src/ios/storage_ios.h"
#include "storage/src/ios/storage_reference_ios.h"

namespace firebase {
namespace storage {
namespace internal {

OBJ_C_PTR_WRAPPER(NSString);
typedef NSStringPointer FIRStorageHandlePointer;

struct ControllerState;
struct ListenerState;

struct IosOperationState {
  IosOperationState(uint64_t id,
                    std::shared_ptr<LifetimeGate<StorageInternal>> gate,
                    ReferenceCountedFutureImpl* _Nullable impl,
                    StorageFutureHandle h,
                    std::shared_ptr<ControllerState> ctrl,
                    std::weak_ptr<ListenerState> listener)
      : operation_id(id),
        storage_gate(std::move(gate)),
        controller_state(std::move(ctrl)),
        listener_weak(std::move(listener)),
        future_impl(impl),
        handle(std::move(h)) {}

  const uint64_t operation_id;
  const std::shared_ptr<LifetimeGate<StorageInternal>> storage_gate;
  const std::shared_ptr<ControllerState> controller_state;  // Null for non-transfer ops.
  const std::weak_ptr<ListenerState> listener_weak;
  std::mutex mutex;
  ReferenceCountedFutureImpl* _Nullable future_impl = nullptr;
  StorageFutureHandle handle;
  std::unique_ptr<FIRStorageObservableTaskPointer> task;  // Strong ARC ref while active.
  bool started = false;
  bool cancelled = false;
  std::atomic<bool> completed{false};
};

struct ControllerState {
  ControllerState(std::weak_ptr<LifetimeGate<StorageInternal>> gate,
                  FIRStorageReference* _Nullable ref_impl, bool initial_pending_valid)
      : storage_gate(std::move(gate)),
        reference_impl(ref_impl != nil
                           ? std::make_unique<FIRStorageReferencePointer>(ref_impl)
                           : nullptr),
        pending_valid(initial_pending_valid) {}

  std::mutex mutex;
  std::weak_ptr<LifetimeGate<StorageInternal>> storage_gate;
  std::weak_ptr<IosOperationState> operation;
  std::unique_ptr<FIRStorageReferencePointer> reference_impl;
  std::unique_ptr<FIRStorageObservableTaskPointer> task_impl;
  bool pending_valid = false;
  bool pending_cancel = false;
  bool pending_pause = false;
  bool completed = false;
  int64_t cached_bytes_transferred = 0;
  int64_t cached_total_byte_count = -1;
};

struct ListenerState {
  struct ObserverAttachment {
    std::unique_ptr<FIRStorageObservableTaskPointer> task;
    std::unique_ptr<FIRStorageHandlePointer> pause_handle;
    std::unique_ptr<FIRStorageHandlePointer> progress_handle;
    int64_t previous_progress_count = -1;
  };

  explicit ListenerState(Listener* _Nullable listener)
      : gate(std::make_shared<LifetimeGate<Listener>>(listener)) {}

  const std::shared_ptr<LifetimeGate<Listener>> gate;
  std::mutex mutex;
  bool detached = false;
  std::unordered_map<uint64_t, ObserverAttachment> attachments;
};

inline bool TaskSupportsSelector(FIRStorageObservableTask* _Nullable task, SEL selector) {
  return task != nil &&
         [task conformsToProtocol:@protocol(FIRStorageTaskManagement)] &&
         [task respondsToSelector:selector];
}

inline bool CancelTaskIfSupported(FIRStorageObservableTask* _Nullable task) {
  if (!TaskSupportsSelector(task, @selector(cancel))) {
    return false;
  }
  auto* managed = static_cast<FIRStorageObservableTask<FIRStorageTaskManagement>*>(task);
  [managed cancel];
  return true;
}

inline bool PauseTaskIfSupported(FIRStorageObservableTask* _Nullable task) {
  if (!TaskSupportsSelector(task, @selector(pause))) {
    return false;
  }
  auto* managed = static_cast<FIRStorageObservableTask<FIRStorageTaskManagement>*>(task);
  [managed pause];
  return true;
}

inline bool ResumeTaskIfSupported(FIRStorageObservableTask* _Nullable task) {
  if (!TaskSupportsSelector(task, @selector(resume))) {
    return false;
  }
  auto* managed = static_cast<FIRStorageObservableTask<FIRStorageTaskManagement>*>(task);
  [managed resume];
  return true;
}

struct ControllerAttachActions {
  bool apply_cancel = false;
  bool apply_pause = false;
};

// Attaches a started FIRStorageObservableTask to a ControllerState and returns
// any pending cancel/pause actions for the caller to execute outside locks
// (after listener observers are attached when not cancelled).
ControllerAttachActions AttachControllerTask(
    const std::shared_ptr<ControllerState>& state,
    FIRStorageObservableTask* _Nonnull task);

// Marks a ControllerState completed, caches final progress counts, and breaks
// its ARC retain reference to FIRStorageObservableTask outside locks.
void CompleteControllerState(const std::shared_ptr<ControllerState>& state,
                             bool has_progress, int64_t bytes_transferred,
                             int64_t total_byte_count);

// Attaches progress and pause observers to task for op outside locks.
void AttachListenerTask(const std::weak_ptr<ListenerState>& listener_weak,
                        const std::shared_ptr<IosOperationState>& op,
                        FIRStorageObservableTask* _Nonnull task);

// Removes observers for operation_id from ListenerState outside locks.
void DetachListenerOperation(const std::weak_ptr<ListenerState>& listener_weak,
                             uint64_t operation_id);

}  // namespace internal
}  // namespace storage
}  // namespace firebase

#endif  // FIREBASE_STORAGE_SRC_IOS_IOS_OPERATION_STATE_H_
