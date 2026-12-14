/*
 * Copyright 2026 Google LLC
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

#include "app/rest/completion_dispatcher.h"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "app/src/no_destructor.h"

namespace firebase {
namespace rest {
namespace internal {

namespace {

struct ActiveWorkerRegistry {
  std::mutex mutex;
  std::condition_variable cv;
  int active_workers = 0;
};

ActiveWorkerRegistry& GetActiveWorkerRegistry() {
  static firebase::internal::NoDestructor<ActiveWorkerRegistry> registry;
  return *registry;
}

void OnWorkerStarted() {
  ActiveWorkerRegistry& reg = GetActiveWorkerRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  ++reg.active_workers;
}

void OnWorkerExited() {
  ActiveWorkerRegistry& reg = GetActiveWorkerRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  if (reg.active_workers > 0) {
    --reg.active_workers;
  }
  if (reg.active_workers == 0) {
    reg.cv.notify_all();
  }
}

}  // namespace

CompletionDispatcher::CompletionDispatcher(
    std::shared_ptr<CurlGlobalGuard> curl_global_guard)
    : state_(std::make_shared<State>(std::move(curl_global_guard))) {}

CompletionDispatcher::~CompletionDispatcher() { Shutdown(); }

bool CompletionDispatcher::Enqueue(std::function<void()> task) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->shutting_down) {
      return false;
    }
    if (!task) {
      return true;
    }
    if (!state_->worker_started) {
      OnWorkerStarted();
      state_->worker = std::thread(&CompletionDispatcher::WorkerLoop, state_);
      state_->worker_id = state_->worker.get_id();
      state_->worker_started = true;
    }
    state_->queue.push_back(std::move(task));
  }
  state_->cv.notify_one();
  return true;
}

PumpResult CompletionDispatcher::TryPumpIfOnWorkerThread(
    std::chrono::milliseconds timeout) {
  std::function<void()> task;
  {
    std::unique_lock<std::mutex> lock(state_->mutex);
    if (!state_->worker_started ||
        state_->worker_id != std::this_thread::get_id()) {
      return PumpResult::kNotOnWorkerThread;
    }
    if (state_->queue.empty() && timeout.count() > 0) {
      state_->cv.wait_for(lock, timeout, [this]() {
        return !state_->queue.empty() || state_->shutting_down;
      });
    }
    if (state_->queue.empty()) {
      return PumpResult::kTimedOutOrEmpty;
    }
    task = std::move(state_->queue.front());
    state_->queue.pop_front();
  }
  // Execute and destroy `task` strictly outside `state_->mutex` so capture
  // destructors cannot invert the dispatcher lock.
  if (task) {
    task();
  }
  task = nullptr;
  return PumpResult::kExecutedTask;
}

void CompletionDispatcher::Shutdown() {
  std::thread local_worker;
  bool on_worker = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->shutting_down = true;
    on_worker = state_->worker_started &&
                (state_->worker_id == std::this_thread::get_id());
    local_worker = std::move(state_->worker);
  }
  state_->cv.notify_all();

  if (on_worker) {
    DrainQueueOnCurrentThread(*state_);
    if (local_worker.joinable()) {
      local_worker.detach();
    }
  } else if (local_worker.joinable()) {
    local_worker.join();
  }
}

void CompletionDispatcher::WorkerLoop(std::shared_ptr<State> state) {
  struct WorkerExitGuard {
    ~WorkerExitGuard() { OnWorkerExited(); }
  };
  WorkerExitGuard exit_guard;

  // Move `state` into an inner scope so State and its CurlGlobalGuard drop
  // strictly before OnWorkerExited() signals WaitForCompletionWorkersIdle.
  {
    std::shared_ptr<State> local_state = std::move(state);
    while (true) {
      std::function<void()> task;
      {
        std::unique_lock<std::mutex> lock(local_state->mutex);
        local_state->cv.wait(lock, [&local_state]() {
          return !local_state->queue.empty() || local_state->shutting_down;
        });
        if (local_state->queue.empty()) {
          break;
        }
        task = std::move(local_state->queue.front());
        local_state->queue.pop_front();
      }
      // Run and destroy `task` strictly outside `local_state->mutex`.
      if (task) {
        task();
      }
      task = nullptr;
    }
  }
}

void CompletionDispatcher::DrainQueueOnCurrentThread(State& state) {
  while (true) {
    std::function<void()> task;
    {
      std::lock_guard<std::mutex> lock(state.mutex);
      if (state.queue.empty()) {
        break;
      }
      task = std::move(state.queue.front());
      state.queue.pop_front();
    }
    // Run and destroy `task` strictly outside `state.mutex`.
    if (task) {
      task();
    }
    task = nullptr;
  }
}

bool WaitForCompletionWorkersIdleForTesting(std::chrono::milliseconds timeout) {
  ActiveWorkerRegistry& reg = GetActiveWorkerRegistry();
  std::unique_lock<std::mutex> lock(reg.mutex);
  return reg.cv.wait_for(lock, timeout,
                         [&reg]() { return reg.active_workers == 0; });
}

}  // namespace internal
}  // namespace rest
}  // namespace firebase
