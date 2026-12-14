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
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/src/future_manager.h"
#include "app/src/include/firebase/future.h"
#include "app/src/reference_counted_future_impl.h"
#include "gtest/gtest.h"

namespace firebase {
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

struct TeardownPayload {
  std::function<void()> on_destroy;
  int value = 0;

  TeardownPayload() = default;
  explicit TeardownPayload(int v) : value(v) {}
  ~TeardownPayload() {
    if (on_destroy) {
      on_destroy();
    }
  }
};

TEST(FutureTeardownTest, SelfAssignmentPreservesHandleAndFutureState) {
  ReferenceCountedFutureImpl impl(2);
  SafeFutureHandle<int> safe_handle = impl.SafeAlloc<int>(0);
  FutureHandle handle = safe_handle.get();
  ASSERT_EQ(handle.api(), &impl);
  const FutureHandleId id = handle.id();

  // Copy and move self-assignment on FutureHandle must remain valid no-ops.
  FutureHandle& handle_ref = handle;
  handle = handle_ref;
  EXPECT_EQ(handle.id(), id);
  EXPECT_EQ(handle.api(), &impl);

  handle = std::move(handle_ref);
  EXPECT_EQ(handle.id(), id);
  EXPECT_EQ(handle.api(), &impl);

  // Copy and move self-assignment on FutureBase / Future<T>.
  Future<int> future = MakeFuture(&impl, safe_handle);
  EXPECT_EQ(future.status(), kFutureStatusPending);
  Future<int>& future_ref = future;
  future = future_ref;
  EXPECT_EQ(future.status(), kFutureStatusPending);

  future = std::move(future_ref);
  EXPECT_EQ(future.status(), kFutureStatusPending);

  impl.CompleteWithResult(safe_handle, 0, "", 123);
  EXPECT_EQ(future.status(), kFutureStatusComplete);
  ASSERT_NE(future.result(), nullptr);
  EXPECT_EQ(*future.result(), 123);

  // Released future equals default-constructed invalid future.
  future.Release();
  EXPECT_EQ(future.status(), kFutureStatusInvalid);
  EXPECT_TRUE(future == Future<int>());
  EXPECT_FALSE(future != Future<int>());
}

TEST(FutureTeardownTest, ConcurrentFutureHandleOpsVsApiDestruction) {
  constexpr int kIterations = 5000;

  for (int i = 0; i < kIterations; ++i) {
    auto impl = std::make_unique<ReferenceCountedFutureImpl>(1);
    SafeFutureHandle<int> h1 = impl->SafeAlloc<int>(0);
    FutureHandle raw_handle = h1.get();
    FutureHandle raw_copy = raw_handle;
    RendezvousBarrier barrier(2);

    std::thread worker([&, i]() {
      barrier.ArriveAndWait();
      switch (i % 5) {
        case 0: {
          // Race ~SafeFutureHandle and ~FutureHandle against ~impl.
          SafeFutureHandle<int> moved = std::move(h1);
          raw_handle.Detach();
          (void)moved.get().api();
          break;
        }
        case 1: {
          // Race copy construction and copy assignment against ~impl.
          FutureHandle copy_ctor(raw_handle);
          FutureHandle copy_assign;
          copy_assign = raw_copy;
          (void)copy_ctor.api();
          (void)copy_assign.api();
          break;
        }
        case 2: {
          // Race move construction and move assignment against ~impl.
          FutureHandle moved_ctor(std::move(raw_handle));
          FutureHandle moved_assign;
          moved_assign = std::move(raw_copy);
          (void)moved_ctor.api();
          (void)moved_assign.api();
          break;
        }
        case 3: {
          // Race self-assignment, Detach(), and Cleanup() against ~impl.
          FutureHandle& self_ref = raw_handle;
          raw_handle = self_ref;
          raw_handle = std::move(self_ref);
          raw_copy.Detach();
          raw_handle.Cleanup();
          break;
        }
        case 4: {
          // Race Detach() + api() reads + destruction against ~impl.
          (void)raw_handle.api();
          raw_handle.Detach();
          EXPECT_EQ(raw_handle.api(), nullptr);
          h1 = SafeFutureHandle<int>();
          break;
        }
      }
    });

    barrier.ArriveAndWait();
    impl.reset();
    worker.join();

    // All surviving handles must be detached after API destruction.
    EXPECT_EQ(h1.get().api(), nullptr);
    EXPECT_EQ(raw_handle.api(), nullptr);
    EXPECT_EQ(raw_copy.api(), nullptr);
  }
}

TEST(FutureTeardownTest,
     ConcurrentFutureBaseOpsEqualityAndLastResultVsTeardown) {
  constexpr int kIterations = 1000;

  for (int i = 0; i < kIterations; ++i) {
    auto impl = std::make_unique<ReferenceCountedFutureImpl>(2);
    SafeFutureHandle<int> h1 = impl->SafeAlloc<int>(0);
    SafeFutureHandle<int> h2 = impl->SafeAlloc<int>(1);
    Future<int> f1 = MakeFuture(impl.get(), h1);
    Future<int> f2 = MakeFuture(impl.get(), h2);
    Future<int> f1_copy = f1;
    Future<int> surviving = f1;

    // Exercise LastResult() value return and static_cast<const Future<T>&>().
    Future<int> last = static_cast<const Future<int>&>(impl->LastResult(0));
    EXPECT_EQ(last.status(), kFutureStatusPending);
    EXPECT_TRUE(last == f1);

    RendezvousBarrier barrier(3);

    std::thread t1([&, i]() {
      barrier.ArriveAndWait();
      // Exercise opposite-order equality comparisons to catch AB-BA deadlocks.
      (void)(f1 == f2);
      (void)f1.status();
      if (i % 3 == 0) {
        Future<int> copy(f1);
        copy.Release();
      } else if (i % 3 == 1) {
        Future<int> moved(std::move(f1_copy));
        (void)moved.status();
      } else {
        Future<int>& ref = f1;
        f1 = ref;
        f1 = std::move(ref);
      }
      f1.Release();
    });

    std::thread t2([&, i]() {
      barrier.ArriveAndWait();
      (void)(f2 == f1);
      (void)f2.status();
      if (i % 2 == 0) {
        f2.OnCompletion([](const Future<int>&) {});
      }
      f2.Release();
      last.Release();
    });

    barrier.ArriveAndWait();
    impl.reset();
    t1.join();
    t2.join();

    // Surviving future must be invalidated and equal to Future<int>().
    EXPECT_EQ(surviving.status(), kFutureStatusInvalid);
    EXPECT_TRUE(surviving == Future<int>());
    EXPECT_EQ(f1.status(), kFutureStatusInvalid);
    EXPECT_TRUE(f1 == Future<int>());
    EXPECT_EQ(f2.status(), kFutureStatusInvalid);
    EXPECT_TRUE(f2 == Future<int>());
  }
}

TEST(FutureTeardownTest, ConcurrentAllocAndLastResultNoLockInversion) {
  ReferenceCountedFutureImpl impl(2);
  constexpr int kOps = 500;
  std::atomic<bool> done{false};
  std::atomic<int> reader_iters{0};
  RendezvousBarrier start_barrier(2);

  std::thread allocator([&]() {
    start_barrier.ArriveAndWait();
    for (int i = 0;
         i < kOps || reader_iters.load(std::memory_order_acquire) == 0; ++i) {
      SafeFutureHandle<int> h = impl.SafeAlloc<int>(i % 2);
      impl.CompleteWithResult(h, 0, "", i);
      if (i % 10 == 0) {
        impl.InvalidateLastResult(i % 2);
      }
    }
    done.store(true, std::memory_order_release);
  });

  std::thread reader([&]() {
    start_barrier.ArriveAndWait();
    while (!done.load(std::memory_order_acquire)) {
      Future<int> f0 = static_cast<const Future<int>&>(impl.LastResult(0));
      Future<int> f1 = static_cast<const Future<int>&>(impl.LastResult(1));
      (void)f0.status();
      (void)f1.status();
      (void)(f0 == f1);
      reader_iters.fetch_add(1, std::memory_order_release);
    }
  });

  allocator.join();
  reader.join();
  EXPECT_GT(reader_iters.load(std::memory_order_relaxed), 0);
}

TEST(FutureTeardownTest, LastResultProxyCompletesAndUnregistersCleanly) {
  ReferenceCountedFutureImpl impl(1);
  SafeFutureHandle<std::string> subject_handle = impl.SafeAlloc<std::string>(0);
  Future<std::string> subject = MakeFuture(&impl, subject_handle);

  FutureBase proxy_base_1 = impl.LastResultProxy(0);
  FutureBase proxy_base_2 = impl.LastResultProxy(0);
  FutureBase proxy_base_3 = impl.LastResultProxy(0);
  const FutureBase& proxy_ref_1 = proxy_base_1;
  const FutureBase& proxy_ref_2 = proxy_base_2;
  Future<std::string> proxy1 =
      static_cast<const Future<std::string>&>(proxy_ref_1);
  Future<std::string> proxy2 =
      static_cast<const Future<std::string>&>(proxy_ref_2);
  proxy_base_1.Release();
  proxy_base_2.Release();
  // Drop proxy_base_3 (with no completion callback) before subject completes to
  // exercise early proxy unregistration.
  proxy_base_3.Release();

  std::atomic<int> proxy1_called{0};
  std::atomic<int> proxy2_called{0};
  proxy1.OnCompletion([&](const Future<std::string>& f) {
    ASSERT_NE(f.result(), nullptr);
    EXPECT_EQ(*f.result(), "proxy_value");
    proxy1_called.fetch_add(1, std::memory_order_relaxed);
  });
  proxy2.OnCompletion([&](const Future<std::string>& f) {
    ASSERT_NE(f.result(), nullptr);
    EXPECT_EQ(*f.result(), "proxy_value");
    proxy2_called.fetch_add(1, std::memory_order_relaxed);
  });

  // Dropping proxy2 after registering OnCompletion keeps its backing alive via
  // the callback reference until subject completes.
  proxy2.Release();

  impl.CompleteWithResult<std::string>(subject_handle, 0, "", "proxy_value");
  EXPECT_EQ(proxy1.status(), kFutureStatusComplete);
  ASSERT_NE(proxy1.result(), nullptr);
  EXPECT_EQ(*proxy1.result(), "proxy_value");
  EXPECT_EQ(proxy1_called.load(std::memory_order_relaxed), 1);
  EXPECT_EQ(proxy2_called.load(std::memory_order_relaxed), 1);

  // Post-completion OnCompletion, AddOnCompletion, and Wait on subject while
  // proxy1 is still alive must NOT re-complete proxy1.
  std::atomic<int> post_complete_cb_called{0};
  subject.OnCompletion([&](const Future<std::string>& f) {
    ASSERT_NE(f.result(), nullptr);
    EXPECT_EQ(*f.result(), "proxy_value");
    post_complete_cb_called.fetch_add(1, std::memory_order_relaxed);
  });
  EXPECT_EQ(post_complete_cb_called.load(std::memory_order_relaxed), 1);

  std::atomic<int> post_complete_add_cb_called{0};
  subject.AddOnCompletion([&](const Future<std::string>& f) {
    ASSERT_NE(f.result(), nullptr);
    EXPECT_EQ(*f.result(), "proxy_value");
    post_complete_add_cb_called.fetch_add(1, std::memory_order_relaxed);
  });
  EXPECT_EQ(post_complete_add_cb_called.load(std::memory_order_relaxed), 1);
  EXPECT_TRUE(subject.Wait(0));
  EXPECT_EQ(proxy1_called.load(std::memory_order_relaxed), 1);

  // Drop subject before proxy1; subject data must stay alive for proxy1.
  subject.Release();
  impl.InvalidateLastResult(0);
  subject_handle = SafeFutureHandle<std::string>();
  ASSERT_NE(proxy1.result(), nullptr);
  EXPECT_EQ(*proxy1.result(), "proxy_value");
  proxy1.Release();
}

TEST(FutureTeardownTest, ParallelFutureManagerOrphanCompletion) {
  constexpr int kIterations = 200;

  for (int i = 0; i < kIterations; ++i) {
    int owner_tag = 0;
    auto future_manager = std::make_unique<FutureManager>();
    future_manager->AllocFutureApi(&owner_tag, 2);
    ReferenceCountedFutureImpl* impl = future_manager->GetFutureApi(&owner_tag);
    ASSERT_NE(impl, nullptr);

    SafeFutureHandle<int> handle_a = impl->SafeAlloc<int>(0);
    SafeFutureHandle<int> handle_b = impl->SafeAlloc<int>(1);
    Future<int> future_a = MakeFuture(impl, handle_a);
    Future<int> future_b = MakeFuture(impl, handle_b);

    RendezvousBarrier enter_barrier(2);
    RendezvousBarrier release_barrier(2);
    std::atomic<int> completed_callbacks{0};

    future_a.OnCompletion([&](const Future<int>& f) {
      EXPECT_EQ(f.status(), kFutureStatusComplete);
      enter_barrier.ArriveAndWait();
      release_barrier.ArriveAndWait();
      completed_callbacks.fetch_add(1, std::memory_order_relaxed);
    });

    future_b.OnCompletion([&](const Future<int>& f) {
      EXPECT_EQ(f.status(), kFutureStatusComplete);
      enter_barrier.ArriveAndWait();
      // Destroy FutureManager while both callbacks are active on this API.
      // running_callback_count_ must keep `impl` alive until both finish, and
      // only the final callback to exit may delete `impl`.
      future_manager.reset();
      release_barrier.ArriveAndWait();
      completed_callbacks.fetch_add(1, std::memory_order_relaxed);
    });

    std::thread t_b(
        [&]() { impl->CompleteWithResult(handle_b, 0, "", 200 + i); });
    impl->CompleteWithResult(handle_a, 0, "", 100 + i);
    t_b.join();

    EXPECT_EQ(completed_callbacks.load(std::memory_order_relaxed), 2);
    EXPECT_EQ(future_a.status(), kFutureStatusInvalid);
    EXPECT_EQ(future_b.status(), kFutureStatusInvalid);
  }
}

TEST(FutureTeardownTest, AlreadyCompletedOnCompletionTeardownAndRelease) {
  // 1. Future<T>::OnCompletion(std::function) on already-completed future
  //    whose synchronous callback releases `f` and destroys FutureManager.
  {
    int owner_tag = 0;
    auto future_manager = std::make_unique<FutureManager>();
    future_manager->AllocFutureApi(&owner_tag, 1);
    ReferenceCountedFutureImpl* impl = future_manager->GetFutureApi(&owner_tag);
    SafeFutureHandle<int> handle = impl->SafeAlloc<int>(0);
    Future<int> future = MakeFuture(impl, handle);
    impl->CompleteWithResult(handle, 0, "", 42);
    handle = SafeFutureHandle<int>();

    bool ran = false;
    future.OnCompletion([&](const Future<int>& completed) {
      ran = true;
      ASSERT_NE(completed.result(), nullptr);
      EXPECT_EQ(*completed.result(), 42);
      future.Release();
      future_manager.reset();
    });
    EXPECT_TRUE(ran);
    EXPECT_EQ(future.status(), kFutureStatusInvalid);
    EXPECT_TRUE(future == Future<int>());
  }

  // 2. Future<T>::AddOnCompletion(TypedCompletionCallback, void*) on
  //    already-completed future whose callback releases `f` and destroys
  //    FutureManager.
  {
    struct CallbackCtx {
      Future<int>* future;
      std::unique_ptr<FutureManager>* manager;
      bool ran = false;
    };

    int owner_tag = 0;
    auto future_manager = std::make_unique<FutureManager>();
    future_manager->AllocFutureApi(&owner_tag, 1);
    ReferenceCountedFutureImpl* impl = future_manager->GetFutureApi(&owner_tag);
    SafeFutureHandle<int> handle = impl->SafeAlloc<int>(0);
    Future<int> future = MakeFuture(impl, handle);
    impl->CompleteWithResult(handle, 0, "", 99);
    handle = SafeFutureHandle<int>();

    CallbackCtx ctx{&future, &future_manager, false};
    future.AddOnCompletion(
        [](const Future<int>& completed, void* user_data) {
          auto* c = static_cast<CallbackCtx*>(user_data);
          c->ran = true;
          ASSERT_NE(completed.result(), nullptr);
          EXPECT_EQ(*completed.result(), 99);
          c->future->Release();
          c->manager->reset();
        },
        &ctx);
    EXPECT_TRUE(ctx.ran);
    EXPECT_EQ(future.status(), kFutureStatusInvalid);
  }

  // 3. RemoveOnCompletion whose callback capture destructor tears down
  //    FutureManager must not self-deadlock on in_flight_future_ops_.
  {
    struct DestroyManagerOnDrop {
      DestroyManagerOnDrop(std::shared_ptr<std::unique_ptr<FutureManager>> m,
                           bool* d)
          : manager(std::move(m)), destroyed(d) {}
      ~DestroyManagerOnDrop() {
        if (destroyed != nullptr) {
          *destroyed = true;
        }
        if (manager != nullptr) {
          manager->reset();
        }
      }
      std::shared_ptr<std::unique_ptr<FutureManager>> manager;
      bool* destroyed = nullptr;
    };

    int owner_tag = 0;
    auto manager_holder = std::make_shared<std::unique_ptr<FutureManager>>(
        std::make_unique<FutureManager>());
    (*manager_holder)->AllocFutureApi(&owner_tag, 1);
    ReferenceCountedFutureImpl* impl =
        (*manager_holder)->GetFutureApi(&owner_tag);
    SafeFutureHandle<int> handle = impl->SafeAlloc<int>(0);
    Future<int> future = MakeFuture(impl, handle);

    bool capture_destroyed = false;
    auto guard = std::make_shared<DestroyManagerOnDrop>(manager_holder,
                                                        &capture_destroyed);
    auto cb_handle =
        future.AddOnCompletion([guard](const Future<int>&) { (void)guard; });
    guard.reset();
    EXPECT_FALSE(capture_destroyed);

    future.RemoveOnCompletion(cb_handle);
    EXPECT_TRUE(capture_destroyed);
    EXPECT_EQ(future.status(), kFutureStatusInvalid);
  }
}

TEST(FutureTeardownTest, PayloadAndCaptureDestructorsCanDestroyFutureManager) {
  // 1. Dropping the last Future<TeardownPayload> whose ~TeardownPayload()
  //    destroys the owning FutureManager must not self-deadlock.
  {
    int owner_tag = 0;
    auto future_manager = std::make_unique<FutureManager>();
    future_manager->AllocFutureApi(&owner_tag, 1);
    ReferenceCountedFutureImpl* impl = future_manager->GetFutureApi(&owner_tag);

    SafeFutureHandle<TeardownPayload> handle =
        impl->SafeAlloc<TeardownPayload>(0);
    Future<TeardownPayload> future = MakeFuture(impl, handle);
    bool payload_destroyed = false;
    impl->Complete<TeardownPayload>(handle, 0, [&](TeardownPayload* payload) {
      payload->value = 7;
      payload->on_destroy = [&]() {
        payload_destroyed = true;
        future_manager.reset();
      };
    });
    // Drop handle and last_results_ ref so `future` holds the final reference.
    handle = SafeFutureHandle<TeardownPayload>();
    impl->InvalidateLastResult(0);
    EXPECT_FALSE(payload_destroyed);

    future.Release();
    EXPECT_TRUE(payload_destroyed);
    EXPECT_EQ(future_manager, nullptr);
  }

  // 2. Replacing an OnCompletion lambda whose capture destructor tears down
  //    FutureManager must not deadlock while holding internal locks or pins.
  {
    struct DropGuard {
      DropGuard(std::unique_ptr<FutureManager>* m, bool* d)
          : manager(m), destroyed(d) {}
      ~DropGuard() {
        if (destroyed != nullptr) {
          *destroyed = true;
        }
        if (manager != nullptr) {
          manager->reset();
        }
      }
      std::unique_ptr<FutureManager>* manager = nullptr;
      bool* destroyed = nullptr;
    };

    int owner_tag = 0;
    auto future_manager = std::make_unique<FutureManager>();
    future_manager->AllocFutureApi(&owner_tag, 1);
    ReferenceCountedFutureImpl* impl = future_manager->GetFutureApi(&owner_tag);

    SafeFutureHandle<int> handle = impl->SafeAlloc<int>(0);
    Future<int> future = MakeFuture(impl, handle);

    bool guard_destroyed = false;
    auto guard = std::make_shared<DropGuard>(&future_manager, &guard_destroyed);
    future.OnCompletion([guard](const Future<int>&) { (void)guard; });
    guard.reset();
    EXPECT_FALSE(guard_destroyed);

    // Replacing the single callback destroys the previous lambda outside all
    // locks and after unpinning in_flight_future_ops_.
    future.OnCompletion([](const Future<int>&) {});
    EXPECT_TRUE(guard_destroyed);
    EXPECT_EQ(future_manager, nullptr);
    EXPECT_EQ(future.status(), kFutureStatusInvalid);
  }

  // 3. Allocating a new future for the same fn_idx whose displaced
  //    last_results_ payload destructor destroys the owning FutureManager must
  //    not use-after-free `this` in AdoptFutureHandle().
  {
    int owner_tag = 0;
    auto future_manager = std::make_unique<FutureManager>();
    future_manager->AllocFutureApi(&owner_tag, 1);
    ReferenceCountedFutureImpl* impl = future_manager->GetFutureApi(&owner_tag);

    SafeFutureHandle<TeardownPayload> first_handle =
        impl->SafeAlloc<TeardownPayload>(0);
    bool payload_destroyed = false;
    impl->Complete<TeardownPayload>(first_handle, 0,
                                    [&](TeardownPayload* payload) {
                                      payload->value = 11;
                                      payload->on_destroy = [&]() {
                                        payload_destroyed = true;
                                        future_manager.reset();
                                      };
                                    });
    // Drop the external handle so last_results_[0] holds the sole reference.
    first_handle = SafeFutureHandle<TeardownPayload>();
    EXPECT_FALSE(payload_destroyed);

    SafeFutureHandle<int> second_handle = impl->SafeAlloc<int>(0);
    EXPECT_TRUE(payload_destroyed);
    EXPECT_EQ(future_manager, nullptr);
    EXPECT_EQ(second_handle.get().api(), nullptr);
  }
}

TEST(FutureTeardownTest,
     FutureManagerCleanupConcurrentWithCallbackNoDeadlockOrLeak) {
  // 1. Deterministic AB-BA check: deleting an orphaned API in
  //    CleanupOrphanedFutureApis(true) must release future_api_mutex_ before
  //    `delete api`, so a helper thread synchronized with the API's destructor
  //    can access FutureManager without deadlocking.
  {
    int owner1 = 1;
    int owner2 = 2;
    int owner3 = 3;
    FutureManager manager;
    manager.AllocFutureApi(&owner1, 1);
    manager.AllocFutureApi(&owner2, 1);
    ReferenceCountedFutureImpl* api1 = manager.GetFutureApi(&owner1);
    ASSERT_NE(api1, nullptr);

    SafeFutureHandle<TeardownPayload> h = api1->SafeAlloc<TeardownPayload>(0);
    RendezvousBarrier enter_dtor(2);
    RendezvousBarrier finish_access(2);
    api1->Complete<TeardownPayload>(h, 0, [&](TeardownPayload* payload) {
      payload->on_destroy = [&]() {
        enter_dtor.ArriveAndWait();
        finish_access.ArriveAndWait();
      };
    });
    // Keep `f` alive so ReleaseFutureApi(&owner1) moves api1 to
    // orphaned_future_apis_ rather than deleting it immediately.
    Future<TeardownPayload> f = MakeFuture(api1, h);
    h = SafeFutureHandle<TeardownPayload>();
    manager.ReleaseFutureApi(&owner1);

    std::thread accessor([&]() {
      enter_dtor.ArriveAndWait();
      EXPECT_NE(manager.GetFutureApi(&owner2), nullptr);
      manager.AllocFutureApi(&owner3, 1);
      manager.ReleaseFutureApi(&owner3);
      finish_access.ArriveAndWait();
    });

    manager.CleanupOrphanedFutureApis(/*force_delete_all=*/true);
    accessor.join();
    EXPECT_EQ(f.status(), kFutureStatusInvalid);
  }

  // 2. Race active completion callback exit (accessing FutureManager) against
  //    CleanupOrphanedFutureApis(true). The barrier guarantees Complete() has
  //    already entered the callback before CleanupOrphanedFutureApis(true)
  //    runs, stressing atomic MarkOrphanedIfRunningCallback(), callback exit
  //    under L6c only, and AB-BA freedom.
  constexpr int kIterations = 300;
  for (int i = 0; i < kIterations; ++i) {
    int owner1 = 1;
    int owner2 = 2;
    FutureManager manager;
    manager.AllocFutureApi(&owner1, 1);
    manager.AllocFutureApi(&owner2, 1);
    ReferenceCountedFutureImpl* api1 = manager.GetFutureApi(&owner1);
    SafeFutureHandle<int> h = api1->SafeAlloc<int>(0);
    Future<int> f = MakeFuture(api1, h);
    manager.ReleaseFutureApi(&owner1);

    RendezvousBarrier callback_entered(2);
    f.OnCompletion([&, i](const Future<int>& completed) {
      callback_entered.ArriveAndWait();
      EXPECT_EQ(completed.status(), kFutureStatusComplete);
      ASSERT_NE(completed.result(), nullptr);
      EXPECT_EQ(*completed.result(), i);
      EXPECT_NE(manager.GetFutureApi(&owner2), nullptr);
    });

    std::thread completer([&, i]() { api1->CompleteWithResult(h, 0, "", i); });

    callback_entered.ArriveAndWait();
    manager.CleanupOrphanedFutureApis(/*force_delete_all=*/true);
    completer.join();
    EXPECT_EQ(f.status(), kFutureStatusInvalid);
  }

  // 3. Race active completion callback exit against ~FutureManager() directly.
  for (int i = 0; i < kIterations; ++i) {
    int owner = 1;
    auto manager = std::make_unique<FutureManager>();
    manager->AllocFutureApi(&owner, 1);
    ReferenceCountedFutureImpl* api = manager->GetFutureApi(&owner);
    SafeFutureHandle<int> h = api->SafeAlloc<int>(0);
    Future<int> f = MakeFuture(api, h);

    RendezvousBarrier callback_entered(2);
    f.OnCompletion([&callback_entered, i](const Future<int>& completed) {
      callback_entered.ArriveAndWait();
      EXPECT_EQ(completed.status(), kFutureStatusComplete);
      ASSERT_NE(completed.result(), nullptr);
      EXPECT_EQ(*completed.result(), i);
    });

    std::thread completer([&, i]() { api->CompleteWithResult(h, 0, "", i); });

    callback_entered.ArriveAndWait();
    manager.reset();
    completer.join();
    EXPECT_EQ(f.status(), kFutureStatusInvalid);
  }

  // 4. Race post-completion Future::OnCompletion against ~FutureManager():
  //    if the callback runs, it must observe a valid completed FutureBase and
  //    never be invalidated mid-callback; if teardown won Phase 3 first, the
  //    callback must be skipped cleanly without leaking its capture.
  for (int i = 0; i < kIterations; ++i) {
    int owner = 1;
    auto manager = std::make_unique<FutureManager>();
    manager->AllocFutureApi(&owner, 1);
    ReferenceCountedFutureImpl* api = manager->GetFutureApi(&owner);
    SafeFutureHandle<int> h = api->SafeAlloc<int>(0);
    Future<int> f = MakeFuture(api, h);
    api->CompleteWithResult(h, 0, "", i);
    h = SafeFutureHandle<int>();

    RendezvousBarrier barrier(2);
    std::thread subscriber([&, i]() {
      barrier.ArriveAndWait();
      f.OnCompletion([i](const Future<int>& completed) {
        EXPECT_EQ(completed.status(), kFutureStatusComplete);
        ASSERT_NE(completed.result(), nullptr);
        EXPECT_EQ(*completed.result(), i);
      });
    });

    barrier.ArriveAndWait();
    manager.reset();
    subscriber.join();
    EXPECT_EQ(f.status(), kFutureStatusInvalid);
  }
}

}  // namespace
}  // namespace firebase
