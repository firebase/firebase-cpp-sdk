// Copyright 2019 Google LLC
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

#include "app/src/secure/user_secure_manager.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/src/semaphore.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace firebase {
namespace app {
namespace secure {

using ::testing::Ne;
using ::testing::Pointee;
using ::testing::Return;
using ::testing::StrEq;

const char kAppName1[] = "app_name_1";
const char kUserData1[] = "123456";

namespace {

class RendezvousBarrier {
 public:
  explicit RendezvousBarrier(int participants = 2)
      : participants_(participants) {}

  void ArriveAndWait() {
    std::unique_lock<std::mutex> lock(mutex_);
    const int gen = generation_;
    if (++arrived_ == participants_) {
      arrived_ = 0;
      ++generation_;
      cv_.notify_all();
    } else {
      cv_.wait(lock, [this, gen]() { return generation_ != gen; });
    }
  }

 private:
  const int participants_;
  std::mutex mutex_;
  std::condition_variable cv_;
  int arrived_ = 0;
  int generation_ = 0;
};

// Thread-safe in-memory fake UserSecureInternal with optional hooks so tests
// can synchronize deterministically with the shared scheduler worker thread
// without Sleep() polling or gMock cross-thread races.
class TestFakeUserSecureInternal : public UserSecureInternal {
 public:
  struct State {
    std::mutex mutex;
    std::map<std::string, std::string> store;
    int load_calls = 0;
    int save_calls = 0;
    int delete_calls = 0;
    int delete_all_calls = 0;
    bool destroyed = false;

    std::function<void()> on_load;
    std::function<void()> on_save;
    std::function<void()> on_delete;
    std::function<void()> on_delete_all;
  };

  explicit TestFakeUserSecureInternal(std::shared_ptr<State> state)
      : state_(std::move(state)) {}

  ~TestFakeUserSecureInternal() override {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->destroyed = true;
  }

  std::string LoadUserData(const std::string& app_name) override {
    std::function<void()> hook;
    std::string value;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      ++state_->load_calls;
      auto it = state_->store.find(app_name);
      if (it != state_->store.end()) {
        value = it->second;
      }
      hook = state_->on_load;
    }
    if (hook) {
      hook();
    }
    return value;
  }

  void SaveUserData(const std::string& app_name,
                    const std::string& user_data) override {
    std::function<void()> hook;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      ++state_->save_calls;
      state_->store[app_name] = user_data;
      hook = state_->on_save;
    }
    if (hook) {
      hook();
    }
  }

  void DeleteUserData(const std::string& app_name) override {
    std::function<void()> hook;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      ++state_->delete_calls;
      state_->store.erase(app_name);
      hook = state_->on_delete;
    }
    if (hook) {
      hook();
    }
  }

  void DeleteAllData() override {
    std::function<void()> hook;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      ++state_->delete_all_calls;
      state_->store.clear();
      hook = state_->on_delete_all;
    }
    if (hook) {
      hook();
    }
  }

 private:
  std::shared_ptr<State> state_;
};

void WaitFuture(const FutureBase& future) {
  ASSERT_NE(future.status(), kFutureStatusInvalid);
  ASSERT_TRUE(future.Wait(FutureBase::kWaitTimeoutInfinite));
}

}  // namespace

TEST(UserSecureManager, Constructor) {
  std::unique_ptr<UserSecureInternal> user_secure;
  UserSecureManager manager(std::move(user_secure));

  // Just making sure this constructor doesn't crash or leak memory. No further
  // tests.
}

TEST(UserSecureManager, ZeroTaskConstructionDoesNotSpawnWorkerThread) {
  auto state = std::make_shared<TestFakeUserSecureInternal::State>();
  {
    UserSecureManager manager(
        std::make_unique<TestFakeUserSecureInternal>(state));
    ASSERT_NE(manager.scheduler_for_testing(), nullptr);
    EXPECT_FALSE(manager.scheduler_for_testing()->HasWorkerThreadForTesting());
  }

  // Scheduling a task lazily spawns the shared worker thread.
  auto state2 = std::make_shared<TestFakeUserSecureInternal::State>();
  UserSecureManager manager2(
      std::make_unique<TestFakeUserSecureInternal>(state2));
  EXPECT_FALSE(manager2.scheduler_for_testing()->HasWorkerThreadForTesting());
  Future<void> save_future = manager2.SaveUserData("lazy_app", "lazy_data");
  WaitFuture(save_future);
  EXPECT_TRUE(manager2.scheduler_for_testing()->HasWorkerThreadForTesting());
}

TEST(UserSecureManager, MultiAppSlowBackendTeardown) {
  // Keep Manager A alive throughout so the shared scheduler refcount stays
  // >= 2 while Manager B is destroyed concurrently with its own task finishing
  // on the shared scheduler worker thread.
  auto state_a = std::make_shared<TestFakeUserSecureInternal::State>();
  UserSecureManager manager_a(
      std::make_unique<TestFakeUserSecureInternal>(state_a));

  constexpr int kIterations = 250;
  for (int i = 0; i < kIterations; ++i) {
    auto state_b = std::make_shared<TestFakeUserSecureInternal::State>();
    RendezvousBarrier barrier(2);
    {
      std::lock_guard<std::mutex> lock(state_b->mutex);
      state_b->on_save = [&barrier]() { barrier.ArriveAndWait(); };
      state_b->on_delete = [&barrier]() { barrier.ArriveAndWait(); };
    }

    auto manager_b = std::make_unique<UserSecureManager>(
        std::make_unique<TestFakeUserSecureInternal>(state_b));

    Future<void> op_future =
        (i % 2 == 0)
            ? manager_b->SaveUserData("app_b", "payload_" + std::to_string(i))
            : manager_b->DeleteUserData("app_b");

    // Collide ~UserSecureManager() right as Manager B's backend call returns
    // and the worker thread destroys ManagedSecureTask and SafeFutureHandle.
    barrier.ArriveAndWait();
    manager_b.reset();

    EXPECT_EQ(op_future.status(), kFutureStatusInvalid);
  }

  // Manager A must remain healthy on the shared scheduler after all B
  // teardowns.
  Future<void> save_a = manager_a.SaveUserData("app_a", "still_alive");
  WaitFuture(save_a);
  EXPECT_EQ(save_a.status(), kFutureStatusComplete);
  Future<std::string> load_a = manager_a.LoadUserData("app_a");
  WaitFuture(load_a);
  EXPECT_EQ(load_a.status(), kFutureStatusComplete);
  ASSERT_NE(load_a.result(), nullptr);
  EXPECT_EQ(*load_a.result(), "still_alive");
}

TEST(UserSecureManager, QueuedAndSupersededTaskDrain) {
  auto state_a = std::make_shared<TestFakeUserSecureInternal::State>();
  Semaphore a_entered(0);
  Semaphore a_release(0);
  {
    std::lock_guard<std::mutex> lock(state_a->mutex);
    state_a->on_save = [&]() {
      a_entered.Post();
      a_release.Wait();
    };
  }
  UserSecureManager manager_a(
      std::make_unique<TestFakeUserSecureInternal>(state_a));

  // Block the shared scheduler worker thread inside Manager A's SaveUserData.
  Future<void> block_a = manager_a.SaveUserData("app_a", "blocking_value");
  ASSERT_TRUE(a_entered.TimedWait(5000));

  // Enqueue multiple superseded SaveUserData and DeleteUserData operations on
  // Manager B while the worker is blocked in Manager A.
  auto state_b = std::make_shared<TestFakeUserSecureInternal::State>();
  auto manager_b = std::make_unique<UserSecureManager>(
      std::make_unique<TestFakeUserSecureInternal>(state_b));
  Semaphore b_shutdown_entered(0);
  manager_b->SetShutdownHookForTesting([&]() { b_shutdown_entered.Post(); });

  Future<void> save_b1 = manager_b->SaveUserData("app_b", "v1");
  Future<void> save_b2 = manager_b->SaveUserData("app_b", "v2");
  Future<void> del_b1 = manager_b->DeleteUserData("app_b");
  Future<void> del_b2 = manager_b->DeleteUserData("app_b");

  // Start destroying Manager B on a helper thread; it must block until Manager
  // A releases the worker and all of Manager B's queued tasks drain.
  std::atomic<bool> b_destroyed{false};
  std::thread destroyer([&]() {
    manager_b.reset();
    b_destroyed.store(true, std::memory_order_release);
  });

  // Synchronize deterministically right after ~UserSecureManager() sets
  // `shutting_down = true` and before waiting on live_tasks == 0.
  ASSERT_TRUE(b_shutdown_entered.TimedWait(5000));
  EXPECT_FALSE(b_destroyed.load(std::memory_order_acquire));

  // Release Manager A so the worker drains Manager B's queued tasks.
  a_release.Post();
  destroyer.join();

  EXPECT_TRUE(b_destroyed.load(std::memory_order_acquire));
  WaitFuture(block_a);

  // Because shutting_down was set before Manager B's tasks were popped, none of
  // them executed backend I/O, and the backend itself was destroyed cleanly.
  {
    std::lock_guard<std::mutex> lock(state_b->mutex);
    EXPECT_EQ(state_b->save_calls, 0);
    EXPECT_EQ(state_b->delete_calls, 0);
    EXPECT_TRUE(state_b->destroyed);
  }
  EXPECT_EQ(save_b1.status(), kFutureStatusInvalid);
  EXPECT_EQ(save_b2.status(), kFutureStatusInvalid);
  EXPECT_EQ(del_b1.status(), kFutureStatusInvalid);
  EXPECT_EQ(del_b2.status(), kFutureStatusInvalid);

  // Also verify generation superseding without shutdown: enqueue 3 saves behind
  // a blocked Manager A task and verify only the final save runs backend I/O.
  auto state_c = std::make_shared<TestFakeUserSecureInternal::State>();
  UserSecureManager manager_c(
      std::make_unique<TestFakeUserSecureInternal>(state_c));

  Future<void> block_a2 = manager_a.SaveUserData("app_a", "blocking_value_2");
  ASSERT_TRUE(a_entered.TimedWait(5000));

  Future<void> c1 = manager_c.SaveUserData("app_c", "first");
  Future<void> c2 = manager_c.SaveUserData("app_c", "second");
  Future<void> c3 = manager_c.SaveUserData("app_c", "third");
  a_release.Post();

  WaitFuture(block_a2);
  WaitFuture(c3);
  EXPECT_EQ(c3.status(), kFutureStatusComplete);
  {
    std::lock_guard<std::mutex> lock(state_c->mutex);
    EXPECT_EQ(state_c->save_calls, 1);
    EXPECT_EQ(state_c->store["app_c"], "third");
  }
  (void)c1;
  (void)c2;
}

TEST(UserSecureManager, ReentrantSchedulingFromOnCompletion) {
  auto state = std::make_shared<TestFakeUserSecureInternal::State>();
  Semaphore allow_first_save(0);
  std::atomic<bool> gated_first_save{false};
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->on_save = [&]() {
      if (!gated_first_save.exchange(true, std::memory_order_acq_rel)) {
        allow_first_save.Wait();
      }
    };
  }
  UserSecureManager manager(
      std::make_unique<TestFakeUserSecureInternal>(state));

  Semaphore second_done(0);
  Future<void> second_future;
  Future<void> first_future = manager.SaveUserData("app_reentrant", "initial");
  first_future.OnCompletion([&](const Future<void>& completed) {
    EXPECT_TRUE(manager.scheduler_for_testing()->IsWorkerThread());
    EXPECT_EQ(completed.status(), kFutureStatusComplete);
    EXPECT_EQ(completed.error(), kSuccess);
    // Reschedule the same operation type and a different operation type from
    // inside the completion callback running on the scheduler worker thread.
    Future<void> follow_up = manager.SaveUserData("app_reentrant", "updated");
    second_future = manager.DeleteUserData("app_reentrant");
    second_future.OnCompletion([&](const Future<void>& del_done) {
      EXPECT_EQ(del_done.status(), kFutureStatusComplete);
      second_done.Post();
    });
    (void)follow_up;
  });

  // Unblock the first SaveUserData only after OnCompletion is attached so the
  // completion callback deterministically runs on the scheduler worker thread.
  allow_first_save.Post();

  ASSERT_TRUE(second_done.TimedWait(5000));
  WaitFuture(first_future);
  WaitFuture(second_future);

  Future<std::string> load_after = manager.LoadUserData("app_reentrant");
  WaitFuture(load_after);
  EXPECT_EQ(load_after.status(), kFutureStatusComplete);
  EXPECT_EQ(load_after.error(), kNoEntry);
}

TEST(UserSecureManager, ConcurrentMultiThreadOpsAndLifecycle) {
  // Phase 1: Concurrent operations on a shared manager alongside churn of
  // independent managers sharing the same scheduler.
  {
    auto shared_state = std::make_shared<TestFakeUserSecureInternal::State>();
    UserSecureManager shared_manager(
        std::make_unique<TestFakeUserSecureInternal>(shared_state));

    std::vector<std::thread> threads;

    for (int t = 0; t < 4; ++t) {
      threads.emplace_back([t]() {
        for (int i = 0; i < 40; ++i) {
          auto st = std::make_shared<TestFakeUserSecureInternal::State>();
          UserSecureManager local(
              std::make_unique<TestFakeUserSecureInternal>(st));
          if (i % 2 == 0) {
            Future<void> f = local.SaveUserData(
                "local_app", "val_" + std::to_string(t * 100 + i));
            if (i % 4 == 0) {
              WaitFuture(f);
            }
          }
        }
      });
    }

    // Two threads concurrently submit SaveUserData, LoadUserData, and
    // DeleteUserData on the shared manager. Individual futures may be
    // superseded by the peer thread's later submission of the same
    // SecureOperationType, so do not block infinitely on them; verify
    // completion after both threads join.
    for (int t = 0; t < 2; ++t) {
      threads.emplace_back([&, t]() {
        const std::string key = "shared_app_" + std::to_string(t);
        for (int i = 0; i < 60; ++i) {
          Future<void> s =
              shared_manager.SaveUserData(key, "data_" + std::to_string(i));
          Future<std::string> l = shared_manager.LoadUserData(key);
          Future<void> d = shared_manager.DeleteUserData(key);
          (void)s;
          (void)l;
          (void)d;
        }
      });
    }

    for (auto& th : threads) {
      th.join();
    }

    // Final round-trip verifies shared_manager remains operational.
    Future<void> final_save = shared_manager.SaveUserData("final_key", "ok");
    WaitFuture(final_save);
    Future<std::string> final_load = shared_manager.LoadUserData("final_key");
    WaitFuture(final_load);
    EXPECT_EQ(final_load.status(), kFutureStatusComplete);
    ASSERT_NE(final_load.result(), nullptr);
    EXPECT_EQ(*final_load.result(), "ok");
  }

  // Phase 2: With no pinned manager, 4 threads create managers, schedule work
  // (spawning the shared worker thread), and destroy them so the shared
  // scheduler registry genuinely cycles across 0 <-> 1 <-> N.
  {
    std::vector<std::thread> phase2_threads;
    for (int t = 0; t < 4; ++t) {
      phase2_threads.emplace_back([t]() {
        for (int i = 0; i < 30; ++i) {
          auto st = std::make_shared<TestFakeUserSecureInternal::State>();
          UserSecureManager local(
              std::make_unique<TestFakeUserSecureInternal>(st));
          Future<void> f = local.SaveUserData(
              "cycle_app", "val_" + std::to_string(t * 100 + i));
          if (i % 2 == 0) {
            WaitFuture(f);
          }
        }
      });
    }
    for (auto& th : phase2_threads) {
      th.join();
    }
  }

  // Registry must have returned to 0 so a newly created manager starts without
  // a worker thread until its first task is scheduled.
  auto verify_state = std::make_shared<TestFakeUserSecureInternal::State>();
  UserSecureManager verify_mgr(
      std::make_unique<TestFakeUserSecureInternal>(verify_state));
  EXPECT_FALSE(verify_mgr.scheduler_for_testing()->HasWorkerThreadForTesting());
}

class UserSecureInternalMock : public UserSecureInternal {
 public:
  MOCK_METHOD(std::string, LoadUserData, (const std::string& app_name),
              (override));
  MOCK_METHOD(void, SaveUserData,
              (const std::string& app_name, const std::string& user_data),
              (override));
  MOCK_METHOD(void, DeleteUserData, (const std::string& app_name), (override));
  MOCK_METHOD(void, DeleteAllData, (), (override));
};

class UserSecureManagerTest : public ::testing::Test {
 public:
  friend class UserSecureManager;
  void SetUp() override {
    user_secure_ = new testing::StrictMock<UserSecureInternalMock>();
    std::unique_ptr<UserSecureInternalMock> user_secure_ptr(user_secure_);

    manager_ = new UserSecureManager(std::move(user_secure_ptr));
  }

  void TearDown() override { delete manager_; }

  // Busy waits until |response_future| has completed.
  void WaitForResponse(const FutureBase& response_future) {
    ASSERT_THAT(response_future.status(),
                Ne(FutureStatus::kFutureStatusInvalid));
    while (true) {
      if (response_future.status() != FutureStatus::kFutureStatusPending) {
        break;
      }
    }
  }

 protected:
  UserSecureInternalMock* user_secure_;
  UserSecureManager* manager_;
};

TEST_F(UserSecureManagerTest, LoadUserData) {
  EXPECT_CALL(*user_secure_, LoadUserData(kAppName1))
      .WillOnce(Return(kUserData1));
  Future<std::string> load_future = manager_->LoadUserData(kAppName1);
  WaitForResponse(load_future);
  EXPECT_EQ(load_future.status(), FutureStatus::kFutureStatusComplete);
  EXPECT_THAT(load_future.result(), Pointee(StrEq(kUserData1)));
}

TEST_F(UserSecureManagerTest, SaveUserData) {
  EXPECT_CALL(*user_secure_, SaveUserData(kAppName1, kUserData1)).Times(1);
  Future<void> save_future = manager_->SaveUserData(kAppName1, kUserData1);
  WaitForResponse(save_future);
  EXPECT_EQ(save_future.status(), FutureStatus::kFutureStatusComplete);
}

TEST_F(UserSecureManagerTest, DeleteUserData) {
  EXPECT_CALL(*user_secure_, DeleteUserData(kAppName1)).Times(1);
  Future<void> delete_future = manager_->DeleteUserData(kAppName1);
  WaitForResponse(delete_future);
  EXPECT_EQ(delete_future.status(), FutureStatus::kFutureStatusComplete);
}

TEST_F(UserSecureManagerTest, DeleteAllData) {
  EXPECT_CALL(*user_secure_, DeleteAllData()).Times(1);
  Future<void> delete_all_future = manager_->DeleteAllData();
  WaitForResponse(delete_all_future);

  EXPECT_EQ(delete_all_future.status(), FutureStatus::kFutureStatusComplete);
}

TEST_F(UserSecureManagerTest, TestHexEncodingAndDecoding) {
  const char kBinaryData[] =
      "\x00\x05\x20\x3C\x40\x45\x50\x60\x70\x80\x90\x00\xA0\xB5\xC2\xD1\xF0"
      "\xFF\x00\xE0\x42";
  const char kBase64EncodedData[] = "#AAUgPEBFUGBwgJAAoLXC0fD/AOBC";
  const char kHexEncodedData[] = "$0005203C4045506070809000A0B5C2D1F0FF00E042";
  std::string binary_data(kBinaryData, sizeof(kBinaryData) - 1);
  std::string encoded;
  std::string decoded;

  UserSecureManager::BinaryToAscii(binary_data, &encoded);
  // Ensure that the data was Base64-encoded.
  EXPECT_EQ(encoded, kBase64EncodedData);
  // Ensure the data decodes back to the original.
  EXPECT_TRUE(UserSecureManager::AsciiToBinary(encoded, &decoded));
  EXPECT_EQ(decoded, binary_data);

  // Explicitly check decoding from hex and from base64.
  {
    std::string decoded_from_hex;
    EXPECT_TRUE(
        UserSecureManager::AsciiToBinary(kHexEncodedData, &decoded_from_hex));
    EXPECT_EQ(decoded_from_hex, binary_data);
  }
  {
    std::string decoded_from_base64;
    EXPECT_TRUE(UserSecureManager::AsciiToBinary(kBase64EncodedData,
                                                 &decoded_from_base64));
    EXPECT_EQ(decoded_from_base64, binary_data);
  }

  // Test encoding and decoding empty strings.
  std::string empty;
  UserSecureManager::BinaryToAscii("", &empty);
  EXPECT_EQ(empty, "#");
  EXPECT_TRUE(UserSecureManager::AsciiToBinary("#", &empty));
  EXPECT_EQ(empty, "");
  EXPECT_TRUE(UserSecureManager::AsciiToBinary("$", &empty));
  EXPECT_EQ(empty, "");

  std::string u;  // unused

  // Bad hex encodings.
  EXPECT_FALSE(
      UserSecureManager::AsciiToBinary("$11223", &u));  // odd size after header
  EXPECT_FALSE(
      UserSecureManager::AsciiToBinary("ABCDEF01", &u));  // missing header
  EXPECT_FALSE(
      UserSecureManager::AsciiToBinary("$1A2GB34F", &u));  // bad characters
  EXPECT_FALSE(
      UserSecureManager::AsciiToBinary("$1A:23A4F", &u));  // bad characters
  EXPECT_FALSE(
      UserSecureManager::AsciiToBinary("$1A23A4$F", &u));  // bad characters
  EXPECT_FALSE(
      UserSecureManager::AsciiToBinary("$1A2BG34F", &u));  // bad characters
  EXPECT_FALSE(
      UserSecureManager::AsciiToBinary("$1A2:3A4F", &u));  // bad characters
  EXPECT_FALSE(
      UserSecureManager::AsciiToBinary("$1A23A4F!", &u));  // bad characters

  // Bad base64 encodings.
  EXPECT_FALSE(UserSecureManager::AsciiToBinary("#*", &u));  // invalid base64
  EXPECT_FALSE(
      UserSecureManager::AsciiToBinary("#AAAA#AAAA", &u));  // bad characters
}

}  // namespace secure
}  // namespace app
}  // namespace firebase
