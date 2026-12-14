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

#include "database/src/desktop/database_desktop.h"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "app/src/include/firebase/app.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "database/src/desktop/database_reference_desktop.h"
#include "database/src/desktop/query_desktop.h"
#include "database/src/include/firebase/database.h"
#include "gtest/gtest.h"

namespace firebase {
namespace database {
namespace internal {
namespace {

constexpr char kDefaultDatabaseUrl[] = "https://abc-xyz-123.firebaseio.com";

class DatabaseDesktopTest : public ::testing::Test {
 protected:
  void SetUp() override {
    AppOptions options = firebase::testing::MockAppOptions();
    options.set_database_url(kDefaultDatabaseUrl);
    app_.reset(firebase::testing::CreateApp(options));
  }

  void TearDown() override { app_.reset(); }

  std::unique_ptr<App> app_;
};

TEST_F(DatabaseDesktopTest, PersistenceEnabledDefaultsToFalse) {
  DatabaseInternal db(app_.get());
  EXPECT_FALSE(db.persistence_enabled());
}

TEST_F(DatabaseDesktopTest, PersistenceEnabledPersistsAcrossInstances) {
  {
    DatabaseInternal db(app_.get());
    EXPECT_FALSE(db.persistence_enabled());
    db.SetPersistenceEnabled(true);
    EXPECT_TRUE(db.persistence_enabled());
  }

  // A new DatabaseInternal instance for the same App and URL should retain
  // persistence_enabled_ = true.
  {
    DatabaseInternal db(app_.get());
    EXPECT_TRUE(db.persistence_enabled());
  }
}

TEST_F(DatabaseDesktopTest, SetPersistenceEnabledFalseOverridesTrue) {
  {
    DatabaseInternal db(app_.get());
    db.SetPersistenceEnabled(true);
    EXPECT_TRUE(db.persistence_enabled());
  }
  {
    DatabaseInternal db(app_.get());
    EXPECT_TRUE(db.persistence_enabled());
    db.SetPersistenceEnabled(false);
    EXPECT_FALSE(db.persistence_enabled());
  }
  {
    DatabaseInternal db(app_.get());
    EXPECT_FALSE(db.persistence_enabled());
  }
}

TEST_F(DatabaseDesktopTest, PersistenceEnabledNormalizesUrls) {
  // Set with trailing slash and uppercase host.
  {
    DatabaseInternal db(app_.get(), "https://ABC-XYZ-123.firebaseio.com/");
    db.SetPersistenceEnabled(true);
    EXPECT_TRUE(db.persistence_enabled());
  }

  // Default URL (from AppOptions) should match.
  {
    DatabaseInternal db(app_.get());
    EXPECT_TRUE(db.persistence_enabled());
  }

  // Explicit URL without trailing slash should match.
  {
    DatabaseInternal db(app_.get(), "https://abc-xyz-123.firebaseio.com");
    EXPECT_TRUE(db.persistence_enabled());
  }

  // Omitted scheme defaults to https:// in ParseUrl and should match.
  {
    DatabaseInternal db(app_.get(), "abc-xyz-123.firebaseio.com");
    EXPECT_TRUE(db.persistence_enabled());
  }

  // Subpath on the same host should normalize to the same host URL.
  {
    DatabaseInternal db(app_.get(), "https://abc-xyz-123.firebaseio.com/child");
    EXPECT_TRUE(db.persistence_enabled());
  }

  // Different scheme (http:// vs https://) should NOT match.
  {
    DatabaseInternal db(app_.get(), "http://abc-xyz-123.firebaseio.com");
    EXPECT_FALSE(db.persistence_enabled());
  }
}

TEST_F(DatabaseDesktopTest, PersistenceEnabledInvalidUrlFallback) {
  {
    DatabaseInternal db(app_.get(), "not-a-valid-url");
    db.SetPersistenceEnabled(true);
    EXPECT_TRUE(db.persistence_enabled());
  }
  {
    DatabaseInternal db(app_.get(), "not-a-valid-url");
    EXPECT_TRUE(db.persistence_enabled());
  }
  {
    DatabaseInternal db(app_.get(), "other-invalid-url");
    EXPECT_FALSE(db.persistence_enabled());
  }
}

TEST_F(DatabaseDesktopTest, PersistenceEnabledIsolatedAcrossAppsAndUrls) {
  AppOptions options = firebase::testing::MockAppOptions();
  options.set_database_url(kDefaultDatabaseUrl);
  std::unique_ptr<App> second_app(
      firebase::testing::CreateApp(options, "second_app"));

  {
    DatabaseInternal db(app_.get(), "https://db-one.firebaseio.com");
    db.SetPersistenceEnabled(true);
    EXPECT_TRUE(db.persistence_enabled());
  }

  // Same App, different URL should remain false.
  {
    DatabaseInternal db(app_.get(), "https://db-two.firebaseio.com");
    EXPECT_FALSE(db.persistence_enabled());
  }

  // Different App, same URL should remain false.
  {
    DatabaseInternal db(second_app.get(), "https://db-one.firebaseio.com");
    EXPECT_FALSE(db.persistence_enabled());
  }
}

TEST_F(DatabaseDesktopTest, SetPersistenceEnabledIsNoOpAfterRepoInitialized) {
  // Use an unparseable URL so Repo::Repo returns early without spinning up a
  // network connection or writing to disk, while still initializing repo_.
  constexpr char kLocalOnlyUrl[] = "invalid-url-for-repo-init";

  // Case 1: persistence enabled -> init repo -> attempt to disable -> no-op.
  {
    DatabaseInternal db(app_.get(), kLocalOnlyUrl);
    db.SetPersistenceEnabled(true);
    EXPECT_TRUE(db.persistence_enabled());
    db.GetReference();
    ASSERT_NE(db.repo(), nullptr);

    db.SetPersistenceEnabled(false);
    EXPECT_TRUE(db.persistence_enabled());
  }
  {
    DatabaseInternal db(app_.get(), kLocalOnlyUrl);
    EXPECT_TRUE(db.persistence_enabled());
  }

  // Case 2: persistence disabled -> init repo -> attempt to enable -> no-op.
  constexpr char kLocalOnlyUrl2[] = "invalid-url-for-repo-init-2";
  {
    DatabaseInternal db(app_.get(), kLocalOnlyUrl2);
    EXPECT_FALSE(db.persistence_enabled());
    db.GetReference();
    ASSERT_NE(db.repo(), nullptr);

    db.SetPersistenceEnabled(true);
    EXPECT_FALSE(db.persistence_enabled());
  }
  {
    DatabaseInternal db(app_.get(), kLocalOnlyUrl2);
    EXPECT_FALSE(db.persistence_enabled());
  }
}

TEST_F(DatabaseDesktopTest, PersistenceEnabledClearedWhenAppDestroyed) {
  AppOptions options = firebase::testing::MockAppOptions();
  options.set_database_url(kDefaultDatabaseUrl);

  {
    std::unique_ptr<App> temp_app(
        firebase::testing::CreateApp(options, "ephemeral_app"));
    DatabaseInternal db(temp_app.get());
    db.SetPersistenceEnabled(true);
    EXPECT_TRUE(db.persistence_enabled());
  }

  // Recreating an App with the same name must start with fresh persistence
  // state, matching Android and iOS App lifecycle semantics.
  {
    std::unique_ptr<App> recreated_app(
        firebase::testing::CreateApp(options, "ephemeral_app"));
    DatabaseInternal db(recreated_app.get());
    EXPECT_FALSE(db.persistence_enabled());
  }
}

TEST_F(DatabaseDesktopTest, DatabaseReferenceAndQueryLifecycleAndMoves) {
  DatabaseInternal db(app_.get());
  db.GoOffline();

  DatabaseInternal db2(app_.get(), "https://other-db-lifecycle.firebaseio.com");
  db2.GoOffline();

  // Ensure repos are created for both databases before exercising internal
  // copy/move special members directly.
  (void)db.GetReference();
  (void)db2.GetReference();

  // Exercise QueryInternal default ctor, copy ctor, copy assign (from default,
  // same-Database, cross-Database), move ctor, and move assign.
  {
    QueryInternal q_default;
    QueryInternal q1(&db, QuerySpec(Path("q1")));
    EXPECT_NE(q1.GetValue().status(), kFutureStatusInvalid);
    EXPECT_NE(q1.GetValueLastResult().status(), kFutureStatusInvalid);

    QueryInternal q_copy(q1);
    EXPECT_NE(q_copy.GetValue().status(), kFutureStatusInvalid);
    EXPECT_NE(q_copy.GetValueLastResult().status(), kFutureStatusInvalid);

    // Copy-assign onto default-constructed QueryInternal.
    q_default = q1;
    EXPECT_NE(q_default.GetValue().status(), kFutureStatusInvalid);
    EXPECT_NE(q_default.GetValueLastResult().status(), kFutureStatusInvalid);

    // Cross-Database copy-assign.
    QueryInternal q_other(&db2, QuerySpec(Path("q_other")));
    q_default = q_other;
    EXPECT_NE(q_default.GetValue().status(), kFutureStatusInvalid);
    EXPECT_NE(q_default.GetValueLastResult().status(), kFutureStatusInvalid);

    // Move constructor and move assignment.
    QueryInternal q_moved(std::move(q_copy));
    EXPECT_NE(q_moved.GetValue().status(), kFutureStatusInvalid);
    EXPECT_NE(q_moved.GetValueLastResult().status(), kFutureStatusInvalid);

    QueryInternal q_move_target;
    q_move_target = std::move(q_moved);
    EXPECT_NE(q_move_target.GetValue().status(), kFutureStatusInvalid);
    EXPECT_NE(q_move_target.GetValueLastResult().status(),
              kFutureStatusInvalid);
  }

  // Exercise DatabaseReferenceInternal copy ctor, copy assign (same & cross
  // DB), move ctor, and move assign.
  {
    DatabaseReferenceInternal r1(&db, Path("r1"));
    EXPECT_NE(r1.GetValue().status(), kFutureStatusInvalid);
    EXPECT_NE(r1.SetValue(1).status(), kFutureStatusInvalid);
    EXPECT_NE(r1.GetValueLastResult().status(), kFutureStatusInvalid);
    EXPECT_NE(r1.SetValueLastResult().status(), kFutureStatusInvalid);

    DatabaseReferenceInternal r_copy(r1);
    EXPECT_NE(r_copy.GetValue().status(), kFutureStatusInvalid);
    EXPECT_NE(r_copy.SetValue(2).status(), kFutureStatusInvalid);
    EXPECT_NE(r_copy.GetValueLastResult().status(), kFutureStatusInvalid);
    EXPECT_NE(r_copy.SetValueLastResult().status(), kFutureStatusInvalid);

    // Same-Database copy assignment.
    DatabaseReferenceInternal r_same(&db, Path("r_same"));
    r_same = r1;
    EXPECT_NE(r_same.GetValue().status(), kFutureStatusInvalid);
    EXPECT_NE(r_same.SetValue(3).status(), kFutureStatusInvalid);
    EXPECT_NE(r_same.GetValueLastResult().status(), kFutureStatusInvalid);
    EXPECT_NE(r_same.SetValueLastResult().status(), kFutureStatusInvalid);

    // Cross-Database copy assignment.
    DatabaseReferenceInternal r_other(&db2, Path("r_other"));
    r_same = r_other;
    EXPECT_NE(r_same.GetValue().status(), kFutureStatusInvalid);
    EXPECT_NE(r_same.SetValue(4).status(), kFutureStatusInvalid);
    EXPECT_NE(r_same.GetValueLastResult().status(), kFutureStatusInvalid);
    EXPECT_NE(r_same.SetValueLastResult().status(), kFutureStatusInvalid);

    // Move constructor.
    DatabaseReferenceInternal r_moved(std::move(r_copy));
    EXPECT_NE(r_moved.GetValue().status(), kFutureStatusInvalid);
    EXPECT_NE(r_moved.SetValue(5).status(), kFutureStatusInvalid);
    EXPECT_NE(r_moved.GetValueLastResult().status(), kFutureStatusInvalid);
    EXPECT_NE(r_moved.SetValueLastResult().status(), kFutureStatusInvalid);

    // Move assignment (cross-Database).
    r_same = std::move(r_moved);
    EXPECT_NE(r_same.GetValue().status(), kFutureStatusInvalid);
    EXPECT_NE(r_same.SetValue(6).status(), kFutureStatusInvalid);
    EXPECT_NE(r_same.GetValueLastResult().status(), kFutureStatusInvalid);
    EXPECT_NE(r_same.SetValueLastResult().status(), kFutureStatusInvalid);
  }

  // Run 1,000 stack-reused construct-operate-destroy cycles verifying orphaned
  // FutureApi slots are reclaimed with zero ASan/LSan leaks or crashes.
  class NoopValueListener : public ValueListener {
   public:
    void OnValueChanged(const DataSnapshot&) override {}
    void OnCancelled(const Error&, const char*) override {}
  };
  NoopValueListener listener;
  for (int i = 0; i < 1000; ++i) {
    DatabaseReference ref = db.GetReference("churn");
    (void)ref.SetValue(i);
    (void)ref.GetValue();
    ref.AddValueListener(&listener);
    ref.RemoveValueListener(&listener);
  }
}

TEST_F(DatabaseDesktopTest, MultiDatabaseIndependentTeardown) {
  constexpr char kUrl1[] = "https://multi-db-one.firebaseio.com";
  constexpr char kUrl2[] = "https://multi-db-two.firebaseio.com";

  std::unique_ptr<Database> db1(Database::GetInstance(app_.get(), kUrl1));
  std::unique_ptr<Database> db2(Database::GetInstance(app_.get(), kUrl2));
  ASSERT_NE(db1, nullptr);
  ASSERT_NE(db2, nullptr);
  db1->GoOffline();
  db2->GoOffline();

  std::mutex mu;
  std::condition_variable cv;
  int db1_value = 0;
  int db2_value = 0;

  class RecordingListener : public ValueListener {
   public:
    RecordingListener(std::mutex* mu, std::condition_variable* cv, int* target)
        : mu_(mu), cv_(cv), target_(target) {}
    void OnValueChanged(const DataSnapshot& snapshot) override {
      if (snapshot.value().is_int64()) {
        std::lock_guard<std::mutex> lock(*mu_);
        *target_ = static_cast<int>(snapshot.value().int64_value());
      }
      cv_->notify_all();
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::mutex* mu_;
    std::condition_variable* cv_;
    int* target_;
  };

  RecordingListener listener1(&mu, &cv, &db1_value);
  RecordingListener listener2(&mu, &cv, &db2_value);

  DatabaseReference ref1 = db1->GetReference("node");
  DatabaseReference ref2 = db2->GetReference("node");
  ref1.AddValueListener(&listener1);
  ref2.AddValueListener(&listener2);

  ref1.SetValue(11);
  ref2.SetValue(22);
  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return db1_value == 11 && db2_value == 22; });
  }

  // Destroy db1 while db2 continues operating on its own independent scheduler.
  ref1.RemoveValueListener(&listener1);
  db1.reset();

  ref2.SetValue(33);
  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return db2_value == 33; });
  }
  EXPECT_EQ(db2_value, 33);

  ref2.RemoveValueListener(&listener2);
  db2.reset();
}

TEST_F(DatabaseDesktopTest, CustomUrlAndTeardownGetDatabaseSemantics) {
  constexpr char kCustomUrl[] = "https://custom-url-semantics.firebaseio.com";
  Database* custom_db = Database::GetInstance(app_.get(), kCustomUrl);
  ASSERT_NE(custom_db, nullptr);
  custom_db->GoOffline();

  DatabaseReference ref = custom_db->GetReference("custom_path");
  EXPECT_EQ(ref.database(), custom_db);

  std::mutex mu;
  std::condition_variable cv;
  bool entered_callback = false;
  bool phase1_complete = false;
  Database* db_before_teardown = nullptr;
  Database* db_during_teardown = custom_db;
  Database* get_instance_from_callback = custom_db;

  class TeardownProbeListener : public ValueListener {
   public:
    TeardownProbeListener(App* app, const char* url, std::mutex* mu,
                          std::condition_variable* cv, bool* entered,
                          bool* phase1, Database** before, Database** during,
                          Database** get_inst)
        : app_(app),
          url_(url),
          mu_(mu),
          cv_(cv),
          entered_(entered),
          phase1_(phase1),
          before_(before),
          during_(during),
          get_inst_(get_inst) {}

    void OnValueChanged(const DataSnapshot& snapshot) override {
      *before_ = snapshot.GetReference().database();
      {
        std::lock_guard<std::mutex> lock(*mu_);
        *entered_ = true;
      }
      cv_->notify_all();
      {
        std::unique_lock<std::mutex> lock(*mu_);
        cv_->wait(lock, [this]() { return *phase1_; });
      }
      // After Phase 1, owner_database_ is null (no deadlock, no resurrection).
      *during_ = snapshot.GetReference().database();
      // Calling GetInstance for the tearing-down URL from the scheduler thread
      // must fail cleanly rather than self-deadlocking.
      *get_inst_ = Database::GetInstance(app_, url_);
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    App* app_;
    const char* url_;
    std::mutex* mu_;
    std::condition_variable* cv_;
    bool* entered_;
    bool* phase1_;
    Database** before_;
    Database** during_;
    Database** get_inst_;
  };

  TeardownProbeListener listener(
      app_.get(), kCustomUrl, &mu, &cv, &entered_callback, &phase1_complete,
      &db_before_teardown, &db_during_teardown, &get_instance_from_callback);
  ref.AddValueListener(&listener);
  ref.SetValue("probe");

  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return entered_callback; });
  }

  std::thread deleter([custom_db]() { delete custom_db; });

  // Wait deterministically until DeleteInternal Phase 1 clears owner_database_.
  while (ref.database() != nullptr) {
    std::this_thread::yield();
  }

  {
    std::lock_guard<std::mutex> lock(mu);
    phase1_complete = true;
  }
  cv.notify_all();
  deleter.join();

  EXPECT_EQ(db_before_teardown, custom_db);
  EXPECT_EQ(db_during_teardown, nullptr);
  EXPECT_EQ(get_instance_from_callback, nullptr);
  EXPECT_FALSE(ref.is_valid());
}

TEST_F(DatabaseDesktopTest,
       ConcurrentGetInstanceWaitsForTeardownWithPersistence) {
  constexpr char kPersistUrl[] =
      "https://concurrent-teardown-persist.firebaseio.com";
  Database* db = Database::GetInstance(app_.get(), kPersistUrl);
  ASSERT_NE(db, nullptr);
  db->set_persistence_enabled(true);
  db->GoOffline();

  std::mutex mu;
  std::condition_variable cv;
  bool in_callback = false;
  bool release_callback = false;

  class BlockingListener : public ValueListener {
   public:
    BlockingListener(std::mutex* mu, std::condition_variable* cv,
                     bool* in_callback, bool* release)
        : mu_(mu), cv_(cv), in_callback_(in_callback), release_(release) {}
    void OnValueChanged(const DataSnapshot&) override {
      {
        std::lock_guard<std::mutex> lock(*mu_);
        *in_callback_ = true;
      }
      cv_->notify_all();
      std::unique_lock<std::mutex> lock(*mu_);
      cv_->wait(lock, [this]() { return *release_; });
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::mutex* mu_;
    std::condition_variable* cv_;
    bool* in_callback_;
    bool* release_;
  };

  BlockingListener listener(&mu, &cv, &in_callback, &release_callback);
  DatabaseReference ref = db->GetReference("persist_node");
  ref.AddValueListener(&listener);
  ref.SetValue("before_teardown");

  // Reaching OnValueChanged guarantees DeferredInitialization() finished and
  // LevelDB is open.
  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return in_callback; });
  }

  std::thread deleter([db]() { delete db; });

  // Wait until Phase 1 marks the slot shutting_down and clears owner_database_.
  while (ref.database() != nullptr) {
    std::this_thread::yield();
  }

  std::atomic<bool> getter_started{false};
  std::atomic<bool> get_instance_returned{false};
  Database* fresh_db = nullptr;
  std::thread getter([&]() {
    getter_started.store(true, std::memory_order_release);
    fresh_db = Database::GetInstance(app_.get(), kPersistUrl);
    get_instance_returned.store(true, std::memory_order_release);
  });

  while (!getter_started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  for (int i = 0; i < 16; ++i) {
    std::this_thread::yield();
  }
  EXPECT_FALSE(get_instance_returned.load(std::memory_order_acquire));

  // Release the callback so deleter completes Shutdown() (closing LevelDB) and
  // notifies DatabasesCv().
  {
    std::lock_guard<std::mutex> lock(mu);
    release_callback = true;
  }
  cv.notify_all();

  deleter.join();
  getter.join();

  ASSERT_TRUE(get_instance_returned.load(std::memory_order_acquire));
  ASSERT_NE(fresh_db, nullptr);
  fresh_db->GoOffline();

  // Verify the fresh Database opened persistence cleanly and reads/writes work.
  std::mutex read_mu;
  std::condition_variable read_cv;
  std::string observed;
  class ReadListener : public ValueListener {
   public:
    ReadListener(std::mutex* mu, std::condition_variable* cv,
                 std::string* observed)
        : mu_(mu), cv_(cv), observed_(observed) {}
    void OnValueChanged(const DataSnapshot& snapshot) override {
      if (snapshot.value().is_string()) {
        std::lock_guard<std::mutex> lock(*mu_);
        *observed_ = snapshot.value().string_value();
      }
      cv_->notify_all();
    }
    void OnCancelled(const Error&, const char*) override {}

   private:
    std::mutex* mu_;
    std::condition_variable* cv_;
    std::string* observed_;
  };

  ReadListener read_listener(&read_mu, &read_cv, &observed);
  DatabaseReference fresh_ref = fresh_db->GetReference("persist_node");
  fresh_ref.AddValueListener(&read_listener);
  fresh_ref.SetValue("after_teardown");
  {
    std::unique_lock<std::mutex> lock(read_mu);
    read_cv.wait(lock, [&]() { return observed == "after_teardown"; });
  }
  EXPECT_EQ(observed, "after_teardown");
  fresh_ref.RemoveValueListener(&read_listener);
  delete fresh_db;
}

TEST_F(DatabaseDesktopTest, InvalidUrlOperationsDoNotCrash) {
  class DummyListener : public ValueListener {
   public:
    void OnValueChanged(const DataSnapshot&) override {}
    void OnCancelled(const Error&, const char*) override {}
  };
  DummyListener listener;

  DatabaseInternal db(app_.get(), "not-a-valid-url");
  DatabaseReference ref = db.GetReference();
  ASSERT_NE(db.repo(), nullptr);
  EXPECT_FALSE(db.repo()->is_initialized());

  db.GoOffline();
  db.GoOnline();
  db.PurgeOutstandingWrites();

  Future<void> set_future = ref.SetValue("ignored");
  EXPECT_EQ(set_future.status(), kFutureStatusComplete);
  EXPECT_NE(set_future.error(), kErrorNone);

  Future<DataSnapshot> get_future = ref.GetValue();
  EXPECT_EQ(get_future.status(), kFutureStatusComplete);
  EXPECT_NE(get_future.error(), kErrorNone);

  ref.SetKeepSynchronized(true);
  ref.AddValueListener(&listener);
  ref.RemoveValueListener(&listener);
  ref.RemoveAllValueListeners();

  DisconnectionHandler* dh = ref.OnDisconnect();
  ASSERT_NE(dh, nullptr);
  EXPECT_EQ(dh->SetValue("x").status(), kFutureStatusComplete);
  delete dh;
}

TEST_F(DatabaseDesktopTest,
       OrphanedGetValueFutureReclamationAndDatabaseTeardownNoDeadlock) {
  constexpr char kUrl[] = "https://future-reclaim-deadlock.firebaseio.com";
  Database* db = Database::GetInstance(app_.get(), kUrl);
  ASSERT_NE(db, nullptr);
  db->GoOffline();

  // Keep a live DatabaseReference across Database teardown so CleanupAll()
  // runs ReleaseFutureApi() while holding DatabaseInternal::cleanup_.mutex_.
  DatabaseReference live_ref = db->GetReference("live_node");

  // Seed a local value so offline GetValue() completes with a DataSnapshot
  // registered on DatabaseInternal::cleanup_.
  {
    std::mutex mu;
    std::condition_variable cv;
    bool written = false;
    class WaitValueListener : public ValueListener {
     public:
      WaitValueListener(std::mutex* mu, std::condition_variable* cv,
                        bool* written)
          : mu_(mu), cv_(cv), written_(written) {}
      void OnValueChanged(const DataSnapshot& snapshot) override {
        if (snapshot.value().is_string() &&
            snapshot.value().string_value() == "seed") {
          std::lock_guard<std::mutex> lock(*mu_);
          *written_ = true;
          cv_->notify_all();
        }
      }
      void OnCancelled(const Error&, const char*) override {}

     private:
      std::mutex* mu_;
      std::condition_variable* cv_;
      bool* written_;
    };
    WaitValueListener waiter(&mu, &cv, &written);
    DatabaseReference seed_ref = live_ref.Child("item");
    seed_ref.AddValueListener(&waiter);
    seed_ref.SetValue("seed");
    {
      std::unique_lock<std::mutex> lock(mu);
      cv.wait(lock, [&]() { return written; });
    }
    seed_ref.RemoveValueListener(&waiter);
  }

  auto wait_for_snapshot = [](const Future<DataSnapshot>& fut) {
    while (fut.status() == kFutureStatusPending) {
      std::this_thread::yield();
    }
    ASSERT_EQ(fut.status(), kFutureStatusComplete);
    ASSERT_EQ(fut.error(), kErrorNone);
    ASSERT_NE(fut.result(), nullptr);
    EXPECT_EQ(fut.result()->value().string_value(), "seed");
  };

  // Complete two GetValue() calls on the same Query (exercising AllocInternal
  // displacing a previous DataSnapshot last_result), then drop the Query and
  // its Future<DataSnapshot> so its ReferenceCountedFutureImpl is orphaned.
  {
    Query q1 = live_ref.Child("item");
    {
      Future<DataSnapshot> first = q1.GetValue();
      wait_for_snapshot(first);
    }
    {
      Future<DataSnapshot> second = q1.GetValue();
      wait_for_snapshot(second);
    }
  }

  // Destroy another Query to trigger CleanupOrphanedFutureApis() and reclaim
  // q1's orphaned ReferenceCountedFutureImpl (destroying its DataSnapshot).
  {
    Query q2 = live_ref.Child("other");
    EXPECT_TRUE(q2.is_valid());
  }

  // Delete Database while live_ref is still in scope. Under TSan, this verifies
  // there is no AB-BA lock-order inversion between CleanupNotifier::mutex_,
  // FutureManager::future_api_mutex_, and ReferenceCountedFutureImpl::mutex_.
  delete db;
  EXPECT_FALSE(live_ref.is_valid());
}

TEST_F(DatabaseDesktopTest,
       ConcurrentAppDeletionAndOtherAppGetInstanceNoDeadlock) {
  for (int i = 0; i < 8; ++i) {
    AppOptions opts1 = firebase::testing::MockAppOptions();
    opts1.set_database_url("https://app1-concurrent-teardown.firebaseio.com");
    AppOptions opts2 = firebase::testing::MockAppOptions();
    opts2.set_database_url("https://app2-concurrent-create.firebaseio.com");

    const std::string name1 = "concurrent_teardown_app1_" + std::to_string(i);
    const std::string name2 = "concurrent_create_app2_" + std::to_string(i);
    std::unique_ptr<App> app1(
        firebase::testing::CreateApp(opts1, name1.c_str()));
    std::unique_ptr<App> app2(
        firebase::testing::CreateApp(opts2, name2.c_str()));

    // Intentionally leave db1 undeleted until after app1 is destroyed so
    // ~App() acquires App/CleanupNotifier locks before calling
    // Database::DeleteInternal() -> DatabasesMutex().
    Database* db1 = Database::GetInstance(app1.get());
    ASSERT_NE(db1, nullptr);
    db1->GoOffline();

    Database* db2_a = nullptr;
    Database* db2_b = nullptr;
    std::thread destroy_app1([&]() { app1.reset(); });
    std::thread create_db2_a(
        [&]() { db2_a = Database::GetInstance(app2.get()); });
    std::thread create_db2_b(
        [&]() { db2_b = Database::GetInstance(app2.get()); });

    destroy_app1.join();
    create_db2_a.join();
    create_db2_b.join();

    ASSERT_NE(db2_a, nullptr);
    EXPECT_EQ(db2_a, db2_b);

    delete db2_a;
    delete db1;
    app2.reset();
  }
}

}  // namespace
}  // namespace internal
}  // namespace database
}  // namespace firebase
