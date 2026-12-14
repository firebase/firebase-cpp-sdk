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

#ifndef FIREBASE_APP_REST_COMPLETION_DISPATCHER_H_
#define FIREBASE_APP_REST_COMPLETION_DISPATCHER_H_

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace firebase {
namespace rest {
namespace internal {

// Defined in transport_curl.cc; holds a curl::AcquireCurlGlobal() reference so
// libcurl global state remains valid until the completion worker exits.
struct CurlGlobalGuard;

enum class PumpResult {
  kNotOnWorkerThread,
  kExecutedTask,
  kTimedOutOrEmpty,
};

// Executes asynchronous REST completions in strict FIFO order on a single
// lazily-started dedicated worker thread.
class CompletionDispatcher {
 public:
  explicit CompletionDispatcher(
      std::shared_ptr<CurlGlobalGuard> curl_global_guard = nullptr);
  ~CompletionDispatcher();

  CompletionDispatcher(const CompletionDispatcher&) = delete;
  CompletionDispatcher& operator=(const CompletionDispatcher&) = delete;

  // Enqueues a completion task for FIFO execution. Returns false once
  // Shutdown() has begun.
  bool Enqueue(std::function<void()> task);

  // If called on the worker thread, waits up to `timeout` and executes one
  // queued task so re-entrant teardown cannot starve peer completions.
  PumpResult TryPumpIfOnWorkerThread(std::chrono::milliseconds timeout);

  // Stops accepting tasks, drains queued tasks, and joins on non-worker
  // threads (or drains synchronously and self-detaches on the worker thread).
  void Shutdown();

 private:
  struct State {
    explicit State(std::shared_ptr<CurlGlobalGuard> guard)
        : curl_global_guard(std::move(guard)) {}

    std::shared_ptr<CurlGlobalGuard> curl_global_guard;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::function<void()>> queue;
    std::thread worker;
    std::thread::id worker_id;
    bool worker_started = false;
    bool shutting_down = false;
  };

  static void WorkerLoop(std::shared_ptr<State> state);
  static void DrainQueueOnCurrentThread(State& state);

  std::shared_ptr<State> state_;
};

// Test-only barrier: waits until all CompletionDispatcher worker threads
// (including self-detached workers unwinding after re-entrant Shutdown()) have
// exited and dropped their State/CurlGlobalGuard references.
bool WaitForCompletionWorkersIdleForTesting(std::chrono::milliseconds timeout);

}  // namespace internal
}  // namespace rest
}  // namespace firebase

#endif  // FIREBASE_APP_REST_COMPLETION_DISPATCHER_H_
