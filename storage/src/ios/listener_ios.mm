// Copyright 2018 Google LLC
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

#include "storage/src/ios/listener_ios.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

#import "FirebaseStorage-Swift.h"

#include "storage/src/include/firebase/storage/controller.h"
#include "storage/src/ios/controller_ios.h"
#include "storage/src/ios/ios_operation_state.h"

namespace firebase {
namespace storage {
namespace internal {

namespace {

void RemoveObserverAttachment(ListenerState::ObserverAttachment& attachment) {
  FIRStorageObservableTask* task =
      attachment.task ? attachment.task->get() : nil;
  if (task != nil) {
    if (attachment.pause_handle && attachment.pause_handle->get() != nil) {
      [task removeObserverWithHandle:attachment.pause_handle->get()];
    }
    if (attachment.progress_handle && attachment.progress_handle->get() != nil) {
      [task removeObserverWithHandle:attachment.progress_handle->get()];
    }
  }
  attachment.pause_handle.reset();
  attachment.progress_handle.reset();
  attachment.task.reset();
}

}  // namespace

ListenerInternal::ListenerInternal(Listener* _Nonnull listener)
    : state_(std::make_shared<ListenerState>(listener)) {}

ListenerInternal::~ListenerInternal() {
  state_->gate->BeginShutdown();
  std::unordered_map<uint64_t, ListenerState::ObserverAttachment> to_detach;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->detached = true;
    to_detach.swap(state_->attachments);
  }
  // Remove all observer handles and break ARC cycles outside state_->mutex.
  for (auto& entry : to_detach) {
    RemoveObserverAttachment(entry.second);
  }
  to_detach.clear();
  state_->gate->WaitForOtherThreadsAndClear();
}

void AttachListenerTask(const std::weak_ptr<ListenerState>& listener_weak,
                        const std::shared_ptr<IosOperationState>& op,
                        FIRStorageObservableTask* _Nonnull task) {
  auto ls = listener_weak.lock();
  if (!ls || !op || task == nil) return;

  const uint64_t op_id = op->operation_id;
  {
    std::lock_guard<std::mutex> lock(ls->mutex);
    if (ls->detached || op->completed.load(std::memory_order_acquire)) {
      return;
    }
    // Insert a placeholder entry so synchronous progress delivery during
    // observeStatus: can debounce cleanly and concurrent DetachOperation can
    // erase it to signal abort.
    ls->attachments[op_id] = ListenerState::ObserverAttachment{};
  }

  std::shared_ptr<ControllerState> ctrl_state = op->controller_state;
  FIRStorageVoidSnapshot pause_handler = ^(FIRStorageTaskSnapshot* snapshot) {
    (void)snapshot;
    auto state = listener_weak.lock();
    if (!state) return;
    auto guard = LifetimeGate<Listener>::TryEnter(state->gate);
    if (!guard) return;
    Controller controller = ControllerInternal::Wrap(ctrl_state);
    guard.get()->OnPaused(&controller);
    // Never dereference guard.get() after invoking user callback.
  };

  FIRStorageVoidSnapshot progress_handler = ^(FIRStorageTaskSnapshot* snapshot) {
    NSProgress* progress = snapshot.progress;
    if (progress == nil || progress.totalUnitCount == 0) return;
    auto state = listener_weak.lock();
    if (!state) return;
    auto guard = LifetimeGate<Listener>::TryEnter(state->gate);
    if (!guard) return;

    const int64_t completed_units = progress.completedUnitCount;
    bool should_notify = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      auto it = state->attachments.find(op_id);
      if (!state->detached && it != state->attachments.end() &&
          it->second.previous_progress_count != completed_units) {
        it->second.previous_progress_count = completed_units;
        should_notify = true;
      }
    }
    if (should_notify) {
      Controller controller = ControllerInternal::Wrap(ctrl_state);
      guard.get()->OnProgress(&controller);
    }
    // Never dereference guard.get() after invoking user callback.
  };

  // Call observeStatus: strictly outside ls->mutex.
  FIRStorageHandle pause_handle =
      [task observeStatus:FIRStorageTaskStatusPause handler:pause_handler];
  FIRStorageHandle progress_handle =
      [task observeStatus:FIRStorageTaskStatusProgress handler:progress_handler];

  bool should_remove = false;
  {
    std::lock_guard<std::mutex> lock(ls->mutex);
    auto it = ls->attachments.find(op_id);
    if (ls->detached || op->completed.load(std::memory_order_acquire) ||
        it == ls->attachments.end()) {
      if (it != ls->attachments.end()) {
        ls->attachments.erase(it);
      }
      should_remove = true;
    } else {
      it->second.task = std::make_unique<FIRStorageObservableTaskPointer>(task);
      it->second.pause_handle =
          std::make_unique<FIRStorageHandlePointer>(pause_handle);
      it->second.progress_handle =
          std::make_unique<FIRStorageHandlePointer>(progress_handle);
    }
  }

  if (should_remove) {
    if (pause_handle != nil) {
      [task removeObserverWithHandle:pause_handle];
    }
    if (progress_handle != nil) {
      [task removeObserverWithHandle:progress_handle];
    }
  }
}

void DetachListenerOperation(const std::weak_ptr<ListenerState>& listener_weak,
                             uint64_t operation_id) {
  auto ls = listener_weak.lock();
  if (!ls) return;

  ListenerState::ObserverAttachment detached_attachment;
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(ls->mutex);
    auto it = ls->attachments.find(operation_id);
    if (it != ls->attachments.end()) {
      detached_attachment = std::move(it->second);
      ls->attachments.erase(it);
      found = true;
    }
  }
  if (found) {
    RemoveObserverAttachment(detached_attachment);
  }
}

}  // namespace internal
}  // namespace storage
}  // namespace firebase
