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

#include "database/src/desktop/core/event_registration.h"

#include <algorithm>
#include <mutex>
#include <thread>

namespace firebase {
namespace database {
namespace internal {

EventRegistration::~EventRegistration() {}

template <typename Fn>
void EventRegistration::RunGuardedCallback(Fn&& fn) {
  const std::thread::id self_tid = std::this_thread::get_id();
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (status_ == kRemoved) {
      return;
    }
    active_callback_threads_.push_back(self_tid);
  }

  struct CallbackExitGuard {
    EventRegistration* reg;
    std::thread::id tid;
    ~CallbackExitGuard() {
      std::lock_guard<std::mutex> lock(reg->state_mutex_);
      auto it = std::find(reg->active_callback_threads_.begin(),
                          reg->active_callback_threads_.end(), tid);
      if (it != reg->active_callback_threads_.end()) {
        reg->active_callback_threads_.erase(it);
      }
      reg->state_cv_.notify_all();
    }
  } exit_guard{this, self_tid};

  fn();
}

void EventRegistration::SafelyFireEvent(const Event& event) {
  RunGuardedCallback([this, &event]() { FireEvent(event); });
}

void EventRegistration::SafelyFireCancelEvent(Error error) {
  RunGuardedCallback([this, error]() { FireCancelEvent(error); });
}

void EventRegistration::MarkRemoved() {
  std::lock_guard<std::mutex> lock(state_mutex_);
  status_ = kRemoved;
}

bool EventRegistration::MarkRemovedAndHasAnyActiveCallback() {
  std::lock_guard<std::mutex> lock(state_mutex_);
  status_ = kRemoved;
  return !active_callback_threads_.empty();
}

bool EventRegistration::HasAnyActiveCallback() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return !active_callback_threads_.empty();
}

void EventRegistration::CancelAndWait() {
  const std::thread::id self_tid = std::this_thread::get_id();
  std::unique_lock<std::mutex> lock(state_mutex_);
  status_ = kRemoved;
  state_cv_.wait(lock, [this, self_tid]() {
    return std::none_of(
        active_callback_threads_.begin(), active_callback_threads_.end(),
        [self_tid](std::thread::id tid) { return tid != self_tid; });
  });
}

EventRegistration::Status EventRegistration::status() const {
  std::lock_guard<std::mutex> lock(state_mutex_);
  return status_;
}

bool EventRegistration::IsRemoved() const { return status() == kRemoved; }

}  // namespace internal
}  // namespace database
}  // namespace firebase
