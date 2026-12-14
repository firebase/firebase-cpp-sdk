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

#include "app/src/scene_event_policy.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

#include "app/src/no_destructor.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace firebase {
namespace util {
namespace internal {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;

using Clock = std::chrono::steady_clock;
using Ms = std::chrono::milliseconds;

static_assert(
    std::is_trivially_destructible<NoDestructor<SceneEventDedupCache>>::value,
    "NoDestructor<SceneEventDedupCache> must be trivially destructible.");
static_assert(
    std::is_trivially_destructible<
        NoDestructor<ColdLaunchEventBuffer<std::string>>>::value,
    "NoDestructor<ColdLaunchEventBuffer> must be trivially destructible.");

TEST(SceneEventPolicyTest, DedupCacheFixedWindowAndWarmRetaps) {
  SceneEventDedupCache cache;
  const Clock::time_point t0 = Clock::now();
  const std::string url = "https://example.com/promo?utm_campaign=cold";

  // Empty keys are ignored.
  cache.Record(SceneEventKind::kOpenUrl, "", t0);
  EXPECT_EQ(cache.Size(), 0u);
  EXPECT_FALSE(cache.IsSuppressed(SceneEventKind::kOpenUrl, "", t0));

  // Record cold-launch event at t0.
  cache.Record(SceneEventKind::kOpenUrl, url, t0);
  EXPECT_EQ(cache.Size(), 1u);

  // Suppressed at 0 ms and 499 ms; lookup does not slide the fixed window.
  EXPECT_TRUE(cache.IsSuppressed(SceneEventKind::kOpenUrl, url, t0));
  EXPECT_TRUE(cache.IsSuppressed(SceneEventKind::kOpenUrl, url, t0 + Ms(400)));
  EXPECT_TRUE(cache.IsSuppressed(SceneEventKind::kOpenUrl, url, t0 + Ms(499)));

  // Allowed at exactly 500 ms (fixed window, not extended by 400/499 lookups).
  EXPECT_FALSE(cache.IsSuppressed(SceneEventKind::kOpenUrl, url, t0 + Ms(500)));

  // Backward clock guard: now < entry.timestamp never suppresses.
  EXPECT_FALSE(cache.IsSuppressed(SceneEventKind::kOpenUrl, url, t0 - Ms(1)));

  // Re-recording with an earlier timestamp overwrites entry.timestamp cleanly.
  const Clock::time_point earlier = t0 - Ms(200);
  cache.Record(SceneEventKind::kOpenUrl, url, earlier);
  EXPECT_EQ(cache.Size(), 1u);
  EXPECT_TRUE(
      cache.IsSuppressed(SceneEventKind::kOpenUrl, url, earlier + Ms(499)));
  EXPECT_FALSE(
      cache.IsSuppressed(SceneEventKind::kOpenUrl, url, earlier + Ms(500)));

  // Warm re-taps do not call Record(), so repeated warm checks remain allowed.
  const std::string warm_url = "https://example.com/warm-retap";
  EXPECT_FALSE(
      cache.IsSuppressed(SceneEventKind::kOpenUrl, warm_url, t0 + Ms(10)));
  EXPECT_FALSE(
      cache.IsSuppressed(SceneEventKind::kOpenUrl, warm_url, t0 + Ms(20)));
}

TEST(SceneEventPolicyTest, DedupCacheExpiredUpdateAndNamespaceSeparation) {
  SceneEventDedupCache cache;
  const Clock::time_point t0 = Clock::now();
  const std::string shared_url = "https://example.com/shared";

  cache.Record(SceneEventKind::kOpenUrl, shared_url, t0);
  EXPECT_EQ(cache.Size(), 1u);

  // Different event kinds with identical URL strings do not collide.
  EXPECT_FALSE(cache.IsSuppressed(SceneEventKind::kContinueUserActivity,
                                  shared_url, t0 + Ms(10)));
  cache.Record(SceneEventKind::kContinueUserActivity, shared_url, t0 + Ms(10));
  EXPECT_EQ(cache.Size(), 2u);
  EXPECT_TRUE(cache.IsSuppressed(SceneEventKind::kContinueUserActivity,
                                 shared_url, t0 + Ms(509)));
  EXPECT_FALSE(
      cache.IsSuppressed(SceneEventKind::kOpenUrl, shared_url, t0 + Ms(500)));

  // Re-recording an expired (kind, key) updates timestamp in place without
  // creating duplicate entries.
  const Clock::time_point t_refresh = t0 + Ms(1000);
  cache.Record(SceneEventKind::kOpenUrl, shared_url, t_refresh);
  EXPECT_EQ(cache.Size(), 2u);
  EXPECT_TRUE(cache.IsSuppressed(SceneEventKind::kOpenUrl, shared_url,
                                 t_refresh + Ms(499)));
  EXPECT_FALSE(cache.IsSuppressed(SceneEventKind::kOpenUrl, shared_url,
                                  t_refresh + Ms(500)));

  cache.Reset();
  EXPECT_EQ(cache.Size(), 0u);
  EXPECT_FALSE(cache.IsSuppressed(SceneEventKind::kOpenUrl, shared_url,
                                  t_refresh + Ms(10)));
}

TEST(SceneEventPolicyTest, DedupCachePrunesExpiredBeforeFifoEviction) {
  SceneEventDedupCache cache;
  const Clock::time_point t0 = Clock::now();
  constexpr size_t kHalf = SceneEventDedupCache::kMaxEntries / 2;

  // Insert 16 entries at t0 (expired at t0 + 600ms) and 16 entries at t0 +
  // 300ms (still unexpired at t0 + 600ms).
  for (size_t i = 0; i < kHalf; ++i) {
    cache.Record(SceneEventKind::kOpenUrl,
                 "https://example.com/expired/" + std::to_string(i), t0);
  }
  for (size_t i = 0; i < kHalf; ++i) {
    cache.Record(SceneEventKind::kOpenUrl,
                 "https://example.com/fresh/" + std::to_string(i),
                 t0 + Ms(300));
  }
  EXPECT_EQ(cache.Size(), SceneEventDedupCache::kMaxEntries);

  // Inserting one new entry at t0 + 600ms prunes the 16 expired entries first
  // and keeps all 16 unexpired entries.
  const Clock::time_point t_prune = t0 + Ms(600);
  cache.Record(SceneEventKind::kOpenUrl, "https://example.com/new", t_prune);
  EXPECT_EQ(cache.Size(), kHalf + 1);
  for (size_t i = 0; i < kHalf; ++i) {
    EXPECT_TRUE(cache.IsSuppressed(
        SceneEventKind::kOpenUrl,
        "https://example.com/fresh/" + std::to_string(i), t_prune));
  }
  EXPECT_TRUE(cache.IsSuppressed(SceneEventKind::kOpenUrl,
                                 "https://example.com/new", t_prune));

  // When all kMaxEntries entries are unexpired, inserting another evicts the
  // oldest entry in FIFO order.
  cache.Reset();
  const Clock::time_point t_base = t0 + Ms(2000);
  for (size_t i = 0; i < SceneEventDedupCache::kMaxEntries; ++i) {
    cache.Record(SceneEventKind::kOpenUrl,
                 "https://example.com/live/" + std::to_string(i), t_base);
  }
  EXPECT_EQ(cache.Size(), SceneEventDedupCache::kMaxEntries);

  cache.Record(SceneEventKind::kOpenUrl, "https://example.com/live/overflow",
               t_base + Ms(10));
  EXPECT_EQ(cache.Size(), SceneEventDedupCache::kMaxEntries);
  EXPECT_FALSE(cache.IsSuppressed(
      SceneEventKind::kOpenUrl, "https://example.com/live/0", t_base + Ms(10)));
  EXPECT_TRUE(cache.IsSuppressed(
      SceneEventKind::kOpenUrl, "https://example.com/live/1", t_base + Ms(10)));
  EXPECT_TRUE(cache.IsSuppressed(SceneEventKind::kOpenUrl,
                                 "https://example.com/live/overflow",
                                 t_base + Ms(10)));
}

TEST(SceneEventPolicyTest, ColdLaunchBufferTwoPhaseBitmaskAndEviction) {
  constexpr uint64_t kAnalyticsBit = uint64_t{1} << 0;
  constexpr uint64_t kAuthBit = uint64_t{1} << 1;
  constexpr uint64_t kBothMask = kAnalyticsBit | kAuthBit;

  ColdLaunchEventBuffer<std::string> buffer;

  // Rejects empty required mask and already-fully-delivered masks.
  EXPECT_FALSE(buffer.Push("https://example.com/zero-mask", 0, 0));
  EXPECT_FALSE(
      buffer.Push("https://example.com/already-done", kBothMask, kBothMask));
  EXPECT_EQ(buffer.Size(), 0u);

  // Push two entries requiring both Analytics and Auth.
  EXPECT_TRUE(buffer.Push("https://example.com/first", 0, kBothMask));
  EXPECT_TRUE(
      buffer.Push("https://example.com/second", kAnalyticsBit, kBothMask));
  EXPECT_EQ(buffer.Size(), 2u);

  // Analytics only needs the first entry (second already marked delivered for
  // Analytics).
  auto pending_analytics = buffer.PendingForHandler(kAnalyticsBit);
  ASSERT_EQ(pending_analytics.size(), 1u);
  EXPECT_EQ(pending_analytics[0].payload, "https://example.com/first");

  // Auth needs both entries in FIFO order.
  auto pending_auth = buffer.PendingForHandler(kAuthBit);
  ASSERT_EQ(pending_auth.size(), 2u);
  EXPECT_EQ(pending_auth[0].payload, "https://example.com/first");
  EXPECT_EQ(pending_auth[1].payload, "https://example.com/second");

  // Mark Analytics delivered on entry 1: still waiting on Auth, so zero retired
  // entries.
  std::vector<std::string> retired;
  buffer.MarkDelivered({pending_analytics[0].id}, kAnalyticsBit, &retired);
  EXPECT_THAT(retired, IsEmpty());
  EXPECT_EQ(buffer.Size(), 2u);
  EXPECT_THAT(buffer.PendingForHandler(kAnalyticsBit), IsEmpty());

  // Partial Auth delivery: mark only entry 2 delivered, omitting entry 1.
  // Entry 2 now has both bits set and retires; entry 1 stays buffered for Auth.
  buffer.MarkDelivered({pending_auth[1].id}, kAuthBit, &retired);
  EXPECT_THAT(retired, ElementsAre("https://example.com/second"));
  EXPECT_EQ(buffer.Size(), 1u);

  auto remaining_auth = buffer.PendingForHandler(kAuthBit);
  ASSERT_EQ(remaining_auth.size(), 1u);
  EXPECT_EQ(remaining_auth[0].id, pending_auth[0].id);
  EXPECT_EQ(remaining_auth[0].payload, "https://example.com/first");

  // Complete delivery of entry 1 for Auth -> retires and empties the buffer.
  retired.clear();
  buffer.MarkDelivered({remaining_auth[0].id}, kAuthBit, &retired);
  EXPECT_THAT(retired, ElementsAre("https://example.com/first"));
  EXPECT_EQ(buffer.Size(), 0u);

  // Eviction beyond kMaxPendingEvents (16) moves oldest payload into
  // evicted_out.
  for (size_t i = 0; i < ColdLaunchEventBuffer<std::string>::kMaxPendingEvents;
       ++i) {
    std::string evicted;
    EXPECT_TRUE(buffer.Push("https://example.com/burst/" + std::to_string(i), 0,
                            kAnalyticsBit, &evicted));
    EXPECT_TRUE(evicted.empty());
  }
  EXPECT_EQ(buffer.Size(),
            ColdLaunchEventBuffer<std::string>::kMaxPendingEvents);

  std::string evicted;
  EXPECT_TRUE(
      buffer.Push("https://example.com/burst/16", 0, kAnalyticsBit, &evicted));
  EXPECT_EQ(evicted, "https://example.com/burst/0");
  EXPECT_EQ(buffer.Size(),
            ColdLaunchEventBuffer<std::string>::kMaxPendingEvents);

  auto pending_burst = buffer.PendingForHandler(kAnalyticsBit);
  ASSERT_EQ(pending_burst.size(),
            ColdLaunchEventBuffer<std::string>::kMaxPendingEvents);
  EXPECT_EQ(pending_burst.front().payload, "https://example.com/burst/1");
  EXPECT_EQ(pending_burst.back().payload, "https://example.com/burst/16");

  // Clear moves all remaining payloads out for post-unlock destruction.
  std::vector<std::string> cleared;
  buffer.Clear(&cleared);
  EXPECT_EQ(buffer.Size(), 0u);
  EXPECT_EQ(cleared.size(),
            ColdLaunchEventBuffer<std::string>::kMaxPendingEvents);
  EXPECT_EQ(cleared.front(), "https://example.com/burst/1");
  EXPECT_EQ(cleared.back(), "https://example.com/burst/16");
}

TEST(SceneEventPolicyTest,
     ColdLaunchBufferClaimAndCompletePreventsConcurrentDoubleDelivery) {
  constexpr uint64_t kAnalyticsBit = uint64_t{1} << 0;
  constexpr uint64_t kAuthBit = uint64_t{1} << 1;
  constexpr uint64_t kBothMask = kAnalyticsBit | kAuthBit;

  ColdLaunchEventBuffer<std::string> buffer;
  EXPECT_TRUE(buffer.Push("https://example.com/one", 0, kBothMask));
  EXPECT_TRUE(buffer.Push("https://example.com/two", 0, kBothMask));

  // Caller A claims pending entries for Analytics.
  auto analytics_claim_a = buffer.ClaimPendingForHandler(kAnalyticsBit);
  ASSERT_EQ(analytics_claim_a.size(), 2u);
  EXPECT_EQ(analytics_claim_a[0].payload, "https://example.com/one");
  EXPECT_EQ(analytics_claim_a[1].payload, "https://example.com/two");

  // Overlapping Caller B for the same handler bit sees nothing while in flight.
  EXPECT_THAT(buffer.ClaimPendingForHandler(kAnalyticsBit), IsEmpty());
  EXPECT_THAT(buffer.PendingForHandler(kAnalyticsBit), IsEmpty());

  // Independent handler (Auth) can still claim both entries concurrently.
  auto auth_claim = buffer.ClaimPendingForHandler(kAuthBit);
  ASSERT_EQ(auth_claim.size(), 2u);
  EXPECT_EQ(auth_claim[0].id, analytics_claim_a[0].id);
  EXPECT_EQ(auth_claim[1].id, analytics_claim_a[1].id);
  EXPECT_THAT(buffer.ClaimPendingForHandler(kAuthBit), IsEmpty());

  // Caller A delivers only entry 1 (simulating failure or exception on entry
  // 2). Entry 2's in_flight_mask bit must be cleared so a later flush can retry
  // it.
  std::vector<std::string> retired;
  buffer.CompleteDelivery({analytics_claim_a[0].id, analytics_claim_a[1].id},
                          {analytics_claim_a[0].id}, kAnalyticsBit, &retired);
  EXPECT_THAT(retired, IsEmpty());
  EXPECT_EQ(buffer.Size(), 2u);

  auto analytics_retry = buffer.ClaimPendingForHandler(kAnalyticsBit);
  ASSERT_EQ(analytics_retry.size(), 1u);
  EXPECT_EQ(analytics_retry[0].id, analytics_claim_a[1].id);
  EXPECT_EQ(analytics_retry[0].payload, "https://example.com/two");

  // Auth finishes both entries -> entry 1 retires immediately; entry 2 remains
  // until Analytics completes its retry.
  buffer.CompleteDelivery({auth_claim[0].id, auth_claim[1].id},
                          {auth_claim[0].id, auth_claim[1].id}, kAuthBit,
                          &retired);
  EXPECT_THAT(retired, ElementsAre("https://example.com/one"));
  EXPECT_EQ(buffer.Size(), 1u);

  // Analytics completes entry 2 -> retires and empties buffer.
  retired.clear();
  buffer.CompleteDelivery({analytics_retry[0].id}, {analytics_retry[0].id},
                          kAnalyticsBit, &retired);
  EXPECT_THAT(retired, ElementsAre("https://example.com/two"));
  EXPECT_EQ(buffer.Size(), 0u);
}

TEST(SceneEventPolicyTest, BuildSceneDelegateClassCandidatesSanitization) {
  EXPECT_THAT(BuildSceneDelegateClassCandidates("", "MyApp"), IsEmpty());
  EXPECT_THAT(BuildSceneDelegateClassCandidates("MyApp.SceneDelegate", "Other"),
              ElementsAre("MyApp.SceneDelegate"));
  EXPECT_THAT(BuildSceneDelegateClassCandidates("UnityScene", ""),
              ElementsAre("UnityScene"));
  EXPECT_THAT(BuildSceneDelegateClassCandidates("UnityScene", "My_App"),
              ElementsAre("UnityScene", "My_App.UnityScene"));
  EXPECT_THAT(BuildSceneDelegateClassCandidates("UnityScene", "My-App 2"),
              ElementsAre("UnityScene", "My_App_2.UnityScene"));
  EXPECT_THAT(BuildSceneDelegateClassCandidates("UnityScene", "3DGame"),
              ElementsAre("UnityScene", "_DGame.UnityScene"));
  EXPECT_THAT(BuildSceneDelegateClassCandidates("UnityScene", "3D-Game App"),
              ElementsAre("UnityScene", "_D_Game_App.UnityScene"));
  // Multi-byte UTF-8 non-ASCII bytes are replaced with underscores.
  EXPECT_THAT(BuildSceneDelegateClassCandidates("Scene", "Caf\xC3\xA9"),
              ElementsAre("Scene", "Caf__.Scene"));
}

}  // namespace
}  // namespace internal
}  // namespace util
}  // namespace firebase
