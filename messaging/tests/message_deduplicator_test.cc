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

#include "messaging/src/message_deduplicator.h"

#include <atomic>
#include <thread>
#include <vector>

#include "gtest/gtest.h"

namespace firebase {
namespace messaging {
namespace internal {
namespace {

TEST(MessageDeduplicatorTest, SuppressesDuplicateNonOpenedMessages) {
  MessageDeduplicator deduplicator;
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-1", false));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-1", false));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-1", false));
}

TEST(MessageDeduplicatorTest, SuppressesDuplicateOpenedMessages) {
  MessageDeduplicator deduplicator;
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-1", true));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-1", true));
}

TEST(MessageDeduplicatorTest, AllowsDistinctMessageIds) {
  MessageDeduplicator deduplicator;
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-1", false));
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-2", false));
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-3", true));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-1", false));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-2", false));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-3", true));
}

TEST(MessageDeduplicatorTest, NeverDeduplicatesEmptyMessageId) {
  MessageDeduplicator deduplicator;
  EXPECT_TRUE(deduplicator.ShouldDeliver("", false));
  EXPECT_TRUE(deduplicator.ShouldDeliver("", false));
  EXPECT_TRUE(deduplicator.ShouldDeliver("", true));
  EXPECT_TRUE(deduplicator.ShouldDeliver("", true));
}

TEST(MessageDeduplicatorTest, PreservesOpenedTapAfterNonOpenedDelivery) {
  MessageDeduplicator deduplicator;
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-tap", false));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-tap", false));
  // User later taps the notification.
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-tap", true));
  // Duplicate tap callback is suppressed.
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-tap", true));
  // Trailing non-opened callback after tap is suppressed.
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-tap", false));
}

TEST(MessageDeduplicatorTest, SuppressesNonOpenedAfterOpenedDelivery) {
  MessageDeduplicator deduplicator;
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-opened", true));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-opened", false));
}

TEST(MessageDeduplicatorTest, EvictsOldestEntriesAtCapacity) {
  MessageDeduplicator deduplicator(/*max_entries=*/3);
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-a", false));
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-b", false));
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-c", false));
  // Upgrading msg-a to opened must not consume an extra slot in the FIFO queue.
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-a", true));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-b", false));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-c", false));

  // Inserting msg-d evicts msg-a (oldest) while keeping msg-b and msg-c.
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-d", false));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-b", false));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-c", false));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-d", false));
  // msg-a was evicted so it can be delivered again.
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-a", false));
}

TEST(MessageDeduplicatorTest, ClearResetsRecordedEntries) {
  MessageDeduplicator deduplicator;
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-1", false));
  EXPECT_FALSE(deduplicator.ShouldDeliver("msg-1", false));

  deduplicator.Clear();
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-1", false));
}

TEST(MessageDeduplicatorTest, ZeroCapacityAlwaysDelivers) {
  MessageDeduplicator deduplicator(/*max_entries=*/0);
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-1", false));
  EXPECT_TRUE(deduplicator.ShouldDeliver("msg-1", false));
}

TEST(MessageDeduplicatorTest, ConcurrentDeliveriesDeliverExactlyOnce) {
  MessageDeduplicator deduplicator;
  constexpr int kThreadCount = 8;
  std::atomic<int> ready_count{0};
  std::atomic<bool> start{false};
  std::atomic<int> delivered_count{0};

  std::vector<std::thread> threads;
  threads.reserve(kThreadCount);
  for (int i = 0; i < kThreadCount; ++i) {
    threads.emplace_back([&]() {
      ready_count.fetch_add(1);
      while (!start.load()) {
        std::this_thread::yield();
      }
      if (deduplicator.ShouldDeliver("concurrent-msg", false)) {
        delivered_count.fetch_add(1);
      }
    });
  }

  while (ready_count.load() < kThreadCount) {
    std::this_thread::yield();
  }
  start.store(true);

  for (auto& thread : threads) {
    thread.join();
  }

  EXPECT_EQ(delivered_count.load(), 1);
}

}  // namespace
}  // namespace internal
}  // namespace messaging
}  // namespace firebase
