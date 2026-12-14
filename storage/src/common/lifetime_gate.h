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

#ifndef FIREBASE_STORAGE_SRC_COMMON_LIFETIME_GATE_H_
#define FIREBASE_STORAGE_SRC_COMMON_LIFETIME_GATE_H_

#include <algorithm>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace firebase {
namespace storage {
namespace internal {

// Synchronizes asynchronous accesses to a raw owner pointer T* against owner
// teardown while supporting nested re-entry and self-thread teardown.
//
// Callers must never dereference ScopedAccess::get() after invoking a user
// callback (such as Future::Complete, Listener::OnProgress, or
// Listener::OnPaused), because the callback may destroy the owner re-entrantly
// on the same thread.
template <typename T>
class LifetimeGate {
 public:
  explicit LifetimeGate(T* target) : target_(target) {}

  class ScopedAccess {
   public:
    ScopedAccess() = default;
    ScopedAccess(std::shared_ptr<LifetimeGate<T>> gate, T* target)
        : gate_(std::move(gate)), target_(target) {}

    ~ScopedAccess() { Reset(); }

    ScopedAccess(ScopedAccess&& other) noexcept
        : gate_(std::move(other.gate_)),
          target_(std::exchange(other.target_, nullptr)) {}

    ScopedAccess& operator=(ScopedAccess&& other) noexcept {
      if (this != &other) {
        Reset();
        gate_ = std::move(other.gate_);
        target_ = std::exchange(other.target_, nullptr);
      }
      return *this;
    }

    ScopedAccess(const ScopedAccess&) = delete;
    ScopedAccess& operator=(const ScopedAccess&) = delete;

    T* get() const { return target_; }
    explicit operator bool() const { return target_ != nullptr; }

    void Reset() {
      if (gate_) {
        std::shared_ptr<LifetimeGate<T>> gate = std::move(gate_);
        target_ = nullptr;
        gate->ExitScope();
      }
    }

   private:
    std::shared_ptr<LifetimeGate<T>> gate_;
    T* target_ = nullptr;
  };

  static ScopedAccess TryEnter(const std::shared_ptr<LifetimeGate<T>>& gate) {
    if (!gate) return {};
    std::lock_guard<std::mutex> lock(gate->mutex_);
    if (gate->shutting_down_ || gate->target_ == nullptr) return {};
    gate->active_threads_.push_back(std::this_thread::get_id());
    return ScopedAccess(gate, gate->target_);
  }

  // Marks shutdown started. Returns true on the first call, false thereafter.
  bool BeginShutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    return !std::exchange(shutting_down_, true);
  }

  // Blocks until every thread other than the calling thread exits ScopedAccess,
  // then clears target_.
  void WaitForOtherThreadsAndClear() {
    const std::thread::id self = std::this_thread::get_id();
    std::unique_lock<std::mutex> lock(mutex_);
    shutting_down_ = true;
    cv_.wait(lock, [this, self] {
      return std::all_of(active_threads_.begin(), active_threads_.end(),
                         [self](std::thread::id id) { return id == self; });
    });
    target_ = nullptr;
  }

  bool IsShuttingDown() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return shutting_down_;
  }

 private:
  void ExitScope() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find(active_threads_.begin(), active_threads_.end(),
                        std::this_thread::get_id());
    if (it != active_threads_.end()) {
      *it = active_threads_.back();
      active_threads_.pop_back();
    }
    if (shutting_down_) {
      cv_.notify_all();
    }
  }

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  T* target_ = nullptr;
  bool shutting_down_ = false;
  std::vector<std::thread::id> active_threads_;
};

}  // namespace internal
}  // namespace storage
}  // namespace firebase

#endif  // FIREBASE_STORAGE_SRC_COMMON_LIFETIME_GATE_H_
