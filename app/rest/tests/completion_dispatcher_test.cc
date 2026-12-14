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

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "gtest/gtest.h"

namespace firebase {
namespace rest {
namespace internal {
namespace {

class SyncEvent {
 public:
  void Signal() {
    std::lock_guard<std::mutex> lock(mutex_);
    signaled_ = true;
    cv_.notify_all();
  }

  bool WaitFor(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [this]() { return signaled_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool signaled_ = false;
};

TEST(CompletionDispatcherTest, SingleWorkerFifoExecution) {
  CompletionDispatcher dispatcher;
  constexpr int kTaskCount = 64;
  const std::thread::id caller_tid = std::this_thread::get_id();

  std::mutex results_mutex;
  std::vector<int> execution_order;
  std::vector<std::thread::id> worker_tids;
  execution_order.reserve(kTaskCount);
  worker_tids.reserve(kTaskCount);

  for (int i = 0; i < kTaskCount; ++i) {
    ASSERT_TRUE(dispatcher.Enqueue([&, i]() {
      std::lock_guard<std::mutex> lock(results_mutex);
      execution_order.push_back(i);
      worker_tids.push_back(std::this_thread::get_id());
    }));
  }

  dispatcher.Shutdown();

  ASSERT_EQ(execution_order.size(), static_cast<size_t>(kTaskCount));
  ASSERT_EQ(worker_tids.size(), static_cast<size_t>(kTaskCount));
  const std::thread::id first_worker_tid = worker_tids[0];
  EXPECT_NE(first_worker_tid, caller_tid);
  for (int i = 0; i < kTaskCount; ++i) {
    EXPECT_EQ(execution_order[i], i);
    EXPECT_EQ(worker_tids[i], first_worker_tid);
  }
}

TEST(CompletionDispatcherTest, ShutdownDrainsQueuedTasksAndRejectsNew) {
  CompletionDispatcher dispatcher;
  SyncEvent first_started;
  SyncEvent release_first;
  std::atomic<int> completed{0};

  ASSERT_TRUE(dispatcher.Enqueue([&]() {
    first_started.Signal();
    ASSERT_TRUE(release_first.WaitFor(std::chrono::seconds(5)));
    completed.fetch_add(1, std::memory_order_relaxed);
  }));
  ASSERT_TRUE(first_started.WaitFor(std::chrono::seconds(5)));

  constexpr int kQueuedTasks = 16;
  for (int i = 0; i < kQueuedTasks; ++i) {
    ASSERT_TRUE(dispatcher.Enqueue(
        [&]() { completed.fetch_add(1, std::memory_order_relaxed); }));
  }

  std::thread releaser([&]() {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
      if (!dispatcher.Enqueue([]() {})) {
        break;
      }
      std::this_thread::yield();
    }
    release_first.Signal();
  });

  dispatcher.Shutdown();
  releaser.join();

  EXPECT_EQ(completed.load(std::memory_order_relaxed), kQueuedTasks + 1);
  EXPECT_FALSE(dispatcher.Enqueue(
      [&]() { completed.fetch_add(100, std::memory_order_relaxed); }));
  EXPECT_EQ(completed.load(std::memory_order_relaxed), kQueuedTasks + 1);
}

TEST(CompletionDispatcherTest,
     ReentrantShutdownDrainsRemainingAndSelfDetaches) {
  struct GuardLifetimeProbe {
    GuardLifetimeProbe(std::atomic<bool>* destroyed_flag, SyncEvent* event)
        : destroyed(destroyed_flag), destroyed_event(event) {}
    GuardLifetimeProbe(const GuardLifetimeProbe&) = delete;
    GuardLifetimeProbe& operator=(const GuardLifetimeProbe&) = delete;
    ~GuardLifetimeProbe() {
      destroyed->store(true, std::memory_order_release);
      destroyed_event->Signal();
    }
    std::atomic<bool>* destroyed;
    SyncEvent* destroyed_event;
  };

  std::atomic<bool> guard_destroyed{false};
  SyncEvent guard_destroyed_event;
  auto probe = std::make_shared<GuardLifetimeProbe>(&guard_destroyed,
                                                    &guard_destroyed_event);
  // Aliasing shared_ptr shares ownership of `probe` through the incomplete
  // CurlGlobalGuard type without introducing an ODR conflict.
  std::shared_ptr<CurlGlobalGuard> guard_alias(probe, nullptr);
  probe.reset();

  auto dispatcher = std::make_unique<CompletionDispatcher>(guard_alias);
  guard_alias.reset();

  SyncEvent task1_started;
  SyncEvent release_task1;
  std::atomic<bool> task2_ran{false};
  std::atomic<bool> task3_ran{false};
  std::atomic<bool> guard_alive_during_unwind{false};
  std::atomic<bool> enqueue_after_shutdown_result{true};

  ASSERT_TRUE(dispatcher->Enqueue([&]() {
    task1_started.Signal();
    ASSERT_TRUE(release_task1.WaitFor(std::chrono::seconds(5)));

    // Trigger re-entrant Shutdown() and destroy the dispatcher while on the
    // worker thread itself.
    dispatcher->Shutdown();
    enqueue_after_shutdown_result.store(dispatcher->Enqueue([]() {}),
                                        std::memory_order_release);
    dispatcher.reset();

    // Queued tasks must have drained synchronously before Shutdown() returned,
    // while CurlGlobalGuard must remain alive until WorkerLoop() exits.
    EXPECT_TRUE(task2_ran.load(std::memory_order_acquire));
    EXPECT_TRUE(task3_ran.load(std::memory_order_acquire));
    guard_alive_during_unwind.store(
        !guard_destroyed.load(std::memory_order_acquire),
        std::memory_order_release);
  }));
  ASSERT_TRUE(task1_started.WaitFor(std::chrono::seconds(5)));

  ASSERT_TRUE(dispatcher->Enqueue(
      [&]() { task2_ran.store(true, std::memory_order_release); }));
  ASSERT_TRUE(dispatcher->Enqueue(
      [&]() { task3_ran.store(true, std::memory_order_release); }));

  release_task1.Signal();

  // Once WorkerLoop() unwinds and drops its std::shared_ptr<State>, the guard
  // destructor fires.
  ASSERT_TRUE(guard_destroyed_event.WaitFor(std::chrono::seconds(5)));
  EXPECT_TRUE(guard_destroyed.load(std::memory_order_acquire));
  EXPECT_TRUE(guard_alive_during_unwind.load(std::memory_order_acquire));
  EXPECT_FALSE(enqueue_after_shutdown_result.load(std::memory_order_acquire));
}

TEST(CompletionDispatcherTest, TaskDestructorRunsOutsideDispatcherMutex) {
  CompletionDispatcher dispatcher;
  SyncEvent follow_up_ran;

  struct ReenqueueOnDestroy {
    ReenqueueOnDestroy(CompletionDispatcher* d, SyncEvent* event)
        : dispatcher(d), follow_up_ran(event) {}
    ReenqueueOnDestroy(const ReenqueueOnDestroy&) = delete;
    ReenqueueOnDestroy& operator=(const ReenqueueOnDestroy&) = delete;
    ~ReenqueueOnDestroy() {
      SyncEvent* event = follow_up_ran;
      dispatcher->Enqueue([event]() { event->Signal(); });
    }
    CompletionDispatcher* dispatcher;
    SyncEvent* follow_up_ran;
  };

  auto trigger =
      std::make_shared<ReenqueueOnDestroy>(&dispatcher, &follow_up_ran);

  ASSERT_TRUE(dispatcher.Enqueue([trigger = std::move(trigger)]() {
    // `trigger` is destroyed right after this lambda returns; its destructor
    // calls Enqueue() and must not deadlock on CompletionDispatcher's mutex.
    (void)trigger;
  }));

  ASSERT_TRUE(follow_up_ran.WaitFor(std::chrono::seconds(5)));
  dispatcher.Shutdown();
}

TEST(CompletionDispatcherTest, TryPumpIfOnWorkerThreadExecutesAndTimesOut) {
  CompletionDispatcher dispatcher;

  // Before the worker starts and from non-worker threads, TryPump must report
  // kNotOnWorkerThread.
  EXPECT_EQ(dispatcher.TryPumpIfOnWorkerThread(std::chrono::milliseconds(5)),
            PumpResult::kNotOnWorkerThread);

  SyncEvent worker_ready;
  SyncEvent allow_pump;
  SyncEvent pump_done;
  std::atomic<bool> reenqueue_ran{false};
  PumpResult first_pump = PumpResult::kNotOnWorkerThread;
  PumpResult second_pump = PumpResult::kNotOnWorkerThread;
  PumpResult empty_pump = PumpResult::kNotOnWorkerThread;

  struct ReenqueueOnDestroy {
    ReenqueueOnDestroy(CompletionDispatcher* d, std::atomic<bool>* flag)
        : dispatcher(d), flag(flag) {}
    ReenqueueOnDestroy(const ReenqueueOnDestroy&) = delete;
    ReenqueueOnDestroy& operator=(const ReenqueueOnDestroy&) = delete;
    ~ReenqueueOnDestroy() {
      std::atomic<bool>* done_flag = flag;
      dispatcher->Enqueue(
          [done_flag]() { done_flag->store(true, std::memory_order_release); });
    }
    CompletionDispatcher* dispatcher;
    std::atomic<bool>* flag;
  };

  ASSERT_TRUE(dispatcher.Enqueue([&]() {
    worker_ready.Signal();
    ASSERT_TRUE(allow_pump.WaitFor(std::chrono::seconds(5)));

    // First pump runs the queued task whose capture destructor re-enqueues a
    // follow-up task strictly outside L6A.
    first_pump =
        dispatcher.TryPumpIfOnWorkerThread(std::chrono::milliseconds(100));
    // Second pump executes the task enqueued by the capture destructor.
    second_pump =
        dispatcher.TryPumpIfOnWorkerThread(std::chrono::milliseconds(100));
    // Third pump finds the queue empty and times out cleanly.
    empty_pump =
        dispatcher.TryPumpIfOnWorkerThread(std::chrono::milliseconds(5));
    pump_done.Signal();
  }));

  ASSERT_TRUE(worker_ready.WaitFor(std::chrono::seconds(5)));
  // Non-worker thread while worker is active must still see kNotOnWorkerThread.
  EXPECT_EQ(dispatcher.TryPumpIfOnWorkerThread(std::chrono::milliseconds(5)),
            PumpResult::kNotOnWorkerThread);

  auto trigger =
      std::make_shared<ReenqueueOnDestroy>(&dispatcher, &reenqueue_ran);
  ASSERT_TRUE(
      dispatcher.Enqueue([trigger = std::move(trigger)]() { (void)trigger; }));
  allow_pump.Signal();

  ASSERT_TRUE(pump_done.WaitFor(std::chrono::seconds(5)));
  EXPECT_EQ(first_pump, PumpResult::kExecutedTask);
  EXPECT_EQ(second_pump, PumpResult::kExecutedTask);
  EXPECT_EQ(empty_pump, PumpResult::kTimedOutOrEmpty);
  EXPECT_TRUE(reenqueue_ran.load(std::memory_order_acquire));

  dispatcher.Shutdown();
}

}  // namespace
}  // namespace internal
}  // namespace rest
}  // namespace firebase
