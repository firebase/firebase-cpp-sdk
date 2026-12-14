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

#import <Foundation/Foundation.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/src/include/firebase/app.h"
#include "app/src/reference_counted_future_impl.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "gtest/gtest.h"
#include "storage/src/include/firebase/storage.h"
#include "storage/src/ios/fake/FIRStorageFake.h"
#include "storage/src/ios/storage_ios.h"

namespace firebase {
namespace storage {
namespace {

__unsafe_unretained FIRStorageFake* g_active_fake = nil;

FIRStorage* _Nullable FakeStorageFactory(FIRApp* _Nullable /*app*/, NSString* _Nullable url) {
  if (g_active_fake != nil) {
    return (FIRStorage*)g_active_fake;
  }
  NSString* bucket = url != nil ? url : @"test-bucket";
  return (FIRStorage*)[[FIRStorageFake alloc] initWithBucket:bucket];
}

void PumpMainRunLoopUntil(std::function<bool()> predicate,
                          std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
  auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate() && std::chrono::steady_clock::now() < deadline) {
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
  }
}

class RecordingListener : public Listener {
 public:
  void OnPaused(Controller* controller) override {
    pause_count_.fetch_add(1, std::memory_order_relaxed);
    if (on_paused_cb_) on_paused_cb_(controller);
  }

  void OnProgress(Controller* controller) override {
    progress_count_.fetch_add(1, std::memory_order_relaxed);
    if (on_progress_cb_) on_progress_cb_(controller);
  }

  std::atomic<int> pause_count_{0};
  std::atomic<int> progress_count_{0};
  std::function<void(Controller*)> on_paused_cb_;
  std::function<void(Controller*)> on_progress_cb_;
};

class StorageIosLifetimeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    fake_ = [[FIRStorageFake alloc] initWithBucket:@"ios-lifetime-bucket"];
    g_active_fake = fake_;
    internal::StorageInternal::SetStorageFactoryForTesting(&FakeStorageFactory);
    AppOptions options = firebase::testing::MockAppOptions();
    options.set_storage_bucket("ios-lifetime-bucket");
    app_.reset(firebase::testing::CreateApp(options));
    ASSERT_NE(app_, nullptr);
    storage_.reset(Storage::GetInstance(app_.get()));
    ASSERT_NE(storage_, nullptr);
  }

  void TearDown() override {
    storage_.reset();
    app_.reset();
    internal::StorageInternal::SetStorageFactoryForTesting(nullptr);
    g_active_fake = nil;
    fake_ = nil;
  }

  std::string TempFilePath(const std::string& name) {
    NSString* dir = NSTemporaryDirectory();
    NSString* full = [dir stringByAppendingPathComponent:@(name.c_str())];
    return std::string(full.UTF8String);
  }

  FIRStorageFake* fake_ = nil;
  std::unique_ptr<App> app_;
  std::unique_ptr<Storage> storage_;
};

TEST_F(StorageIosLifetimeTest, Issue356BackgroundThreadDropRef) {
  fake_.deliveryMode = FIRStorageFakeDeliveryModeBackgroundQueueAsync;
  std::string existing_file = TempFilePath("ios_issue356_upload.bin");
  [@"upload-payload" writeToFile:@(existing_file.c_str())
                      atomically:YES
                        encoding:NSUTF8StringEncoding
                           error:nil];

  constexpr int kThreads = 8;
  constexpr int kRounds = 50;
  std::atomic<int> completed_ops{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);

  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int r = 0; r < kRounds; ++r) {
        std::string path = "t" + std::to_string(t) + "/r" + std::to_string(r) + ".dat";
        StorageReference ref = storage_->GetReference(path.c_str());
        std::string download_path =
            TempFilePath("ios_dl_" + std::to_string(t) + "_" + std::to_string(r) + ".bin");
        switch (r % 9) {
          case 0: {
            auto f = ref.Delete();
            f.OnCompletion([&](const Future<void>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              completed_ops++;
            });
            break;
          }
          case 1: {
            auto f = ref.GetFile(download_path.c_str());
            f.OnCompletion([&](const Future<size_t>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              completed_ops++;
            });
            break;
          }
          case 2: {
            auto buf = std::make_shared<std::vector<char>>(64);
            auto f = ref.GetBytes(buf->data(), buf->size());
            f.OnCompletion([&, buf](const Future<size_t>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              completed_ops++;
            });
            break;
          }
          case 3: {
            auto f = ref.GetDownloadUrl();
            f.OnCompletion([&](const Future<std::string>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              EXPECT_NE(result.result(), nullptr);
              if (result.result() != nullptr) {
                EXPECT_FALSE(result.result()->empty());
              }
              completed_ops++;
            });
            break;
          }
          case 4: {
            auto f = ref.GetMetadata();
            f.OnCompletion([&](const Future<Metadata>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              EXPECT_NE(result.result(), nullptr);
              if (result.result() != nullptr) {
                EXPECT_TRUE(result.result()->is_valid());
              }
              completed_ops++;
            });
            break;
          }
          case 5: {
            Metadata m;
            m.set_content_type("text/plain");
            auto f = ref.UpdateMetadata(m);
            f.OnCompletion([&](const Future<Metadata>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              EXPECT_NE(result.result(), nullptr);
              if (result.result() != nullptr) {
                EXPECT_TRUE(result.result()->is_valid());
              }
              completed_ops++;
            });
            break;
          }
          case 6: {
            const char data[] = "abc";
            auto f = ref.PutBytes(data, sizeof(data) - 1);
            f.OnCompletion([&](const Future<Metadata>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              EXPECT_NE(result.result(), nullptr);
              if (result.result() != nullptr) {
                EXPECT_TRUE(result.result()->is_valid());
              }
              completed_ops++;
            });
            break;
          }
          case 7: {
            auto f = ref.PutFile(existing_file.c_str());
            f.OnCompletion([&](const Future<Metadata>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              EXPECT_NE(result.result(), nullptr);
              if (result.result() != nullptr) {
                EXPECT_TRUE(result.result()->is_valid());
              }
              completed_ops++;
            });
            break;
          }
          case 8: {
            auto f = ref.List(10);
            f.OnCompletion([&](const Future<StorageListResult>& result) {
              EXPECT_EQ(result.error(), kErrorNone);
              EXPECT_NE(result.result(), nullptr);
              if (result.result() != nullptr) {
                EXPECT_FALSE(result.result()->items().empty());
              }
              completed_ops++;
            });
            break;
          }
        }
        // ref and Future leave scope immediately on background thread.
      }
    });
  }

  for (auto& th : threads) {
    th.join();
  }
  PumpMainRunLoopUntil([&] { return completed_ops.load() == kThreads * kRounds; });
  EXPECT_EQ(completed_ops.load(), kThreads * kRounds);
}

TEST_F(StorageIosLifetimeTest, DropFutureAndReferenceImmediately) {
  fake_.deliveryMode = FIRStorageFakeDeliveryModeMainQueueAsync;
  {
    StorageReference ref = storage_->GetReference("drop/immediate.bin");
    (void)ref.GetMetadata();
    (void)ref.PutBytes("hello", 5);
  }
  PumpMainRunLoopUntil([] { return false; }, std::chrono::milliseconds(50));
}

TEST_F(StorageIosLifetimeTest, OnCompletionCapturesAndDropsLastRef) {
  fake_.deliveryMode = FIRStorageFakeDeliveryModeBackgroundQueueAsync;
  std::atomic<bool> done{false};
  std::string out_path = TempFilePath("ios_capture_last_ref.bin");
  {
    auto ref = std::make_shared<StorageReference>(storage_->GetReference("capture/last.bin"));
    Future<size_t> f = ref->GetFile(out_path.c_str());
    f.OnCompletion([ref, &done](const Future<size_t>& res) {
      EXPECT_EQ(res.error(), kErrorNone);
      done.store(true);
    });
    // ref shared_ptr is now owned solely by OnCompletion lambda.
  }
  PumpMainRunLoopUntil([&] { return done.load(); });
  EXPECT_TRUE(done.load());
}

TEST_F(StorageIosLifetimeTest, DestroyControllerBeforeDispatchAndCancelPreStart) {
  fake_.deliveryMode = FIRStorageFakeDeliveryModeManualLatch;
  StorageReference ref = storage_->GetReference("ctrl/prestart.bin");
  std::string out_path = TempFilePath("ios_ctrl_prestart.bin");

  Future<size_t> f1;
  std::thread bg_destroy([&] {
    Controller temp_ctrl;
    f1 = ref.GetFile(out_path.c_str(), nullptr, &temp_ctrl);
    EXPECT_TRUE(temp_ctrl.is_valid());
    // temp_ctrl is destroyed here while the main thread is blocked in join(),
    // guaranteeing destruction before main-queue dispatch runs.
  });
  bg_destroy.join();
  // Destroyed temp_ctrl before main queue dispatched task; release and ensure
  // completion succeeds cleanly.
  PumpMainRunLoopUntil([&] { return [fake_ latchedOperationCount] >= 1; });
  [fake_ releaseAllLatchedOperationsWithError:nil];
  PumpMainRunLoopUntil([&] { return f1.status() == kFutureStatusComplete; });
  EXPECT_EQ(f1.error(), kErrorNone);

  // Pre-start cancel from a background thread before main queue runs dispatch.
  Future<size_t> f2;
  Controller cancel_ctrl;
  std::thread bg([&] {
    f2 = ref.GetFile(out_path.c_str(), nullptr, &cancel_ctrl);
    EXPECT_TRUE(cancel_ctrl.Cancel());
    EXPECT_FALSE(cancel_ctrl.is_valid());
    EXPECT_FALSE(cancel_ctrl.Cancel());
    EXPECT_FALSE(cancel_ctrl.Pause());
    EXPECT_FALSE(cancel_ctrl.is_paused());
  });
  bg.join();
  PumpMainRunLoopUntil([&] { return f2.status() == kFutureStatusComplete; });
  EXPECT_EQ(f2.error(), kErrorCancelled);
}

TEST_F(StorageIosLifetimeTest, ControllerCopyAndReuseIsolation) {
  fake_.deliveryMode = FIRStorageFakeDeliveryModeManualLatch;
  StorageReference ref = storage_->GetReference("ctrl/reuse.bin");

  Controller ctrl;
  Future<Metadata> f1 = ref.PutBytes("first", 5, nullptr, &ctrl);
  Controller copy_of_first = ctrl;
  Future<Metadata> f2 = ref.PutBytes("second", 6, nullptr, &ctrl);

  PumpMainRunLoopUntil([&] { return [fake_ latchedOperationCount] == 2; });
  EXPECT_TRUE(copy_of_first.Cancel());
  PumpMainRunLoopUntil([&] { return f1.status() == kFutureStatusComplete; });
  EXPECT_EQ(f1.error(), kErrorCancelled);

  [fake_ releaseAllLatchedOperationsWithError:nil];
  PumpMainRunLoopUntil([&] { return f2.status() == kFutureStatusComplete; });
  EXPECT_EQ(f2.error(), kErrorNone);
}

TEST_F(StorageIosLifetimeTest, ListenerMultiOperationReuseAndDestroy) {
  fake_.deliveryMode = FIRStorageFakeDeliveryModeManualLatch;
  StorageReference ref = storage_->GetReference("listener/multi.bin");

  std::vector<Future<Metadata>> futures;
  {
    RecordingListener listener;
    for (int i = 0; i < 4; ++i) {
      futures.push_back(ref.PutBytes("data", 4, &listener, nullptr));
    }
    PumpMainRunLoopUntil([&] { return [fake_ latchedOperationCount] == 4; });
    // Destroy listener while all 4 operations are active.
  }

  [fake_ releaseAllLatchedOperationsWithError:nil];
  for (auto& f : futures) {
    PumpMainRunLoopUntil([&] { return f.status() == kFutureStatusComplete; });
    EXPECT_EQ(f.error(), kErrorNone);
  }
}

TEST_F(StorageIosLifetimeTest, ListenerReEntrantCancelAndPause) {
  fake_.deliveryMode = FIRStorageFakeDeliveryModeManualLatch;
  StorageReference ref = storage_->GetReference("listener/reentrant.bin");

  RecordingListener listener;
  listener.on_paused_cb_ = [](Controller* c) { EXPECT_TRUE(c->Resume()); };
  listener.on_progress_cb_ = [](Controller* c) { EXPECT_TRUE(c->Cancel()); };

  Controller ctrl;
  Future<Metadata> f = ref.PutBytes("hello", 5, &listener, &ctrl);
  PumpMainRunLoopUntil([&] { return [fake_ latchedOperationCount] == 1; });

  NSPointerArray* tasks = fake_.weakTasks;
  ASSERT_GE(tasks.count, 1u);
  FIRStorageObservableTaskFake* task =
      (__bridge FIRStorageObservableTaskFake*)[tasks pointerAtIndex:0];
  ASSERT_NE(task, nil);

  EXPECT_TRUE(ctrl.Pause());
  PumpMainRunLoopUntil([&] { return listener.pause_count_.load() >= 1; });
  [task emitProgressCompleted:3 total:5];
  PumpMainRunLoopUntil([&] { return f.status() == kFutureStatusComplete; });
  EXPECT_EQ(f.error(), kErrorCancelled);
}

TEST_F(StorageIosLifetimeTest, PutBytesCallerFreesBufferImmediatelyOnIos) {
  fake_.deliveryMode = FIRStorageFakeDeliveryModeManualLatch;
  StorageReference ref = storage_->GetReference("putbytes/copy.bin");

  const std::string expected = "immutable-upload-contents-12345";
  Future<Metadata> f;
  std::thread bg([&] {
    auto buf = std::make_unique<char[]>(expected.size());
    std::memcpy(buf.get(), expected.data(), expected.size());
    f = ref.PutBytes(buf.get(), expected.size());
    // Overwrite and free caller buffer while the main thread is blocked in
    // join(), guaranteeing destruction before main-queue dispatch runs.
    std::memset(buf.get(), 0xFF, expected.size());
  });
  bg.join();

  PumpMainRunLoopUntil([&] { return [fake_ latchedOperationCount] == 1; });
  [fake_ releaseAllLatchedOperationsWithError:nil];
  PumpMainRunLoopUntil([&] { return f.status() == kFutureStatusComplete; });
  EXPECT_EQ(f.error(), kErrorNone);

  NSData* uploaded = fake_.lastUploadedData;
  ASSERT_NE(uploaded, nil);
  std::string actual(static_cast<const char*>(uploaded.bytes), uploaded.length);
  EXPECT_EQ(actual, expected);
}

TEST_F(StorageIosLifetimeTest, GetFilePutFileInvalidPathsAndSyncCompletion) {
  StorageReference ref = storage_->GetReference("paths/test.bin");

  // Empty paths fail immediately without marking controller_out valid.
  Controller c1;
  Future<size_t> f_empty_get = ref.GetFile("", nullptr, &c1);
  EXPECT_EQ(f_empty_get.status(), kFutureStatusComplete);
  EXPECT_EQ(f_empty_get.error(), kErrorUnknown);
  EXPECT_FALSE(c1.is_valid());

  Controller c2;
  Future<Metadata> f_empty_put = ref.PutFile("", nullptr, &c2);
  EXPECT_EQ(f_empty_put.status(), kFutureStatusComplete);
  EXPECT_EQ(f_empty_put.error(), kErrorUnknown);
  EXPECT_FALSE(c2.is_valid());

  // Missing PutFile path completes with kErrorObjectNotFound and clears valid.
  Controller c3;
  std::string missing = TempFilePath("does_not_exist_356.bin");
  Future<Metadata> f_missing = ref.PutFile(missing.c_str(), nullptr, &c3);
  PumpMainRunLoopUntil([&] { return f_missing.status() == kFutureStatusComplete; });
  EXPECT_EQ(f_missing.error(), kErrorObjectNotFound);
  EXPECT_FALSE(c3.is_valid());

  // Synchronous inline completion on raw PutFile path and GetFile path.
  fake_.deliveryMode = FIRStorageFakeDeliveryModeSyncInline;
  std::string raw_file = TempFilePath("ios_sync_raw_upload.bin");
  [@"sync-body" writeToFile:@(raw_file.c_str())
                 atomically:YES
                   encoding:NSUTF8StringEncoding
                      error:nil];
  Controller c4;
  Future<Metadata> f_put_sync = ref.PutFile(raw_file.c_str(), nullptr, &c4);
  PumpMainRunLoopUntil([&] { return f_put_sync.status() == kFutureStatusComplete; });
  EXPECT_EQ(f_put_sync.error(), kErrorNone);
  EXPECT_FALSE(c4.is_valid());

  std::string out_file = TempFilePath("ios_sync_download.bin");
  Controller c5;
  Future<size_t> f_get_sync = ref.GetFile(out_file.c_str(), nullptr, &c5);
  PumpMainRunLoopUntil([&] { return f_get_sync.status() == kFutureStatusComplete; });
  EXPECT_EQ(f_get_sync.error(), kErrorNone);
  ASSERT_NE(f_get_sync.result(), nullptr);
  EXPECT_EQ(*f_get_sync.result(), fake_.cannedDownloadData.length);
  EXPECT_FALSE(c5.is_valid());
}

TEST_F(StorageIosLifetimeTest, DeleteStorageInvalidatesPendingFuturesWithoutCallbacks) {
  fake_.deliveryMode = FIRStorageFakeDeliveryModeManualLatch;
  StorageReference ref = storage_->GetReference("shutdown/pending.bin");

  std::atomic<int> callback_count{0};
  std::vector<Future<Metadata>> pending;
  for (int i = 0; i < 10; ++i) {
    Future<Metadata> f = ref.PutBytes("abc", 3);
    f.OnCompletion([&](const Future<Metadata>&) { callback_count++; });
    pending.push_back(f);
  }
  PumpMainRunLoopUntil([&] { return [fake_ latchedOperationCount] == 10; });

  storage_.reset();

  // Release late completion blocks after Storage is deleted; must be ignored.
  [fake_ releaseAllLatchedOperationsWithError:nil];
  PumpMainRunLoopUntil([] { return false; }, std::chrono::milliseconds(50));

  EXPECT_EQ(callback_count.load(), 0);
  for (const auto& f : pending) {
    EXPECT_EQ(f.status(), kFutureStatusInvalid);
    EXPECT_EQ(f.error(), ReferenceCountedFutureImpl::kErrorFutureIsNoLongerValid);
  }
}

TEST_F(StorageIosLifetimeTest, ReentrantDeleteStorageInsideOnCompletion) {
  fake_.deliveryMode = FIRStorageFakeDeliveryModeManualLatch;
  StorageReference ref = storage_->GetReference("reentrant/delete.bin");

  std::atomic<bool> callback_ran{false};
  Future<Metadata> f1 = ref.GetMetadata();
  Future<Metadata> f2 = ref.PutBytes("sibling", 7);

  f1.OnCompletion([&](const Future<Metadata>&) {
    storage_.reset();
    callback_ran.store(true);
  });

  PumpMainRunLoopUntil([&] { return [fake_ latchedOperationCount] == 2; });
  [fake_ releaseAllLatchedOperationsWithError:nil];
  PumpMainRunLoopUntil([&] { return callback_ran.load(); });
  EXPECT_TRUE(callback_ran.load());
  EXPECT_EQ(f2.status(), kFutureStatusInvalid);
}

TEST_F(StorageIosLifetimeTest, IosControllerAndListenerZeroArcRetainCycle) {
  fake_.deliveryMode = FIRStorageFakeDeliveryModeManualLatch;

  __weak id weak_task_completed = nil;
  __weak id weak_task_shutdown = nil;

  @autoreleasepool {
    StorageReference ref = storage_->GetReference("arc/cycle.bin");
    RecordingListener listener;
    Controller ctrl;
    Future<Metadata> f = ref.PutBytes("arc", 3, &listener, &ctrl);
    PumpMainRunLoopUntil([&] { return [fake_ latchedOperationCount] == 1; });

    NSPointerArray* tasks = fake_.weakTasks;
    ASSERT_GE(tasks.count, 1u);
    weak_task_completed = (__bridge id)[tasks pointerAtIndex:tasks.count - 1];
    ASSERT_NE(weak_task_completed, nil);

    [fake_ releaseAllLatchedOperationsWithError:nil];
    PumpMainRunLoopUntil([&] { return f.status() == kFutureStatusComplete; });
    EXPECT_EQ(f.error(), kErrorNone);
  }
  EXPECT_EQ(weak_task_completed, nil);

  @autoreleasepool {
    StorageReference ref = storage_->GetReference("arc/shutdown.bin");
    RecordingListener listener;
    Controller ctrl;
    Future<Metadata> f = ref.PutBytes("arc2", 4, &listener, &ctrl);
    PumpMainRunLoopUntil([&] { return [fake_ latchedOperationCount] == 1; });

    NSPointerArray* tasks = fake_.weakTasks;
    ASSERT_GE(tasks.count, 1u);
    weak_task_shutdown = (__bridge id)[tasks pointerAtIndex:tasks.count - 1];
    ASSERT_NE(weak_task_shutdown, nil);

    storage_.reset();
    [fake_ releaseAllLatchedOperationsWithError:nil];
  }
  EXPECT_EQ(weak_task_shutdown, nil);
}

TEST_F(StorageIosLifetimeTest, ConcurrentOperationsSameReferenceNoAliasing) {
  fake_.deliveryMode = FIRStorageFakeDeliveryModeBackgroundQueueAsync;
  StorageReference ref = storage_->GetReference("alias/test.bin");
  std::vector<Future<std::string>> futures;
  for (int i = 0; i < 10; ++i) {
    futures.push_back(ref.GetDownloadUrl());
  }
  for (auto& f : futures) {
    PumpMainRunLoopUntil([&] { return f.status() == kFutureStatusComplete; });
    EXPECT_EQ(f.error(), kErrorNone);
    ASSERT_NE(f.result(), nullptr);
    EXPECT_FALSE(f.result()->empty());
  }
}

TEST_F(StorageIosLifetimeTest, SelfAssignmentAndMovedFromDestruction) {
  StorageReference ref = storage_->GetReference("self/assign.bin");
  StorageReference& ref_alias = ref;
  ref = ref_alias;
  EXPECT_TRUE(ref.is_valid());
  ref = std::move(ref_alias);
  EXPECT_TRUE(ref.is_valid());

  StorageReference moved_to(std::move(ref));
  EXPECT_TRUE(moved_to.is_valid());
  EXPECT_FALSE(ref.is_valid());
  // Moved-from StorageReference destructor must not dereference null storage_.

  Controller ctrl;
  Controller& ctrl_alias = ctrl;
  ctrl = ctrl_alias;
  ctrl = std::move(ctrl_alias);

  Metadata meta;
  meta.set_content_type("text/plain");
  Metadata& meta_alias = meta;
  meta = meta_alias;
  EXPECT_TRUE(meta.is_valid());
  meta = std::move(meta_alias);
  EXPECT_TRUE(meta.is_valid());
}

}  // namespace
}  // namespace storage
}  // namespace firebase
