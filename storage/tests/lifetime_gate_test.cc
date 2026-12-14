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

#include "storage/src/common/lifetime_gate.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "gtest/gtest.h"

namespace firebase {
namespace storage {
namespace internal {
namespace {

TEST(LifetimeGateTest, BasicAndReentrantShutdown) {
  int target = 42;
  auto gate = std::make_shared<LifetimeGate<int>>(&target);

  EXPECT_FALSE(gate->IsShuttingDown());

  // Basic entry and move semantics.
  {
    auto guard1 = LifetimeGate<int>::TryEnter(gate);
    ASSERT_TRUE(static_cast<bool>(guard1));
    EXPECT_EQ(guard1.get(), &target);

    auto guard2 = std::move(guard1);
    EXPECT_FALSE(static_cast<bool>(guard1));
    EXPECT_EQ(guard1.get(), nullptr);
    ASSERT_TRUE(static_cast<bool>(guard2));
    EXPECT_EQ(guard2.get(), &target);

    // Nested re-entry on the same thread.
    auto nested = LifetimeGate<int>::TryEnter(gate);
    ASSERT_TRUE(static_cast<bool>(nested));
    EXPECT_EQ(nested.get(), &target);
  }

  // Cross-thread wait: worker holds ScopedAccess while main thread shuts down.
  std::mutex mu;
  std::condition_variable cv;
  bool worker_entered = false;
  bool allow_worker_exit = false;
  std::atomic<bool> shutdown_finished{false};

  std::thread worker([&] {
    auto guard = LifetimeGate<int>::TryEnter(gate);
    ASSERT_TRUE(static_cast<bool>(guard));
    {
      std::lock_guard<std::mutex> lock(mu);
      worker_entered = true;
    }
    cv.notify_all();

    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&] { return allow_worker_exit; });
    EXPECT_FALSE(shutdown_finished.load(std::memory_order_acquire));
  });

  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&] { return worker_entered; });
  }

  std::thread shutdown_thread([&] {
    EXPECT_TRUE(gate->BeginShutdown());
    EXPECT_FALSE(gate->BeginShutdown());  // Idempotent.
    EXPECT_TRUE(gate->IsShuttingDown());
    // New entries are rejected once shutdown starts.
    EXPECT_FALSE(static_cast<bool>(LifetimeGate<int>::TryEnter(gate)));
    gate->WaitForOtherThreadsAndClear();
    shutdown_finished.store(true, std::memory_order_release);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  EXPECT_FALSE(shutdown_finished.load(std::memory_order_acquire));

  {
    std::lock_guard<std::mutex> lock(mu);
    allow_worker_exit = true;
  }
  cv.notify_all();

  worker.join();
  shutdown_thread.join();
  EXPECT_TRUE(shutdown_finished.load(std::memory_order_acquire));
  EXPECT_FALSE(static_cast<bool>(LifetimeGate<int>::TryEnter(gate)));
}

TEST(LifetimeGateTest, SelfThreadReentrantShutdownDoesNotDeadlock) {
  struct Owner {
    std::shared_ptr<LifetimeGate<Owner>> gate;
    int value = 7;
    Owner() : gate(std::make_shared<LifetimeGate<Owner>>(this)) {}
    ~Owner() {
      gate->BeginShutdown();
      gate->WaitForOtherThreadsAndClear();
    }
  };

  auto owner = std::make_unique<Owner>();
  auto gate = owner->gate;

  {
    auto outer = LifetimeGate<Owner>::TryEnter(gate);
    ASSERT_TRUE(static_cast<bool>(outer));
    {
      auto inner = LifetimeGate<Owner>::TryEnter(gate);
      ASSERT_TRUE(static_cast<bool>(inner));
      EXPECT_EQ(inner.get()->value, 7);

      // Destroy owner re-entrantly on the same thread holding two nested
      // ScopedAccess guards. WaitForOtherThreadsAndClear() must ignore self
      // and return without deadlocking.
      owner.reset();
    }
    // outer unwinds safely without touching freed Owner.
  }

  EXPECT_TRUE(gate->IsShuttingDown());
  EXPECT_FALSE(static_cast<bool>(LifetimeGate<Owner>::TryEnter(gate)));
}

TEST(LifetimeGateTest, NullGateReturnsInvalidGuard) {
  std::shared_ptr<LifetimeGate<int>> null_gate;
  auto guard = LifetimeGate<int>::TryEnter(null_gate);
  EXPECT_FALSE(static_cast<bool>(guard));
  EXPECT_EQ(guard.get(), nullptr);
}

TEST(LifetimeGateTest, ConcurrentReadersAndShutdownStress) {
  for (int round = 0; round < 50; ++round) {
    auto target = std::make_unique<std::atomic<int>>(round);
    auto gate = std::make_shared<LifetimeGate<std::atomic<int>>>(target.get());
    std::atomic<bool> start{false};
    std::vector<std::thread> readers;
    readers.reserve(8);
    for (int t = 0; t < 8; ++t) {
      readers.emplace_back([&, t] {
        while (!start.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        for (int i = 0; i < 50; ++i) {
          auto guard = LifetimeGate<std::atomic<int>>::TryEnter(gate);
          if (!guard) break;
          EXPECT_EQ(guard.get()->load(std::memory_order_relaxed), round);
          if ((i + t) % 7 == 0) {
            auto nested = LifetimeGate<std::atomic<int>>::TryEnter(gate);
            if (nested) {
              EXPECT_EQ(nested.get()->load(std::memory_order_relaxed), round);
            }
          }
        }
      });
    }
    start.store(true, std::memory_order_release);
    std::this_thread::yield();
    gate->BeginShutdown();
    gate->WaitForOtherThreadsAndClear();
    target.reset();
    for (auto& th : readers) {
      th.join();
    }
  }
}

}  // namespace
}  // namespace internal
}  // namespace storage
}  // namespace firebase
