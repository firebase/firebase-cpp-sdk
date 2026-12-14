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

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/src/include/firebase/app.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "database/src/desktop/core/repo.h"
#include "database/src/desktop/database_desktop.h"
#include "database/src/include/firebase/database.h"
#include "gtest/gtest.h"

namespace firebase {
namespace database {
namespace internal {
namespace {

constexpr char kTestDatabaseUrl[] =
    "https://listener-lifetime-test.firebaseio.com";

class ListenerLifetimeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    AppOptions options = firebase::testing::MockAppOptions();
    options.set_database_url(kTestDatabaseUrl);
    app_.reset(firebase::testing::CreateApp(options));
    db_ = std::make_unique<DatabaseInternal>(app_.get());
    db_->GoOffline();
    // Ensure DeferredInitialization() completes on Repo::scheduler_.
    FlushScheduler();
  }

  void TearDown() override {
    db_.reset();
    app_.reset();
  }

  void FlushScheduler() {
    Repo* repo = db_->repo();
    ASSERT_NE(repo, nullptr);
    struct FlushState {
      std::mutex mu;
      std::condition_variable cv;
      bool done = false;
    };
    auto state = std::make_shared<FlushState>();
    repo->scheduler().Schedule([state]() {
      std::lock_guard<std::mutex> lock(state->mu);
      state->done = true;
      state->cv.notify_all();
    });
    std::unique_lock<std::mutex> lock(state->mu);
    state->cv.wait(lock, [&]() { return state->done; });
  }

  bool ServerSyncTreeIsEmpty() {
    Repo* repo = db_->repo();
    EXPECT_NE(repo, nullptr);
    struct CheckState {
      std::mutex mu;
      std::condition_variable cv;
      bool done = false;
      bool is_empty = false;
    };
    auto state = std::make_shared<CheckState>();
    repo->scheduler().Schedule([repo, state]() {
      const bool empty = repo->server_sync_tree()->IsEmpty();
      std::lock_guard<std::mutex> lock(state->mu);
      state->is_empty = empty;
      state->done = true;
      state->cv.notify_all();
    });
    std::unique_lock<std::mutex> lock(state->mu);
    state->cv.wait(lock, [&]() { return state->done; });
    return state->is_empty;
  }

  std::unique_ptr<App> app_;
  std::unique_ptr<DatabaseInternal> db_;
};

TEST_F(ListenerLifetimeTest, RemoveValueListenerWhileInFlightThenDelete) {
  std::mutex mu;
  std::condition_variable cv;
  bool entered = false;
  bool release = false;
  int observed = 0;

  class BlockingValueListener : public ValueListener {
   public:
    BlockingValueListener(std::mutex* mu, std::condition_variable* cv,
                          bool* entered, bool* release, int* observed)
        : mu_(mu),
          cv_(cv),
          entered_(entered),
          release_(release),
          observed_(observed) {}

    void OnValueChanged(const DataSnapshot&) override {
      {
        std::lock_guard<std::mutex> lock(*mu_);
        *entered_ = true;
      }
      cv_->notify_all();
      std::unique_lock<std::mutex> lock(*mu_);
      cv_->wait(lock, [this]() { return *release_; });
      *observed_ = sentinel_;
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::mutex* mu_;
    std::condition_variable* cv_;
    bool* entered_;
    bool* release_;
    int* observed_;
    int sentinel_ = 123;
  };

  auto* listener =
      new BlockingValueListener(&mu, &cv, &entered, &release, &observed);
  DatabaseReference ref = db_->GetReference("value_in_flight");
  ref.AddValueListener(listener);
  ref.SetValue("trigger");

  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return entered; });
  }

  std::atomic<bool> remove_returned{false};
  std::thread remover([&]() {
    ref.RemoveValueListener(listener);
    remove_returned.store(true, std::memory_order_release);
    delete listener;
  });

  // Wait until remover has inserted the active registration into draining.
  while (db_->DrainingRegistrationCountForTesting() == 0) {
    std::this_thread::yield();
  }
  EXPECT_FALSE(remove_returned.load(std::memory_order_acquire));

  {
    std::lock_guard<std::mutex> lock(mu);
    release = true;
  }
  cv.notify_all();

  remover.join();
  FlushScheduler();

  EXPECT_TRUE(remove_returned.load(std::memory_order_acquire));
  EXPECT_EQ(observed, 123);
  EXPECT_EQ(db_->DrainingRegistrationCountForTesting(), 0u);
}

TEST_F(ListenerLifetimeTest, RemoveChildListenerWhileInFlightThenDelete) {
  enum class HookTarget { kAdded, kChanged, kRemoved };

  class BlockingChildListener : public ChildListener {
   public:
    BlockingChildListener(HookTarget target, std::mutex* mu,
                          std::condition_variable* cv, bool* entered,
                          bool* release, int* observed)
        : target_(target),
          mu_(mu),
          cv_(cv),
          entered_(entered),
          release_(release),
          observed_(observed) {}

    void OnChildAdded(const DataSnapshot&, const char*) override {
      if (target_ == HookTarget::kAdded) Block();
    }
    void OnChildChanged(const DataSnapshot&, const char*) override {
      if (target_ == HookTarget::kChanged) Block();
    }
    void OnChildMoved(const DataSnapshot&, const char*) override {}
    void OnChildRemoved(const DataSnapshot&) override {
      if (target_ == HookTarget::kRemoved) Block();
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    void Block() {
      {
        std::lock_guard<std::mutex> lock(*mu_);
        *entered_ = true;
      }
      cv_->notify_all();
      std::unique_lock<std::mutex> lock(*mu_);
      cv_->wait(lock, [this]() { return *release_; });
      *observed_ = sentinel_;
    }

    HookTarget target_;
    std::mutex* mu_;
    std::condition_variable* cv_;
    bool* entered_;
    bool* release_;
    int* observed_;
    int sentinel_ = 456;
  };

  const HookTarget targets[] = {HookTarget::kAdded, HookTarget::kChanged,
                                HookTarget::kRemoved};
  for (int i = 0; i < 3; ++i) {
    HookTarget target = targets[i];
    std::string path = "child_in_flight_" + std::to_string(i);
    DatabaseReference ref = db_->GetReference(path.c_str());

    if (target != HookTarget::kAdded) {
      ref.Child("c1").SetValue("initial");
      FlushScheduler();
    }

    std::mutex mu;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
    int observed = 0;

    auto* listener = new BlockingChildListener(target, &mu, &cv, &entered,
                                               &release, &observed);
    ref.AddChildListener(listener);
    if (target == HookTarget::kAdded) {
      ref.Child("c1").SetValue("added");
    } else if (target == HookTarget::kChanged) {
      FlushScheduler();
      ref.Child("c1").SetValue("changed");
    } else {
      FlushScheduler();
      ref.Child("c1").RemoveValue();
    }

    {
      std::unique_lock<std::mutex> lock(mu);
      cv.wait(lock, [&]() { return entered; });
    }

    std::atomic<bool> remove_returned{false};
    std::thread remover([&]() {
      ref.RemoveChildListener(listener);
      remove_returned.store(true, std::memory_order_release);
      delete listener;
    });

    while (db_->DrainingRegistrationCountForTesting() == 0) {
      std::this_thread::yield();
    }
    EXPECT_FALSE(remove_returned.load(std::memory_order_acquire));

    {
      std::lock_guard<std::mutex> lock(mu);
      release = true;
    }
    cv.notify_all();

    remover.join();
    FlushScheduler();

    EXPECT_TRUE(remove_returned.load(std::memory_order_acquire));
    EXPECT_EQ(observed, 456);
    EXPECT_EQ(db_->DrainingRegistrationCountForTesting(), 0u);
  }
}

TEST_F(ListenerLifetimeTest, ConcurrentTwoThreadRemovalRespectsDrainingFence) {
  std::mutex mu;
  std::condition_variable cv;
  bool entered = false;
  bool release = false;
  std::atomic<bool> callback_exited{false};

  class BlockingListener : public ValueListener {
   public:
    BlockingListener(std::mutex* mu, std::condition_variable* cv, bool* entered,
                     bool* release, std::atomic<bool>* exited)
        : mu_(mu),
          cv_(cv),
          entered_(entered),
          release_(release),
          exited_(exited) {}
    void OnValueChanged(const DataSnapshot&) override {
      {
        std::lock_guard<std::mutex> lock(*mu_);
        *entered_ = true;
        cv_->notify_all();
      }
      std::unique_lock<std::mutex> lock(*mu_);
      cv_->wait(lock, [this]() { return *release_; });
      exited_->store(true, std::memory_order_release);
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::mutex* mu_;
    std::condition_variable* cv_;
    bool* entered_;
    bool* release_;
    std::atomic<bool>* exited_;
  };

  auto run_order = [&](bool remove_all_first, const char* path) {
    entered = false;
    release = false;
    callback_exited.store(false, std::memory_order_release);

    BlockingListener listener(&mu, &cv, &entered, &release, &callback_exited);
    DatabaseReference ref = db_->GetReference(path);
    ref.AddValueListener(&listener);
    ref.SetValue("go");

    {
      std::unique_lock<std::mutex> lock(mu);
      cv.wait(lock, [&]() { return entered; });
    }

    std::atomic<bool> thread_a_saw_exit{false};
    std::atomic<bool> thread_b_saw_exit{false};
    std::atomic<bool> thread_a_done{false};
    std::atomic<bool> thread_b_started{false};
    std::atomic<bool> thread_b_done{false};

    std::thread thread_a([&]() {
      if (remove_all_first) {
        ref.RemoveAllValueListeners();
      } else {
        ref.RemoveValueListener(&listener);
      }
      thread_a_saw_exit.store(callback_exited.load(std::memory_order_acquire),
                              std::memory_order_release);
      thread_a_done.store(true, std::memory_order_release);
    });

    // Wait until thread_a has moved the active registration into draining
    // before starting thread_b so thread_b deterministically hits the draining
    // path instead of racing to remove the active slot first.
    while (db_->DrainingRegistrationCountForTesting() != 1u) {
      std::this_thread::yield();
    }

    std::thread thread_b([&]() {
      thread_b_started.store(true, std::memory_order_release);
      if (remove_all_first) {
        ref.RemoveValueListener(&listener);
      } else {
        ref.RemoveAllValueListeners();
      }
      thread_b_saw_exit.store(callback_exited.load(std::memory_order_acquire),
                              std::memory_order_release);
      thread_b_done.store(true, std::memory_order_release);
    });

    while (!thread_b_started.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    for (int i = 0; i < 64; ++i) {
      std::this_thread::yield();
    }
    EXPECT_FALSE(thread_a_done.load(std::memory_order_acquire));
    EXPECT_FALSE(thread_b_done.load(std::memory_order_acquire));

    {
      std::lock_guard<std::mutex> lock(mu);
      release = true;
      cv.notify_all();
    }

    thread_a.join();
    thread_b.join();
    FlushScheduler();

    EXPECT_TRUE(thread_a_saw_exit.load(std::memory_order_acquire));
    EXPECT_TRUE(thread_b_saw_exit.load(std::memory_order_acquire));
    EXPECT_EQ(db_->DrainingRegistrationCountForTesting(), 0u);
  };

  run_order(/*remove_all_first=*/false, "two_thread_remove_single_first");
  run_order(/*remove_all_first=*/true, "two_thread_remove_all_first");
}

TEST_F(ListenerLifetimeTest,
       ReentrantSelfRemovalRacesWithExternalRemoveAndDelete) {
  std::mutex mu;
  std::condition_variable cv;
  bool self_removed = false;
  bool release = false;
  int observed = 0;

  class SelfRemovingListener : public ValueListener {
   public:
    SelfRemovingListener(DatabaseReference ref, std::mutex* mu,
                         std::condition_variable* cv, bool* self_removed,
                         bool* release, int* observed)
        : ref_(std::move(ref)),
          mu_(mu),
          cv_(cv),
          self_removed_(self_removed),
          release_(release),
          observed_(observed) {}

    void OnValueChanged(const DataSnapshot&) override {
      // Re-entrant self-removal on scheduler thread S must keep draining entry
      // alive until OnValueChanged exits.
      ref_.RemoveValueListener(this);
      {
        std::lock_guard<std::mutex> lock(*mu_);
        *self_removed_ = true;
      }
      cv_->notify_all();
      std::unique_lock<std::mutex> lock(*mu_);
      cv_->wait(lock, [this]() { return *release_; });
      *observed_ = sentinel_;
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    DatabaseReference ref_;
    std::mutex* mu_;
    std::condition_variable* cv_;
    bool* self_removed_;
    bool* release_;
    int* observed_;
    int sentinel_ = 789;
  };

  DatabaseReference ref = db_->GetReference("reentrant_race");
  auto* listener = new SelfRemovingListener(ref, &mu, &cv, &self_removed,
                                            &release, &observed);
  ref.AddValueListener(listener);
  ref.SetValue("race");

  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return self_removed; });
  }
  EXPECT_EQ(db_->DrainingRegistrationCountForTesting(), 1u);

  std::atomic<bool> external_started{false};
  std::atomic<bool> external_done{false};
  std::thread external_thread([&]() {
    external_started.store(true, std::memory_order_release);
    ref.RemoveValueListener(listener);
    delete listener;
    external_done.store(true, std::memory_order_release);
  });

  while (!external_started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  // Yield a few times; external thread must stay blocked until callback exits.
  for (int i = 0; i < 16; ++i) {
    std::this_thread::yield();
  }
  EXPECT_FALSE(external_done.load(std::memory_order_acquire));

  {
    std::lock_guard<std::mutex> lock(mu);
    release = true;
  }
  cv.notify_all();

  external_thread.join();
  FlushScheduler();

  EXPECT_TRUE(external_done.load(std::memory_order_acquire));
  EXPECT_EQ(observed, 789);
  EXPECT_EQ(db_->DrainingRegistrationCountForTesting(), 0u);
}

TEST_F(ListenerLifetimeTest, ReentrantCrossListenerRemovalAndDelete) {
  std::atomic<int> l1_calls{0};
  std::atomic<int> l2_calls{0};

  class VictimListener : public ValueListener {
   public:
    explicit VictimListener(std::atomic<int>* calls) : calls_(calls) {}
    void OnValueChanged(const DataSnapshot&) override {
      calls_->fetch_add(1, std::memory_order_acq_rel);
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::atomic<int>* calls_;
  };

  class KillerListener : public ValueListener {
   public:
    KillerListener(DatabaseReference ref, VictimListener** victim,
                   std::atomic<int>* calls)
        : ref_(std::move(ref)), victim_(victim), calls_(calls) {}
    void OnValueChanged(const DataSnapshot&) override {
      calls_->fetch_add(1, std::memory_order_acq_rel);
      if (*victim_ != nullptr) {
        VictimListener* to_delete = *victim_;
        *victim_ = nullptr;
        ref_.RemoveValueListener(to_delete);
        delete to_delete;
      }
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    DatabaseReference ref_;
    VictimListener** victim_;
    std::atomic<int>* calls_;
  };

  DatabaseReference ref = db_->GetReference("cross_listener");
  VictimListener* l2 = new VictimListener(&l2_calls);
  KillerListener l1(ref, &l2, &l1_calls);

  ref.AddValueListener(&l1);
  ref.AddValueListener(l2);
  FlushScheduler();

  ref.SetValue("fire_batch");
  FlushScheduler();

  EXPECT_EQ(l1_calls.load(std::memory_order_acquire), 1);
  EXPECT_EQ(l2_calls.load(std::memory_order_acquire), 0);
  EXPECT_EQ(l2, nullptr);

  ref.RemoveValueListener(&l1);
  FlushScheduler();
  EXPECT_EQ(db_->DrainingRegistrationCountForTesting(), 0u);
}

TEST_F(ListenerLifetimeTest, ReentrantRemoveAndReaddSameListener) {
  std::mutex mu;
  std::condition_variable cv;
  std::vector<std::string> values;

  class ReaddingListener : public ValueListener {
   public:
    ReaddingListener(DatabaseReference ref, std::mutex* mu,
                     std::condition_variable* cv,
                     std::vector<std::string>* values)
        : ref_(std::move(ref)), mu_(mu), cv_(cv), values_(values) {}
    void OnValueChanged(const DataSnapshot& snapshot) override {
      if (!snapshot.value().is_string()) {
        return;
      }
      std::string v = snapshot.value().string_value();
      {
        std::lock_guard<std::mutex> lock(*mu_);
        values_->push_back(v);
      }
      cv_->notify_all();
      if (v == "gen1" && !readded_) {
        readded_ = true;
        ref_.RemoveValueListener(this);
        ref_.AddValueListener(this);
      }
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    DatabaseReference ref_;
    std::mutex* mu_;
    std::condition_variable* cv_;
    std::vector<std::string>* values_;
    bool readded_ = false;
  };

  DatabaseReference ref = db_->GetReference("readd_same");
  ReaddingListener listener(ref, &mu, &cv, &values);
  ref.AddValueListener(&listener);
  FlushScheduler();

  ref.SetValue("gen1");
  FlushScheduler();
  // Flush again so queued RemoveEventCallback(gen1) and AddEventCallback(gen2)
  // both execute before writing gen2.
  FlushScheduler();

  ref.SetValue("gen2");
  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return !values.empty() && values.back() == "gen2"; });
  }
  EXPECT_EQ(values.back(), "gen2");

  ref.RemoveValueListener(&listener);
  FlushScheduler();
  EXPECT_EQ(db_->DrainingRegistrationCountForTesting(), 0u);
}

TEST_F(ListenerLifetimeTest,
       RemoveAllValuePreservesChildGetValueAndKeepSynced) {
  class CountingValueListener : public ValueListener {
   public:
    void OnValueChanged(const DataSnapshot&) override {
      count.fetch_add(1, std::memory_order_acq_rel);
    }
    void OnCancelled(const Error&, const char*) override {}
    std::atomic<int> count{0};
  };
  class CountingChildListener : public ChildListener {
   public:
    void OnChildAdded(const DataSnapshot&, const char*) override {
      added_count.fetch_add(1, std::memory_order_acq_rel);
    }
    void OnChildChanged(const DataSnapshot&, const char*) override {}
    void OnChildMoved(const DataSnapshot&, const char*) override {}
    void OnChildRemoved(const DataSnapshot&) override {}
    void OnCancelled(const Error&, const char*) override {}
    std::atomic<int> added_count{0};
  };

  // Part 1: RemoveAllValueListeners preserves ChildListener, GetValue, and
  // KeepSynced on the same QuerySpec.
  {
    DatabaseReference ref = db_->GetReference("preserve_after_value_remove");
    CountingValueListener v_listener;
    CountingChildListener c_listener;

    ref.AddValueListener(&v_listener);
    ref.AddChildListener(&c_listener);
    ref.SetKeepSynchronized(true);
    Future<DataSnapshot> get_future = ref.GetValue();
    FlushScheduler();

    ref.RemoveAllValueListeners();
    FlushScheduler();

    // Write a map at ref so offline local_snap becomes complete and raises
    // both ChildAdded (for ChildListener) and Value (for GetValue).
    ref.SetValue(
        Variant(std::map<Variant, Variant>{std::make_pair("k1", "v1")}));
    FlushScheduler();

    EXPECT_EQ(v_listener.count.load(std::memory_order_acquire), 0);
    EXPECT_EQ(c_listener.added_count.load(std::memory_order_acquire), 1);
    ASSERT_EQ(get_future.status(), kFutureStatusComplete);
    EXPECT_EQ(get_future.error(), kErrorNone);
    ASSERT_NE(get_future.result(), nullptr);
    EXPECT_EQ(get_future.result()->Child("k1").value(), Variant("v1"));

    // Flush again so SingleValueEventRegistration's scheduled self-removal
    // runs.
    FlushScheduler();

    ref.RemoveChildListener(&c_listener);
    FlushScheduler();
    // KeepSynced must still keep the SyncTree non-empty.
    EXPECT_FALSE(ServerSyncTreeIsEmpty());

    ref.SetKeepSynchronized(false);
    FlushScheduler();
    EXPECT_TRUE(ServerSyncTreeIsEmpty());
  }

  // Part 2: Symmetric test for RemoveAllChildListeners preserving
  // ValueListener, GetValue, and KeepSynced.
  {
    DatabaseReference ref = db_->GetReference("preserve_after_child_remove");
    CountingValueListener v_listener;
    CountingChildListener c_listener;

    ref.AddValueListener(&v_listener);
    ref.AddChildListener(&c_listener);
    ref.SetKeepSynchronized(true);
    Future<DataSnapshot> get_future = ref.GetValue();
    FlushScheduler();

    ref.RemoveAllChildListeners();
    FlushScheduler();

    ref.SetValue(
        Variant(std::map<Variant, Variant>{std::make_pair("k2", "v2")}));
    FlushScheduler();

    EXPECT_EQ(c_listener.added_count.load(std::memory_order_acquire), 0);
    EXPECT_GE(v_listener.count.load(std::memory_order_acquire), 1);
    ASSERT_EQ(get_future.status(), kFutureStatusComplete);
    EXPECT_EQ(get_future.error(), kErrorNone);
    ASSERT_NE(get_future.result(), nullptr);
    EXPECT_EQ(get_future.result()->Child("k2").value(), Variant("v2"));

    FlushScheduler();

    ref.RemoveValueListener(&v_listener);
    FlushScheduler();
    EXPECT_FALSE(ServerSyncTreeIsEmpty());

    ref.SetKeepSynchronized(false);
    FlushScheduler();
    EXPECT_TRUE(ServerSyncTreeIsEmpty());
  }
}

TEST_F(ListenerLifetimeTest, RapidAddRemoveReuseAddressStress) {
  class TouchingValueListener : public ValueListener {
   public:
    void OnValueChanged(const DataSnapshot&) override {
      hits_.fetch_add(1, std::memory_order_relaxed);
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::atomic<int> hits_{0};
  };
  class TouchingChildListener : public ChildListener {
   public:
    void OnChildAdded(const DataSnapshot&, const char*) override {
      hits_.fetch_add(1, std::memory_order_relaxed);
    }
    void OnChildChanged(const DataSnapshot&, const char*) override {
      hits_.fetch_add(1, std::memory_order_relaxed);
    }
    void OnChildMoved(const DataSnapshot&, const char*) override {}
    void OnChildRemoved(const DataSnapshot&) override {}
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::atomic<int> hits_{0};
  };

  constexpr int kCallerThreads = 4;
  constexpr int kIterationsPerThread = 500;
  std::atomic<bool> stop_writing{false};

  std::thread writer([&]() {
    DatabaseReference write_ref = db_->GetReference("stress");
    int seq = 0;
    while (!stop_writing.load(std::memory_order_acquire)) {
      std::string child_key = "k" + std::to_string(seq % 4);
      write_ref.Child(child_key).SetValue(seq++);
      std::this_thread::yield();
    }
  });

  std::vector<std::thread> callers;
  callers.reserve(kCallerThreads);
  for (int t = 0; t < kCallerThreads; ++t) {
    callers.emplace_back([&]() {
      DatabaseReference ref = db_->GetReference("stress");
      for (int i = 0; i < kIterationsPerThread; ++i) {
        auto* vl = new TouchingValueListener();
        auto* cl = new TouchingChildListener();
        ref.AddValueListener(vl);
        ref.AddChildListener(cl);
        ref.RemoveValueListener(vl);
        delete vl;
        ref.RemoveChildListener(cl);
        delete cl;
      }
    });
  }

  for (auto& t : callers) {
    t.join();
  }
  stop_writing.store(true, std::memory_order_release);
  writer.join();
  FlushScheduler();

  EXPECT_EQ(db_->DrainingRegistrationCountForTesting(), 0u);
}

TEST_F(ListenerLifetimeTest, ServerCancelRacesWithCallerRemoveAndDelete) {
  std::mutex mu;
  std::condition_variable cv;
  bool in_on_cancelled = false;
  bool release = false;
  int observed = 0;

  class BlockingCancelListener : public ValueListener {
   public:
    BlockingCancelListener(std::mutex* mu, std::condition_variable* cv,
                           bool* in_on_cancelled, bool* release, int* observed)
        : mu_(mu),
          cv_(cv),
          in_on_cancelled_(in_on_cancelled),
          release_(release),
          observed_(observed) {}
    void OnValueChanged(const DataSnapshot&) override {}
    void OnCancelled(const Error&, const char*) override {
      {
        std::lock_guard<std::mutex> lock(*mu_);
        *in_on_cancelled_ = true;
      }
      cv_->notify_all();
      std::unique_lock<std::mutex> lock(*mu_);
      cv_->wait(lock, [this]() { return *release_; });
      *observed_ = sentinel_;
    }

   private:
    std::mutex* mu_;
    std::condition_variable* cv_;
    bool* in_on_cancelled_;
    bool* release_;
    int* observed_;
    int sentinel_ = 909;
  };

  DatabaseReference ref = db_->GetReference("server_cancel_race");
  auto* listener = new BlockingCancelListener(&mu, &cv, &in_on_cancelled,
                                              &release, &observed);
  ref.AddValueListener(listener);
  FlushScheduler();

  // Mirror PersistentConnection::OnListenRevoked: remove the provider listen
  // first, then remove registrations from SyncTree with a cancel error.
  Repo* repo = db_->repo();
  repo->scheduler().Schedule([repo]() {
    QuerySpec spec(Path("server_cancel_race"));
    repo->connection()->Unlisten(spec);
    std::vector<Event> cancel_events =
        repo->server_sync_tree()->RemoveAllEventRegistrations(
            spec, kErrorPermissionDenied);
    repo->PostEvents(cancel_events);
  });

  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return in_on_cancelled; });
  }
  EXPECT_EQ(db_->DrainingRegistrationCountForTesting(), 1u);

  std::atomic<bool> remover_started{false};
  std::atomic<bool> remover_done{false};
  std::thread remover([&]() {
    remover_started.store(true, std::memory_order_release);
    ref.RemoveValueListener(listener);
    delete listener;
    remover_done.store(true, std::memory_order_release);
  });

  while (!remover_started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  for (int i = 0; i < 16; ++i) {
    std::this_thread::yield();
  }
  EXPECT_FALSE(remover_done.load(std::memory_order_acquire));

  {
    std::lock_guard<std::mutex> lock(mu);
    release = true;
  }
  cv.notify_all();

  remover.join();
  FlushScheduler();

  EXPECT_TRUE(remover_done.load(std::memory_order_acquire));
  EXPECT_EQ(observed, 909);
  EXPECT_EQ(db_->DrainingRegistrationCountForTesting(), 0u);
}

TEST_F(ListenerLifetimeTest, ReAddInsideOnCancelled) {
  std::mutex mu;
  std::condition_variable cv;
  int cancelled_count = 0;
  std::string last_value;

  class ReAddOnCancelListener : public ValueListener {
   public:
    ReAddOnCancelListener(DatabaseReference ref, std::mutex* mu,
                          std::condition_variable* cv, int* cancelled_count,
                          std::string* last_value)
        : ref_(std::move(ref)),
          mu_(mu),
          cv_(cv),
          cancelled_count_(cancelled_count),
          last_value_(last_value) {}

    void OnValueChanged(const DataSnapshot& snapshot) override {
      std::lock_guard<std::mutex> lock(*mu_);
      if (snapshot.value().is_string()) {
        *last_value_ = snapshot.value().string_value();
      }
      cv_->notify_all();
    }

    void OnCancelled(const Error&, const char*) override {
      // BeginServerCancel already vacated the active slot, so re-adding this
      // listener must succeed cleanly without duplicate registration rejection.
      ref_.AddValueListener(this);
      std::lock_guard<std::mutex> lock(*mu_);
      ++(*cancelled_count_);
      cv_->notify_all();
    }

   private:
    DatabaseReference ref_;
    std::mutex* mu_;
    std::condition_variable* cv_;
    int* cancelled_count_;
    std::string* last_value_;
  };

  DatabaseReference ref = db_->GetReference("readd_on_cancel");
  ReAddOnCancelListener listener(ref, &mu, &cv, &cancelled_count, &last_value);
  ref.AddValueListener(&listener);
  FlushScheduler();

  Repo* repo = db_->repo();
  repo->scheduler().Schedule([repo]() {
    QuerySpec spec(Path("readd_on_cancel"));
    repo->connection()->Unlisten(spec);
    std::vector<Event> cancel_events =
        repo->server_sync_tree()->RemoveAllEventRegistrations(
            spec, kErrorPermissionDenied);
    repo->PostEvents(cancel_events);
  });

  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return cancelled_count == 1; });
  }
  FlushScheduler();

  ref.SetValue("after_cancel_readd");
  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return last_value == "after_cancel_readd"; });
  }
  EXPECT_EQ(cancelled_count, 1);
  EXPECT_EQ(last_value, "after_cancel_readd");

  ref.RemoveValueListener(&listener);
  FlushScheduler();
  EXPECT_EQ(db_->DrainingRegistrationCountForTesting(), 0u);
}

TEST_F(ListenerLifetimeTest,
       RunTransactionDestroyedBeforeExecutionFreesContext) {
  std::mutex mu;
  std::condition_variable cv;
  bool blocker_entered = false;
  bool release_blocker = false;

  // Hold the scheduler thread on a latch without acquiring Repo::ThisRefLock so
  // a subsequent RunTransaction task stays queued behind it, then shut down
  // DatabaseInternal before the transaction executes.
  db_->repo()->scheduler().Schedule([&]() {
    {
      std::lock_guard<std::mutex> lock(mu);
      blocker_entered = true;
    }
    cv.notify_all();
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return release_blocker; });
  });

  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return blocker_entered; });
  }

  struct DestructorTracker {
    explicit DestructorTracker(std::atomic<int>* count) : count(count) {}
    ~DestructorTracker() { count->fetch_add(1, std::memory_order_acq_rel); }
    std::atomic<int>* count;
  };

  std::atomic<int> dtor_count{0};
  std::atomic<int> tx_calls{0};
  {
    auto tracker = std::make_shared<DestructorTracker>(&dtor_count);
    DatabaseReference ref = db_->GetReference("tx_unstarted");
    (void)ref.RunTransaction([tracker, &tx_calls](MutableData* data) {
      tx_calls.fetch_add(1, std::memory_order_acq_rel);
      data->set_value(1);
      return kTransactionResultSuccess;
    });
  }

  // Start Shutdown() on another thread and wait deterministically until
  // Repo::Shutdown() has cleared safe_this_ before releasing the blocker,
  // guaranteeing the queued RunTransaction task never runs StartTransaction.
  Repo::ThisRef repo_ref = db_->repo()->this_ref();
  std::thread shutdown_thread([&]() { db_.reset(); });

  while (true) {
    Repo::ThisRefLock lock(&repo_ref);
    if (lock.GetReference() == nullptr) {
      break;
    }
    std::this_thread::yield();
  }

  {
    std::lock_guard<std::mutex> lock(mu);
    release_blocker = true;
  }
  cv.notify_all();
  shutdown_thread.join();

  EXPECT_EQ(tx_calls.load(std::memory_order_acquire), 0);
  EXPECT_EQ(dtor_count.load(std::memory_order_acquire), 1);
}

TEST_F(ListenerLifetimeTest,
       DuplicateValueAndChildListenerRegistrationIgnored) {
  std::atomic<int> value_calls{0};
  std::atomic<int> child_added_calls{0};

  class CountingValueListener : public ValueListener {
   public:
    explicit CountingValueListener(std::atomic<int>* count) : count_(count) {}
    void OnValueChanged(const DataSnapshot&) override {
      count_->fetch_add(1, std::memory_order_acq_rel);
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::atomic<int>* count_;
  };

  class CountingChildListener : public ChildListener {
   public:
    explicit CountingChildListener(std::atomic<int>* count) : count_(count) {}
    void OnChildAdded(const DataSnapshot&, const char*) override {
      count_->fetch_add(1, std::memory_order_acq_rel);
    }
    void OnChildChanged(const DataSnapshot&, const char*) override {}
    void OnChildMoved(const DataSnapshot&, const char*) override {}
    void OnChildRemoved(const DataSnapshot&) override {}
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::atomic<int>* count_;
  };

  CountingValueListener value_listener(&value_calls);
  CountingChildListener child_listener(&child_added_calls);
  DatabaseReference ref = db_->GetReference("duplicate_listener_node");

  // Duplicate registrations on the same Query must be rejected so callbacks
  // fire only once per update and a single removal clears the registration.
  ref.AddValueListener(&value_listener);
  ref.AddValueListener(&value_listener);
  ref.AddChildListener(&child_listener);
  ref.AddChildListener(&child_listener);
  FlushScheduler();

  Variant first_map = Variant::EmptyMap();
  first_map.map()["k1"] = "v1";
  ref.SetValue(first_map);
  FlushScheduler();
  EXPECT_EQ(value_calls.load(std::memory_order_acquire), 1);
  EXPECT_EQ(child_added_calls.load(std::memory_order_acquire), 1);

  ref.Child("k2").SetValue("v2");
  FlushScheduler();
  EXPECT_EQ(value_calls.load(std::memory_order_acquire), 2);
  EXPECT_EQ(child_added_calls.load(std::memory_order_acquire), 2);

  ref.RemoveValueListener(&value_listener);
  ref.RemoveChildListener(&child_listener);
  FlushScheduler();
  EXPECT_TRUE(ServerSyncTreeIsEmpty());
  EXPECT_EQ(db_->DrainingRegistrationCountForTesting(), 0u);

  ref.Child("k3").SetValue("v3");
  FlushScheduler();
  EXPECT_EQ(value_calls.load(std::memory_order_acquire), 2);
  EXPECT_EQ(child_added_calls.load(std::memory_order_acquire), 2);
}

TEST_F(ListenerLifetimeTest, RemoveNullListenerDelegatesToRemoveAllPerKind) {
  std::atomic<int> v1_calls{0};
  std::atomic<int> v2_calls{0};
  std::atomic<int> c1_calls{0};
  std::atomic<int> c2_calls{0};

  class CountingValueListener : public ValueListener {
   public:
    explicit CountingValueListener(std::atomic<int>* count) : count_(count) {}
    void OnValueChanged(const DataSnapshot&) override {
      count_->fetch_add(1, std::memory_order_acq_rel);
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::atomic<int>* count_;
  };

  class CountingChildListener : public ChildListener {
   public:
    explicit CountingChildListener(std::atomic<int>* count) : count_(count) {}
    void OnChildAdded(const DataSnapshot&, const char*) override {
      count_->fetch_add(1, std::memory_order_acq_rel);
    }
    void OnChildChanged(const DataSnapshot&, const char*) override {}
    void OnChildMoved(const DataSnapshot&, const char*) override {}
    void OnChildRemoved(const DataSnapshot&) override {}
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::atomic<int>* count_;
  };

  CountingValueListener v1(&v1_calls);
  CountingValueListener v2(&v2_calls);
  CountingChildListener c1(&c1_calls);
  CountingChildListener c2(&c2_calls);

  DatabaseReference ref = db_->GetReference("null_remove_node");
  ref.AddValueListener(&v1);
  ref.AddValueListener(&v2);
  ref.AddChildListener(&c1);
  ref.AddChildListener(&c2);
  ref.SetKeepSynchronized(true);
  FlushScheduler();

  Variant init_map = Variant::EmptyMap();
  init_map.map()["k1"] = "v1";
  ref.SetValue(init_map);
  FlushScheduler();
  EXPECT_EQ(v1_calls.load(std::memory_order_acquire), 1);
  EXPECT_EQ(v2_calls.load(std::memory_order_acquire), 1);
  EXPECT_EQ(c1_calls.load(std::memory_order_acquire), 1);
  EXPECT_EQ(c2_calls.load(std::memory_order_acquire), 1);

  // RemoveValueListener(nullptr) removes all value listeners while preserving
  // child listeners and KeepSynced.
  ref.RemoveValueListener(nullptr);
  FlushScheduler();
  EXPECT_FALSE(ServerSyncTreeIsEmpty());

  ref.Child("k2").SetValue("v2");
  FlushScheduler();
  EXPECT_EQ(v1_calls.load(std::memory_order_acquire), 1);
  EXPECT_EQ(v2_calls.load(std::memory_order_acquire), 1);
  EXPECT_EQ(c1_calls.load(std::memory_order_acquire), 2);
  EXPECT_EQ(c2_calls.load(std::memory_order_acquire), 2);

  // Re-add v1, then RemoveChildListener(nullptr) removes all child listeners
  // while preserving value listeners and KeepSynced.
  ref.AddValueListener(&v1);
  FlushScheduler();
  const int v1_before_child_remove = v1_calls.load(std::memory_order_acquire);

  ref.RemoveChildListener(nullptr);
  FlushScheduler();
  EXPECT_FALSE(ServerSyncTreeIsEmpty());

  ref.Child("k3").SetValue("v3");
  FlushScheduler();
  EXPECT_EQ(v1_calls.load(std::memory_order_acquire),
            v1_before_child_remove + 1);
  EXPECT_EQ(c1_calls.load(std::memory_order_acquire), 2);
  EXPECT_EQ(c2_calls.load(std::memory_order_acquire), 2);

  ref.RemoveValueListener(&v1);
  ref.SetKeepSynchronized(false);
  FlushScheduler();
  EXPECT_TRUE(ServerSyncTreeIsEmpty());
  EXPECT_EQ(db_->DrainingRegistrationCountForTesting(), 0u);
}

}  // namespace
}  // namespace internal
}  // namespace database
}  // namespace firebase
