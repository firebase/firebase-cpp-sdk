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

#include "storage/src/ios/controller_ios.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

#import "FirebaseStorage-Swift.h"

#include "app/src/util_ios.h"
#include "storage/src/ios/ios_operation_state.h"

namespace firebase {
namespace storage {
namespace internal {

ControllerAttachActions AttachControllerTask(
    const std::shared_ptr<ControllerState>& state,
    FIRStorageObservableTask* _Nonnull task) {
  ControllerAttachActions actions;
  if (!state || task == nil) return actions;

  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->completed) {
    actions.apply_cancel = state->pending_cancel;
    state->pending_pause = false;
    state->pending_valid = false;
  } else if (state->pending_cancel) {
    actions.apply_cancel = true;
    state->pending_pause = false;
    state->pending_valid = false;
  } else {
    state->task_impl = std::make_unique<FIRStorageObservableTaskPointer>(task);
    state->pending_valid = false;
    actions.apply_pause = state->pending_pause;
    state->pending_pause = false;
  }
  return actions;
}

void CompleteControllerState(const std::shared_ptr<ControllerState>& state,
                             bool has_progress, int64_t bytes_transferred,
                             int64_t total_byte_count) {
  if (!state) return;
  std::unique_ptr<FIRStorageObservableTaskPointer> task_to_release;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (has_progress) {
      if (bytes_transferred >= 0) {
        state->cached_bytes_transferred = bytes_transferred;
      }
      if (total_byte_count >= 0) {
        state->cached_total_byte_count = total_byte_count;
      }
    }
    state->completed = true;
    state->pending_valid = false;
    state->pending_pause = false;
    state->operation.reset();
    task_to_release = std::move(state->task_impl);
  }
  // Release strong ARC task reference outside state->mutex.
  task_to_release.reset();
}

ControllerInternal::ControllerInternal()
    : state_(std::make_shared<ControllerState>(
          std::weak_ptr<LifetimeGate<StorageInternal>>(), nil,
          /*initial_pending_valid=*/false)) {}

ControllerInternal::ControllerInternal(std::shared_ptr<ControllerState> state)
    : state_(state ? std::move(state)
                   : std::make_shared<ControllerState>(
                         std::weak_ptr<LifetimeGate<StorageInternal>>(), nil,
                         /*initial_pending_valid=*/false)) {}

ControllerInternal::ControllerInternal(const ControllerInternal& other)
    : state_(other.state_) {}

ControllerInternal& ControllerInternal::operator=(const ControllerInternal& other) {
  if (this != &other) {
    state_ = other.state_;
  }
  return *this;
}

ControllerInternal::~ControllerInternal() = default;

Controller ControllerInternal::Wrap(std::shared_ptr<ControllerState> state) {
  return Controller(new ControllerInternal(std::move(state)));
}

void ControllerInternal::Bind(Controller* _Nullable controller_out,
                              std::shared_ptr<ControllerState> state) {
  if (controller_out != nullptr && controller_out->internal_ != nullptr) {
    controller_out->internal_->state_ = std::move(state);
  }
}

bool ControllerInternal::Pause() {
  FIRStorageObservableTask* task = nil;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->completed || state_->pending_cancel) return false;
    if (state_->task_impl && state_->task_impl->get() != nil) {
      task = state_->task_impl->get();
    } else if (state_->pending_valid) {
      state_->pending_pause = true;
      return true;
    } else {
      return false;
    }
  }
  if (!TaskSupportsSelector(task, @selector(pause))) {
    return false;
  }
  util::DispatchAsyncSafeMainQueue(^() {
    PauseTaskIfSupported(task);
  });
  return true;
}

bool ControllerInternal::Resume() {
  FIRStorageObservableTask* task = nil;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->completed || state_->pending_cancel) return false;
    if (state_->task_impl && state_->task_impl->get() != nil) {
      task = state_->task_impl->get();
    } else if (state_->pending_valid) {
      bool was_paused = state_->pending_pause;
      state_->pending_pause = false;
      return was_paused;
    } else {
      return false;
    }
  }
  if (!TaskSupportsSelector(task, @selector(resume))) {
    return false;
  }
  util::DispatchAsyncSafeMainQueue(^() {
    ResumeTaskIfSupported(task);
  });
  return true;
}

bool ControllerInternal::Cancel() {
  FIRStorageObservableTask* task = nil;
  std::weak_ptr<IosOperationState> op_weak;
  bool pre_start_cancel = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->completed || state_->pending_cancel) return false;
    op_weak = state_->operation;
    if (state_->task_impl && state_->task_impl->get() != nil) {
      task = state_->task_impl->get();
      state_->pending_cancel = true;
      state_->pending_pause = false;
      state_->pending_valid = false;
    } else if (state_->pending_valid) {
      state_->pending_cancel = true;
      state_->pending_pause = false;
      state_->pending_valid = false;
      pre_start_cancel = true;
    } else {
      return false;
    }
  }

  // Mark operation cancelled outside state_->mutex (maintaining flat leaf lock order).
  if (auto op = op_weak.lock()) {
    std::lock_guard<std::mutex> op_lock(op->mutex);
    op->cancelled = true;
  }

  if (pre_start_cancel) {
    return true;
  }
  if (!TaskSupportsSelector(task, @selector(cancel))) {
    return false;
  }
  util::DispatchAsyncSafeMainQueue(^() {
    CancelTaskIfSupported(task);
  });
  return true;
}

bool ControllerInternal::is_paused() const {
  FIRStorageObservableTask* task = nil;
  bool pending_pause = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->completed || state_->pending_cancel) return false;
    if (state_->task_impl && state_->task_impl->get() != nil) {
      task = state_->task_impl->get();
    } else {
      pending_pause = state_->pending_pause;
    }
  }
  if (task != nil) {
    return task.snapshot.status == FIRStorageTaskStatusPause;
  }
  return pending_pause;
}

int64_t ControllerInternal::bytes_transferred() const {
  FIRStorageObservableTask* task = nil;
  int64_t cached = 0;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    cached = state_->cached_bytes_transferred;
    if (state_->task_impl && state_->task_impl->get() != nil) {
      task = state_->task_impl->get();
    }
  }
  if (task != nil) {
    NSProgress* progress = task.snapshot.progress;
    if (progress != nil) {
      return progress.completedUnitCount;
    }
  }
  return cached;
}

int64_t ControllerInternal::total_byte_count() const {
  FIRStorageObservableTask* task = nil;
  int64_t cached = -1;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    cached = state_->cached_total_byte_count;
    if (state_->task_impl && state_->task_impl->get() != nil) {
      task = state_->task_impl->get();
    }
  }
  if (task != nil) {
    NSProgress* progress = task.snapshot.progress;
    if (progress != nil) {
      return progress.totalUnitCount;
    }
  }
  return cached;
}

StorageReference ControllerInternal::GetReference() const {
  std::weak_ptr<LifetimeGate<StorageInternal>> gate_weak;
  FIRStorageReference* ref_impl = nil;
  FIRStorageObservableTask* task = nil;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    gate_weak = state_->storage_gate;
    if (state_->reference_impl && state_->reference_impl->get() != nil) {
      ref_impl = state_->reference_impl->get();
    }
    if (state_->task_impl && state_->task_impl->get() != nil) {
      task = state_->task_impl->get();
    }
  }
  auto guard = LifetimeGate<StorageInternal>::TryEnter(gate_weak.lock());
  if (!guard) {
    return StorageReference(nullptr);
  }
  if (ref_impl == nil && task != nil) {
    FIRStorageTaskSnapshot* snapshot = task.snapshot;
    if (snapshot != nil) {
      ref_impl = snapshot.reference;
    }
  }
  if (ref_impl == nil) {
    return StorageReference(nullptr);
  }
  // Construct StorageReference while `guard` keeps LifetimeGate open so
  // RegisterForCleanup completes before StorageInternal::Shutdown() can
  // proceed.
  return StorageReference(new StorageReferenceInternal(
      guard.get(), std::make_unique<FIRStorageReferencePointer>(ref_impl)));
}

bool ControllerInternal::is_valid() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->completed || state_->pending_cancel) return false;
  return state_->pending_valid ||
         (state_->task_impl && state_->task_impl->get() != nil);
}

}  // namespace internal
}  // namespace storage
}  // namespace firebase
