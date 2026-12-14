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

#include <atomic>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Firestore/core/src/core/firestore_client.h"
#include "Firestore/core/src/model/delete_mutation.h"
#include "Firestore/core/src/model/document_key.h"
#include "Firestore/core/src/model/mutation.h"
#include "Firestore/core/src/model/precondition.h"
#include "Firestore/core/src/util/async_queue.h"
#include "Firestore/core/src/util/status.h"
#include "app/src/cleanup_notifier.h"
#include "app/src/future_manager.h"
#include "app/src/include/firebase/app.h"
#include "firebase/firestore/firestore_errors.h"
#include "firestore/src/include/firebase/firestore.h"
#include "firestore/src/main/firestore_main.h"
#include "firestore/src/main/listener_main.h"
#include "firestore/src/main/promise_factory_main.h"
#include "firestore/src/main/promise_main.h"
#include "gtest/gtest.h"

namespace firebase {
namespace firestore {
namespace {

AppOptions TestAppOptions() {
  AppOptions options;
  options.set_app_id("1:1234567890:android:0123456789abcdef");
  options.set_api_key("not_a_real_api_key");
  options.set_project_id("firestore-destroy-test");
  return options;
}

class FirestoreDestroyTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    std::string app_name =
        std::string(info->test_suite_name()) + "_" + info->name();
    app_.reset(App::Create(TestAppOptions(), app_name.c_str()));
    ASSERT_NE(app_, nullptr);
  }

  void TearDown() override { app_.reset(); }

  std::unique_ptr<App> app_;
};

// Regression test for https://github.com/firebase/firebase-cpp-sdk/issues/1973.
// Verifies that `firestore_core_` is destroyed before `cleanup_`, so any
// `Promise` objects owned by the core's pending callbacks can unregister from
// `cleanup_` while it is still alive.
TEST_F(FirestoreDestroyTest, CoreDestroyedBeforeCleanupNotifier) {
  auto internal = std::make_unique<FirestoreInternal>(app_.get(), "(default)");
  Settings settings;
  settings.set_persistence_enabled(false);
  internal->set_settings(settings);

  struct CleanupObserver {
    std::weak_ptr<api::Firestore> weak_core;
    bool callback_ran = false;
    bool core_expired_before_cleanup = false;
  };
  CleanupObserver observer;
  observer.weak_core = internal->firestore_core();
  ASSERT_FALSE(observer.weak_core.expired());

  internal->cleanup().RegisterObject(&observer, [](void* raw) {
    auto* obs = static_cast<CleanupObserver*>(raw);
    obs->callback_ran = true;
    obs->core_expired_before_cleanup = obs->weak_core.expired();
  });

  internal.reset();

  EXPECT_TRUE(observer.callback_ran);
  EXPECT_TRUE(observer.core_expired_before_cleanup);
}

// Regression test for https://github.com/firebase/firebase-cpp-sdk/issues/1973.
// Simulates the exact race where a write's `Promise` registers on `cleanup_`
// after `Firestore::DeleteInternal()` has already called `CleanupAll()` and
// before `firestore_core_->Dispose()` runs. When `~FirestoreInternal()` tears
// down `firestore_core_`, the pending write's `Promise` must still unregister
// against a live `CleanupNotifier` and release its handle against a live
// `FutureManager`.
TEST_F(FirestoreDestroyTest, DestroyAfterCleanupAllWithPendingWritePromise) {
  enum class TestApi {
    kWrite = 0,
    kCount,
  };

  auto internal = std::make_unique<FirestoreInternal>(app_.get(), "(default)");
  Settings settings;
  settings.set_persistence_enabled(false);
  internal->set_settings(settings);

  // Configure the Firestore client and keep writes pending in SyncEngine by
  // disabling the network.
  internal->firestore_core()->DisableNetwork(nullptr);
  {
    std::promise<void> network_disabled;
    internal->firestore_core()->worker_queue()->Enqueue(
        [&network_disabled] { network_disabled.set_value(); });
    network_disabled.get_future().wait();
  }

  // Simulate `Firestore::DeleteInternal()` running `CleanupAll()`, which sets
  // `cleaned_up_` on `cleanup_` before `delete internal_` runs.
  internal->cleanup().CleanupAll();

  // Simulate a `Promise` registered on `cleanup_` in the window between
  // `CleanupAll()` and `firestore_core_->Dispose()`, held inside a pending
  // write callback in `SyncEngine`.
  {
    PromiseFactory<TestApi> factory(&internal->cleanup(),
                                    &internal->future_manager());
    auto promise = factory.CreatePromise<void>(TestApi::kWrite);
    std::vector<model::Mutation> mutations;
    mutations.push_back(
        model::DeleteMutation(model::DocumentKey::FromPathString("col/doc"),
                              model::Precondition::None()));
    internal->firestore_core()->client()->WriteMutations(
        std::move(mutations), StatusCallbackWithPromise(promise));

    // Wait for `WriteMutations` to install the callback in `SyncEngine` while
    // `promise` is still in scope, then let the local `promise` and `factory`
    // go out of scope so the only remaining copy lives inside
    // `firestore_core_`.
    std::promise<void> write_queued;
    internal->firestore_core()->worker_queue()->Enqueue(
        [&write_queued] { write_queued.set_value(); });
    write_queued.get_future().wait();
  }

  // Must release `firestore_core_` (destroying the pending write's `Promise`)
  // before destroying `cleanup_` and `future_manager_`.
  internal.reset();
}

// Exercises deleting a public `Firestore` instance while multiple writes are in
// flight with the network disabled.
TEST_F(FirestoreDestroyTest, DeletePublicFirestoreWithInFlightWrites) {
  InitResult init_result = kInitResultFailedMissingDependency;
  std::unique_ptr<Firestore> firestore(
      Firestore::GetInstance(app_.get(), &init_result));
  ASSERT_EQ(init_result, kInitResultSuccess);
  ASSERT_NE(firestore, nullptr);

  Settings settings;
  settings.set_persistence_enabled(false);
  firestore->set_settings(settings);
  Future<void> disable_future = firestore->DisableNetwork();
  ASSERT_TRUE(disable_future.Wait(FutureBase::kWaitTimeoutInfinite));
  ASSERT_EQ(disable_future.error(), Error::kErrorOk);

  DocumentReference doc = firestore->Document("col/doc");
  Future<void> set_future =
      doc.Set(MapFieldValue{{"key", FieldValue::String("value")}});
  Future<void> update_future =
      doc.Update(MapFieldValue{{"key", FieldValue::String("updated")}});
  WriteBatch batch = firestore->batch();
  batch.Set(doc, MapFieldValue{{"batch", FieldValue::Integer(1)}});
  Future<void> batch_future = batch.Commit();
  Future<void> wait_future = firestore->WaitForPendingWrites();

  // Delete Firestore immediately while all writes are still pending.
  firestore.reset();

  // Previously held futures should remain safe to inspect and destroy after
  // Firestore is gone.
  EXPECT_EQ(set_future.status(), kFutureStatusInvalid);
  EXPECT_EQ(update_future.status(), kFutureStatusInvalid);
  EXPECT_EQ(batch_future.status(), kFutureStatusInvalid);
  EXPECT_EQ(wait_future.status(), kFutureStatusInvalid);
}

// Verifies that copying, moving, assigning, completing, failing, inspecting,
// and destroying `Promise` instances concurrently with
// `CleanupNotifier::CleanupAll()` (including concurrent `PromiseFactory`
// teardown) neither races nor deadlocks.
TEST(FirestorePromiseTest, ConcurrentOperationsAndCleanupAll) {
  enum class TestApi {
    kVoid = 0,
    kInt,
    kError,
    kEphemeral,
    kCount,
  };
  enum class DetachedApi {
    kWrite = 0,
    kCount,
  };

  constexpr int kIterations = 50;
  for (int i = 0; i < kIterations; ++i) {
    CleanupNotifier cleanup;
    FutureManager future_manager;
    Future<void> void_future;
    Future<int> int_future;
    Future<void> error_future;

    auto factory =
        std::make_unique<PromiseFactory<TestApi>>(&cleanup, &future_manager);
    auto* raw_factory = factory.get();
    cleanup.RegisterObject(&factory, [](void* raw) {
      static_cast<std::unique_ptr<PromiseFactory<TestApi>>*>(raw)->reset();
    });

    auto detached_factory = std::make_unique<PromiseFactory<DetachedApi>>(
        &cleanup, &future_manager);
    auto* raw_detached_factory = detached_factory.get();
    cleanup.RegisterObject(&detached_factory, [](void* raw) {
      static_cast<std::unique_ptr<PromiseFactory<DetachedApi>>*>(raw)->reset();
    });

    auto void_promise = raw_factory->CreatePromise<void>(TestApi::kVoid);
    auto int_promise = raw_factory->CreatePromise<int>(TestApi::kInt);
    auto error_promise = raw_factory->CreatePromise<void>(TestApi::kError);
    auto ephemeral_promise =
        raw_factory->CreatePromise<void>(TestApi::kEphemeral);
    auto detached_promise =
        raw_detached_factory->CreatePromise<void>(DetachedApi::kWrite);

    void_future = void_promise.future();
    int_future = int_promise.future();
    error_future = error_promise.future();

    std::atomic<bool> start{false};

    std::thread worker([&start, vp = std::move(void_promise),
                        ip = std::move(int_promise),
                        ep = std::move(error_promise),
                        dp = std::move(detached_promise),
                        eph = std::move(ephemeral_promise)]() mutable {
      while (!start.load(std::memory_order_acquire)) {
      }

      // Race final Promise destruction directly against CleanupAll().
      {
        auto drop = std::move(eph);
        (void)drop;
      }

      // Race copy, move, copy-assignment, self-assignment, move-assignment, and
      // future() against CleanupAll().
      Promise<void> vp_copy(vp);
      Promise<void> vp_moved(std::move(vp_copy));
      vp_copy.SetValue();
      vp_copy.SetError(util::Status(Error::kErrorCancelled, "ignored"));
      EXPECT_EQ(vp_copy.future().status(), kFutureStatusInvalid);

      vp = vp_moved;
      Promise<void>& vp_self_ref = vp;
      vp = vp_self_ref;
      Promise<void> vp_assigned(vp);
      vp_assigned = std::move(vp_moved);
      Future<void> worker_void_future = vp_assigned.future();
      (void)worker_void_future;

      Promise<int> ip_copy(ip);
      ip = ip_copy;
      Future<int> worker_int_future = ip_copy.future();
      (void)worker_int_future;

      vp_assigned.SetValue();
      ip_copy.SetValue(42);
      ep.SetError(util::Status(Error::kErrorCancelled, "cancelled in test"));
      // No external Future is held for `dp` on `detached_factory`, verifying
      // that `SetValue()` keeps its `ReferenceCountedFutureImpl` alive while
      // `detached_factory` is concurrently torn down by `CleanupAll()`.
      dp.SetValue();
    });

    std::thread cleaner([&start, &cleanup]() {
      while (!start.load(std::memory_order_acquire)) {
      }
      cleanup.CleanupAll();
    });

    start.store(true, std::memory_order_release);
    worker.join();
    cleaner.join();

    EXPECT_EQ(factory, nullptr);
    EXPECT_EQ(detached_factory, nullptr);

    if (void_future.status() == kFutureStatusComplete) {
      EXPECT_EQ(void_future.error(), Error::kErrorOk);
    } else {
      EXPECT_EQ(void_future.status(), kFutureStatusPending);
    }

    if (int_future.status() == kFutureStatusComplete) {
      EXPECT_EQ(int_future.error(), Error::kErrorOk);
      ASSERT_NE(int_future.result(), nullptr);
      EXPECT_EQ(*int_future.result(), 42);
    } else {
      EXPECT_EQ(int_future.status(), kFutureStatusPending);
    }

    if (error_future.status() == kFutureStatusComplete) {
      EXPECT_EQ(error_future.error(), Error::kErrorCancelled);
    } else {
      EXPECT_EQ(error_future.status(), kFutureStatusPending);
    }
  }
}

}  // namespace
}  // namespace firestore
}  // namespace firebase
