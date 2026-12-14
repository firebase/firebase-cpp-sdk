/*
 * Copyright 2017 Google LLC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "app/rest/controller_curl.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>

#include "app/rest/transport_curl.h"

namespace firebase {
namespace rest {
namespace internal {

namespace {

void UpdateMaxAtomic(std::atomic<int64_t>& target, int64_t value) {
  // Curl reports -1 when the transfer is starting, unknown, or complete.
  if (value <= 0) {
    return;
  }
  int64_t current = target.load(std::memory_order_relaxed);
  while (value > current && !target.compare_exchange_weak(
                                current, value, std::memory_order_relaxed,
                                std::memory_order_relaxed)) {
  }
}

}  // namespace

void ControllerState::UpdateBytesTransferred(int64_t value) {
  UpdateMaxAtomic(bytes_transferred, value);
}

void ControllerState::UpdateTransferSize(int64_t value) {
  UpdateMaxAtomic(transfer_size, value);
}

}  // namespace internal

ControllerCurl::ControllerCurl(TransportCurl* transport,
                               std::shared_ptr<internal::ControllerState> state)
    : transport_(transport), state_(std::move(state)) {}

ControllerCurl::ControllerCurl(ControllerCurl&& other) noexcept
    : transport_(other.transport_), state_(std::move(other.state_)) {
  other.transport_ = nullptr;
  other.state_.reset();
}

ControllerCurl& ControllerCurl::operator=(ControllerCurl&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  transport_ = other.transport_;
  state_ = std::move(other.state_);
  other.transport_ = nullptr;
  other.state_.reset();
  return *this;
}

bool ControllerCurl::Pause() {
  if (!state_ || !transport_) {
    return false;
  }
  if (!state_->transferring.load(std::memory_order_acquire)) {
    return false;
  }
  if (state_->is_paused.exchange(true, std::memory_order_acq_rel)) {
    return false;
  }
  transport_->PauseRequest(state_->transfer_id);
  return true;
}

bool ControllerCurl::Resume() {
  if (!state_ || !transport_) {
    return false;
  }
  if (!state_->transferring.load(std::memory_order_acquire)) {
    return false;
  }
  if (!state_->is_paused.exchange(false, std::memory_order_acq_rel)) {
    return false;
  }
  transport_->ResumeRequest(state_->transfer_id);
  return true;
}

bool ControllerCurl::IsPaused() {
  return state_ && state_->transferring.load(std::memory_order_acquire) &&
         state_->is_paused.load(std::memory_order_acquire);
}

bool ControllerCurl::Cancel() {
  if (!state_ || !transport_) {
    return false;
  }
  state_->is_paused.store(false, std::memory_order_release);
  if (state_->transferring.exchange(false, std::memory_order_acq_rel)) {
    transport_->CancelRequest(state_->transfer_id);
    return true;
  }
  return false;
}

float ControllerCurl::Progress() {
  int64_t size = TransferSize();
  if (size <= 0) {
    return 0.0f;
  }
  return static_cast<float>(BytesTransferred()) / static_cast<float>(size);
}

int64_t ControllerCurl::TransferSize() {
  return state_ ? state_->transfer_size.load(std::memory_order_relaxed) : 0;
}

int64_t ControllerCurl::BytesTransferred() {
  return state_ ? state_->bytes_transferred.load(std::memory_order_relaxed) : 0;
}

}  // namespace rest
}  // namespace firebase
