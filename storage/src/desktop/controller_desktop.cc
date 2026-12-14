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

#include "storage/src/desktop/controller_desktop.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

#include "storage/src/common/lifetime_gate.h"
#include "storage/src/desktop/desktop_operation.h"
#include "storage/src/desktop/storage_desktop.h"
#include "storage/src/desktop/storage_reference_desktop.h"

namespace firebase {
namespace storage {
namespace internal {

ControllerInternal::ControllerInternal()
    : state_(std::make_shared<ControllerState>(
          std::weak_ptr<LifetimeGate<StorageInternal>>(), StoragePath(),
          /*initial_valid=*/false)) {}

ControllerInternal::ControllerInternal(std::shared_ptr<ControllerState> state)
    : state_(state ? std::move(state)
                   : std::make_shared<ControllerState>(
                         std::weak_ptr<LifetimeGate<StorageInternal>>(),
                         StoragePath(), /*initial_valid=*/false)) {}

ControllerInternal::~ControllerInternal() = default;

ControllerInternal::ControllerInternal(const ControllerInternal& other)
    : state_(other.state_) {}

ControllerInternal& ControllerInternal::operator=(
    const ControllerInternal& other) {
  if (this != &other) {
    state_ = other.state_;
  }
  return *this;
}

Controller ControllerInternal::Wrap(std::shared_ptr<ControllerState> state) {
  return Controller(new ControllerInternal(std::move(state)));
}

void ControllerInternal::Bind(Controller* controller_out,
                              std::shared_ptr<ControllerState> state) {
  if (controller_out != nullptr && controller_out->internal_ != nullptr) {
    controller_out->internal_->state_ = std::move(state);
  }
}

bool ControllerInternal::Pause() {
  std::shared_ptr<DesktopOperation> op;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    op = state_->operation.lock();
  }
  return op ? op->Pause() : false;
}

bool ControllerInternal::Resume() {
  std::shared_ptr<DesktopOperation> op;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    op = state_->operation.lock();
  }
  return op ? op->Resume() : false;
}

bool ControllerInternal::Cancel() {
  std::shared_ptr<DesktopOperation> op;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    op = state_->operation.lock();
  }
  return op ? op->Cancel() : false;
}

bool ControllerInternal::is_paused() const {
  std::shared_ptr<DesktopOperation> op;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    op = state_->operation.lock();
  }
  return op ? op->is_paused() : false;
}

int64_t ControllerInternal::bytes_transferred() const {
  std::shared_ptr<DesktopOperation> op;
  int64_t cached = 0;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    op = state_->operation.lock();
    cached = state_->cached_bytes_transferred;
  }
  return op ? op->bytes_transferred() : cached;
}

int64_t ControllerInternal::total_byte_count() const {
  std::shared_ptr<DesktopOperation> op;
  int64_t cached = -1;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    op = state_->operation.lock();
    cached = state_->cached_total_byte_count;
  }
  return op ? op->total_byte_count() : cached;
}

StorageReference ControllerInternal::GetReference() const {
  std::weak_ptr<LifetimeGate<StorageInternal>> gate_weak;
  StoragePath path;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    gate_weak = state_->storage_gate;
    path = state_->path;
  }
  if (!path.IsValid()) return StorageReference(nullptr);
  auto guard = LifetimeGate<StorageInternal>::TryEnter(gate_weak.lock());
  if (!guard) return StorageReference(nullptr);
  // Construct StorageReference while `guard` keeps LifetimeGate open so
  // RegisterForCleanup completes before StorageInternal::Shutdown() can
  // proceed.
  return StorageReference(new StorageReferenceInternal(path, guard.get()));
}

bool ControllerInternal::is_valid() const {
  std::shared_ptr<DesktopOperation> op;
  bool valid = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    valid = state_->valid;
    op = state_->operation.lock();
  }
  return valid && op && op->is_valid_for_controller();
}

}  // namespace internal
}  // namespace storage
}  // namespace firebase
