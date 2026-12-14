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

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "database/src/desktop/core/child_event_registration.h"
#include "database/src/desktop/core/value_event_registration.h"
#include "database/src/desktop/data_snapshot_desktop.h"
#include "database/src/desktop/database_desktop.h"
#include "database/src/desktop/database_reference_desktop.h"
#include "database/src/desktop/view/change.h"
#include "database/src/desktop/view/event.h"
#include "database/src/desktop/view/event_type.h"
#include "database/src/include/firebase/database/common.h"
#include "database/tests/desktop/test/mock_listener.h"
#include "firebase/database/common.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

using ::testing::_;
using ::testing::StrEq;

namespace firebase {
namespace database {
namespace internal {
namespace {

TEST(ValueEventRegistrationTest, RespondsTo) {
  auto registration =
      std::make_shared<ValueEventRegistration>(nullptr, nullptr, QuerySpec());
  EXPECT_FALSE(registration->RespondsTo(kEventTypeChildRemoved));
  EXPECT_FALSE(registration->RespondsTo(kEventTypeChildAdded));
  EXPECT_FALSE(registration->RespondsTo(kEventTypeChildMoved));
  EXPECT_FALSE(registration->RespondsTo(kEventTypeChildChanged));
  EXPECT_TRUE(registration->RespondsTo(kEventTypeValue));
  EXPECT_FALSE(registration->RespondsTo(kEventTypeError));
}

TEST(ValueEventRegistrationTest, CreateEvent) {
  auto registration =
      std::make_shared<ValueEventRegistration>(nullptr, nullptr, QuerySpec());
  Variant variant = std::map<Variant, Variant>{
      std::make_pair(".value", 100),
      std::make_pair(".priority", 200),
  };
  IndexedVariant change_variant(variant, QueryParams());
  Change change(kEventTypeValue, change_variant, "new");
  QuerySpec query_spec;
  query_spec.path = Path("change/path");
  Event event = registration->GenerateEvent(change, query_spec);
  EXPECT_EQ(event.type, kEventTypeValue);
  EXPECT_EQ(event.event_registration, registration);
  EXPECT_EQ(event.snapshot->GetValue().int64_value(), 100);
  EXPECT_EQ(event.snapshot->GetPriority().int64_value(), 200);
  EXPECT_EQ(event.snapshot->path(), Path("change/path/new"));
  EXPECT_STREQ(event.prev_name.c_str(), "");
  EXPECT_EQ(event.error, kErrorNone);
  EXPECT_EQ(event.path, Path());
}

TEST(ValueEventRegistrationTest, FireEvent) {
  MockValueListener listener;
  auto registration =
      std::make_shared<ValueEventRegistration>(nullptr, &listener, QuerySpec());
  DataSnapshotInternal snapshot(nullptr, Variant(), QuerySpec());
  Event event(kEventTypeValue, registration, snapshot);
  EXPECT_CALL(listener, OnValueChanged(_));
  registration->FireEvent(event);
}

TEST(ValueEventRegistrationTest, FireEventCancel) {
  MockValueListener listener;
  auto registration =
      std::make_shared<ValueEventRegistration>(nullptr, &listener, QuerySpec());
  EXPECT_CALL(listener, OnCancelled(kErrorDisconnected, _));
  registration->FireCancelEvent(kErrorDisconnected);
}

TEST(ValueEventRegistrationTest, MatchesListener) {
  MockValueListener right_listener;
  MockValueListener wrong_listener;
  MockChildListener wrong_type_listener;
  auto registration = std::make_shared<ValueEventRegistration>(
      nullptr, &right_listener, QuerySpec());
  EXPECT_TRUE(registration->MatchesListener(&right_listener));
  EXPECT_FALSE(registration->MatchesListener(&wrong_listener));
  EXPECT_FALSE(registration->MatchesListener(&wrong_type_listener));
}

TEST(ChildEventRegistrationTest, RespondsTo) {
  auto registration =
      std::make_shared<ChildEventRegistration>(nullptr, nullptr, QuerySpec());
  EXPECT_TRUE(registration->RespondsTo(kEventTypeChildRemoved));
  EXPECT_TRUE(registration->RespondsTo(kEventTypeChildAdded));
  EXPECT_TRUE(registration->RespondsTo(kEventTypeChildMoved));
  EXPECT_TRUE(registration->RespondsTo(kEventTypeChildChanged));
  EXPECT_FALSE(registration->RespondsTo(kEventTypeValue));
  EXPECT_FALSE(registration->RespondsTo(kEventTypeError));
}

TEST(ChildEventRegistrationTest, CreateEvent) {
  auto registration =
      std::make_shared<ChildEventRegistration>(nullptr, nullptr, QuerySpec());
  Variant variant = std::map<Variant, Variant>{
      std::make_pair(".value", 100),
      std::make_pair(".priority", 200),
  };
  IndexedVariant change_variant(variant, QueryParams());
  Change change(kEventTypeChildAdded, change_variant, "new");
  QuerySpec query_spec;
  query_spec.path = Path("change/path");
  Event event = registration->GenerateEvent(change, query_spec);
  EXPECT_EQ(event.type, kEventTypeChildAdded);
  EXPECT_EQ(event.event_registration, registration);
  EXPECT_EQ(event.snapshot->GetValue().int64_value(), 100);
  EXPECT_EQ(event.snapshot->GetPriority().int64_value(), 200);
  EXPECT_EQ(event.snapshot->path(), Path("change/path/new"));
  EXPECT_STREQ(event.prev_name.c_str(), "");
  EXPECT_EQ(event.error, kErrorNone);
  EXPECT_EQ(event.path, Path());
}

TEST(ChildEventRegistrationTest, FireChildAddedEvent) {
  MockChildListener listener;
  auto registration =
      std::make_shared<ChildEventRegistration>(nullptr, &listener, QuerySpec());
  DataSnapshotInternal snapshot(nullptr, Variant(), QuerySpec());
  Event event(kEventTypeChildAdded, registration, snapshot,
              "Apples and bananas");
  EXPECT_CALL(listener, OnChildAdded(_, StrEq("Apples and bananas")));
  registration->FireEvent(event);
}

TEST(ChildEventRegistrationTest, FireChildChangedEvent) {
  MockChildListener listener;
  auto registration =
      std::make_shared<ChildEventRegistration>(nullptr, &listener, QuerySpec());
  DataSnapshotInternal snapshot(nullptr, Variant(), QuerySpec());
  Event event(kEventTypeChildChanged, registration, snapshot,
              "Upples and banunus");
  EXPECT_CALL(listener, OnChildChanged(_, StrEq("Upples and banunus")));
  registration->FireEvent(event);
}

TEST(ChildEventRegistrationTest, FireChildMovedEvent) {
  MockChildListener listener;
  auto registration =
      std::make_shared<ChildEventRegistration>(nullptr, &listener, QuerySpec());
  DataSnapshotInternal snapshot(nullptr, Variant(), QuerySpec());
  Event event(kEventTypeChildMoved, registration, snapshot,
              "Epples and banenes");
  EXPECT_CALL(listener, OnChildMoved(_, StrEq("Epples and banenes")));
  registration->FireEvent(event);
}

TEST(ChildEventRegistrationTest, FireChildRemovedEvent) {
  MockChildListener listener;
  auto registration =
      std::make_shared<ChildEventRegistration>(nullptr, &listener, QuerySpec());
  DataSnapshotInternal snapshot(nullptr, Variant(), QuerySpec());
  Event event(kEventTypeChildRemoved, registration, snapshot);
  EXPECT_CALL(listener, OnChildRemoved(_));
  registration->FireEvent(event);
}

TEST(ChildEventRegistrationTest, FireEventCancel) {
  MockChildListener listener;
  auto registration =
      std::make_shared<ChildEventRegistration>(nullptr, &listener, QuerySpec());
  EXPECT_CALL(listener, OnCancelled(kErrorDisconnected, _));
  registration->FireCancelEvent(kErrorDisconnected);
}

TEST(ChildEventRegistrationTest, MatchesListener) {
  MockChildListener right_listener;
  MockChildListener wrong_listener;
  MockValueListener wrong_type_listener;
  auto registration = std::make_shared<ChildEventRegistration>(
      nullptr, &right_listener, QuerySpec());
  EXPECT_TRUE(registration->MatchesListener(&right_listener));
  EXPECT_FALSE(registration->MatchesListener(&wrong_listener));
  EXPECT_FALSE(registration->MatchesListener(&wrong_type_listener));
}

TEST(EventRegistrationTest, CancelAndWaitBlocksNonCallbackThreadUntilExit) {
  std::mutex mu;
  std::condition_variable cv;
  bool entered = false;
  bool release = false;
  std::atomic<bool> cancel_returned{false};
  int observed_value = 0;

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
      // Access member right before returning to prove listener is still alive.
      *observed_ = sentinel_;
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::mutex* mu_;
    std::condition_variable* cv_;
    bool* entered_;
    bool* release_;
    int* observed_;
    int sentinel_ = 42;
  };

  auto* listener =
      new BlockingValueListener(&mu, &cv, &entered, &release, &observed_value);
  auto registration =
      std::make_shared<ValueEventRegistration>(nullptr, listener, QuerySpec());
  DataSnapshotInternal snapshot(nullptr, Variant(), QuerySpec());
  Event event(kEventTypeValue, registration, snapshot);

  std::thread callback_thread(
      [registration, event]() { registration->SafelyFireEvent(event); });

  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&entered]() { return entered; });
  }

  std::thread cancel_thread([registration, listener, &cancel_returned]() {
    registration->CancelAndWait();
    cancel_returned.store(true, std::memory_order_release);
    delete listener;
  });

  // Spin briefly until CancelAndWait() has acquired state_mutex_ and marked
  // status_ = kRemoved before waiting on state_cv_.
  while (!registration->IsRemoved()) {
    std::this_thread::yield();
  }
  EXPECT_FALSE(cancel_returned.load(std::memory_order_acquire));

  {
    std::lock_guard<std::mutex> lock(mu);
    release = true;
  }
  cv.notify_all();

  cancel_thread.join();
  callback_thread.join();

  EXPECT_TRUE(cancel_returned.load(std::memory_order_acquire));
  EXPECT_EQ(observed_value, 42);
}

TEST(EventRegistrationTest, CancelAndWaitReentrantSelfRemovalAndDelete) {
  int value_calls = 0;
  class SelfDeletingValueListener : public ValueListener {
   public:
    explicit SelfDeletingValueListener(int* calls) : calls_(calls) {}
    void set_registration(std::shared_ptr<EventRegistration> reg) {
      reg_ = std::move(reg);
    }
    void OnValueChanged(const DataSnapshot&) override {
      ++(*calls_);
      auto reg = std::move(reg_);
      reg->CancelAndWait();
      delete this;
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    int* calls_;
    std::shared_ptr<EventRegistration> reg_;
  };

  auto* value_listener = new SelfDeletingValueListener(&value_calls);
  auto value_reg = std::make_shared<ValueEventRegistration>(
      nullptr, value_listener, QuerySpec());
  value_listener->set_registration(value_reg);
  DataSnapshotInternal snapshot(nullptr, Variant(), QuerySpec());
  Event value_event(kEventTypeValue, value_reg, snapshot);
  value_reg->SafelyFireEvent(value_event);
  EXPECT_EQ(value_calls, 1);
  EXPECT_TRUE(value_reg->IsRemoved());
  EXPECT_FALSE(value_reg->HasAnyActiveCallback());

  int child_calls = 0;
  class SelfDeletingChildListener : public ChildListener {
   public:
    explicit SelfDeletingChildListener(int* calls) : calls_(calls) {}
    void set_registration(std::shared_ptr<EventRegistration> reg) {
      reg_ = std::move(reg);
    }
    void OnChildAdded(const DataSnapshot&, const char*) override {
      ++(*calls_);
      auto reg = std::move(reg_);
      reg->CancelAndWait();
      delete this;
    }
    void OnChildChanged(const DataSnapshot&, const char*) override {}
    void OnChildMoved(const DataSnapshot&, const char*) override {}
    void OnChildRemoved(const DataSnapshot&) override {}
    void OnCancelled(const Error&, const char*) override {}

   private:
    int* calls_;
    std::shared_ptr<EventRegistration> reg_;
  };

  auto* child_listener = new SelfDeletingChildListener(&child_calls);
  auto child_reg = std::make_shared<ChildEventRegistration>(
      nullptr, child_listener, QuerySpec());
  child_listener->set_registration(child_reg);
  Event child_event(kEventTypeChildAdded, child_reg, snapshot, "");
  child_reg->SafelyFireEvent(child_event);
  EXPECT_EQ(child_calls, 1);
  EXPECT_TRUE(child_reg->IsRemoved());
  EXPECT_FALSE(child_reg->HasAnyActiveCallback());
}

TEST(EventRegistrationTest, BatchSuppressesSubsequentEventsAfterSelfRemoval) {
  int call_count = 0;
  class SelfRemovingListener : public ValueListener {
   public:
    explicit SelfRemovingListener(int* call_count) : call_count_(call_count) {}
    void set_registration(std::shared_ptr<EventRegistration> reg) {
      reg_ = std::move(reg);
    }
    void OnValueChanged(const DataSnapshot&) override {
      ++(*call_count_);
      auto reg = std::move(reg_);
      reg->CancelAndWait();
      delete this;
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    int* call_count_;
    std::shared_ptr<EventRegistration> reg_;
  };

  auto* listener = new SelfRemovingListener(&call_count);
  auto reg =
      std::make_shared<ValueEventRegistration>(nullptr, listener, QuerySpec());
  listener->set_registration(reg);

  DataSnapshotInternal snapshot(nullptr, Variant(1), QuerySpec());
  std::vector<Event> batch{
      Event(kEventTypeValue, reg, snapshot),
      Event(kEventTypeValue, reg, snapshot),
      Event(kEventTypeValue, reg, snapshot),
  };

  for (const Event& e : batch) {
    e.event_registration->SafelyFireEvent(e);
  }
  EXPECT_EQ(call_count, 1);
}

TEST(EventRegistrationTest, MultiThreadConcurrentCallbackAndSingleCanceller) {
  std::mutex mu;
  std::condition_variable cv;
  int entered_count = 0;
  bool release_t2 = false;
  std::atomic<bool> t1_cancel_returned{false};
  std::atomic<int> t2_finished{0};

  class DualThreadListener : public ValueListener {
   public:
    DualThreadListener(std::mutex* mu, std::condition_variable* cv,
                       int* entered_count, bool* release_t2,
                       std::atomic<bool>* t1_cancel_returned,
                       std::atomic<int>* t2_finished)
        : mu_(mu),
          cv_(cv),
          entered_count_(entered_count),
          release_t2_(release_t2),
          t1_cancel_returned_(t1_cancel_returned),
          t2_finished_(t2_finished) {}

    void set_registration(std::shared_ptr<EventRegistration> reg) {
      reg_ = std::move(reg);
    }

    void OnValueChanged(const DataSnapshot& snapshot) override {
      const int64_t role = snapshot.value().int64_value();
      {
        std::unique_lock<std::mutex> lock(*mu_);
        ++(*entered_count_);
        cv_->notify_all();
        cv_->wait(lock, [this]() { return *entered_count_ == 2; });
      }
      if (role == 1) {
        // Thread 1 cancels from inside its own callback; must wait for thread
        // 2 without deadlocking on itself.
        reg_->CancelAndWait();
        t1_cancel_returned_->store(true, std::memory_order_release);
      } else {
        std::unique_lock<std::mutex> lock(*mu_);
        cv_->wait(lock, [this]() { return *release_t2_; });
        t2_finished_->fetch_add(1, std::memory_order_acq_rel);
      }
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::mutex* mu_;
    std::condition_variable* cv_;
    int* entered_count_;
    bool* release_t2_;
    std::atomic<bool>* t1_cancel_returned_;
    std::atomic<int>* t2_finished_;
    std::shared_ptr<EventRegistration> reg_;
  };

  DualThreadListener listener(&mu, &cv, &entered_count, &release_t2,
                              &t1_cancel_returned, &t2_finished);
  auto reg =
      std::make_shared<ValueEventRegistration>(nullptr, &listener, QuerySpec());
  listener.set_registration(reg);

  Event event1(kEventTypeValue, reg,
               DataSnapshotInternal(nullptr, Variant(1), QuerySpec()));
  Event event2(kEventTypeValue, reg,
               DataSnapshotInternal(nullptr, Variant(2), QuerySpec()));

  std::thread t1([reg, event1]() { reg->SafelyFireEvent(event1); });
  std::thread t2([reg, event2]() { reg->SafelyFireEvent(event2); });

  while (!reg->IsRemoved()) {
    std::this_thread::yield();
  }
  EXPECT_FALSE(t1_cancel_returned.load(std::memory_order_acquire));

  {
    std::lock_guard<std::mutex> lock(mu);
    release_t2 = true;
  }
  cv.notify_all();

  t1.join();
  t2.join();

  EXPECT_TRUE(t1_cancel_returned.load(std::memory_order_acquire));
  EXPECT_EQ(t2_finished.load(std::memory_order_acquire), 1);
  EXPECT_FALSE(reg->HasAnyActiveCallback());
}

}  // namespace
}  // namespace internal
}  // namespace database
}  // namespace firebase
