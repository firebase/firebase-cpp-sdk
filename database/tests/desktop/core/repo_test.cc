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

#include "database/src/desktop/core/repo.h"

#include <functional>
#include <memory>
#include <vector>

#include "app/src/callback.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/variant.h"
#include "app/src/path.h"
#include "app/src/reference_counted_future_impl.h"
#include "app/src/semaphore.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "database/src/desktop/database_desktop.h"
#include "database/src/include/firebase/database/common.h"
#include "database/src/include/firebase/database/data_snapshot.h"
#include "database/src/include/firebase/database/mutable_data.h"
#include "database/src/include/firebase/database/transaction.h"
#include "gtest/gtest.h"

namespace firebase {
namespace database {
namespace internal {
namespace {

constexpr char kLocalTestDatabaseUrl[] = "http://127.0.0.1:1";

class RepoTest : public ::testing::Test {
 protected:
  void SetUp() override {
    AppOptions options = firebase::testing::MockAppOptions();
    options.set_database_url(kLocalTestDatabaseUrl);
    app_.reset(firebase::testing::CreateApp(options));
    db_ = std::make_unique<DatabaseInternal>(app_.get());
    // Go offline immediately after initializing Repo so DeferredInitialization
    // runs on the scheduler without attempting external network connections.
    db_->GoOffline();
    RunOnRepoThread([]() {});
  }

  void TearDown() override {
    RunOnRepoThread([this]() { db_->repo()->PurgeOutstandingWrites(); });
    db_.reset();
    app_.reset();
  }

  void RunOnRepoThread(std::function<void()> fn) {
    Semaphore done(0);
    Repo::scheduler().Schedule(callback::NewCallback(
        [](std::function<void()>* work, Semaphore* sem) {
          (*work)();
          sem->Post();
        },
        &fn, &done));
    ASSERT_TRUE(done.TimedWait(10000));
  }

  std::unique_ptr<App> app_;
  ReferenceCountedFutureImpl api_{/*num_functions=*/1};
  std::unique_ptr<DatabaseInternal> db_;
};

TEST_F(RepoTest, StartTransactionOnCachedVectorWithoutServerIncrement) {
  SafeFutureHandle<DataSnapshot> handle =
      api_.SafeAlloc<DataSnapshot>(0, DataSnapshot(nullptr));
  Path path("items");

  Optional<Variant> initial_cache;
  Optional<Variant> post_txn_cache;
  RunOnRepoThread([this, &path, handle, &initial_cache, &post_txn_cache]() {
    Repo* repo = db_->repo();
    repo->SetKeepSynchronized(QuerySpec(path), true);
    // Server JSON arrays arrive as Variant::kTypeVector.
    Variant server_array(std::vector<Variant>{
        Variant::FromInt64(10),
        Variant::FromInt64(20),
    });
    repo->OnDataUpdate(path, server_array, /*is_merge=*/false, Tag());
    initial_cache = repo->server_sync_tree()->CalcCompleteEventCache(path, {});

    repo->StartTransaction(
        path,
        [](MutableData* data, void* /*context*/) -> TransactionResult {
          data->Child("0").set_value(Variant::FromInt64(99));
          return kTransactionResultSuccess;
        },
        /*context=*/nullptr, /*delete_context=*/nullptr,
        /*trigger_local_events=*/true, &api_, handle);
    post_txn_cache = repo->server_sync_tree()->CalcCompleteEventCache(path, {});
  });

  ASSERT_TRUE(initial_cache.has_value());
  EXPECT_TRUE(initial_cache->is_vector());

  ASSERT_TRUE(post_txn_cache.has_value());
  ASSERT_TRUE(post_txn_cache->is_map());
  EXPECT_EQ(post_txn_cache->map()["0"], Variant::FromInt64(99));
  EXPECT_EQ(post_txn_cache->map()["1"], Variant::FromInt64(20));
}

TEST_F(RepoTest, StartTransactionOnCachedVectorWithServerIncrement) {
  SafeFutureHandle<DataSnapshot> handle =
      api_.SafeAlloc<DataSnapshot>(0, DataSnapshot(nullptr));
  Path path("scores");

  Optional<Variant> initial_cache;
  Optional<Variant> post_txn_cache;
  RunOnRepoThread([this, &path, handle, &initial_cache, &post_txn_cache]() {
    Repo* repo = db_->repo();
    repo->SetKeepSynchronized(QuerySpec(path), true);
    Variant server_array(std::vector<Variant>{
        Variant::FromInt64(10),
        Variant::FromInt64(20),
    });
    repo->OnDataUpdate(path, server_array, /*is_merge=*/false, Tag());
    initial_cache = repo->server_sync_tree()->CalcCompleteEventCache(path, {});

    repo->StartTransaction(
        path,
        [](MutableData* data, void* /*context*/) -> TransactionResult {
          data->Child("0").set_value(ServerIncrement(5));
          data->Child("1").set_value(ServerIncrement(2.5));
          return kTransactionResultSuccess;
        },
        /*context=*/nullptr, /*delete_context=*/nullptr,
        /*trigger_local_events=*/true, &api_, handle);
    post_txn_cache = repo->server_sync_tree()->CalcCompleteEventCache(path, {});
  });

  ASSERT_TRUE(initial_cache.has_value());
  EXPECT_TRUE(initial_cache->is_vector());

  ASSERT_TRUE(post_txn_cache.has_value());
  ASSERT_TRUE(post_txn_cache->is_map());
  EXPECT_EQ(post_txn_cache->map()["0"], Variant::FromInt64(15));
  EXPECT_TRUE(post_txn_cache->map()["1"].is_double());
  EXPECT_DOUBLE_EQ(post_txn_cache->map()["1"].double_value(), 22.5);
}

}  // namespace
}  // namespace internal
}  // namespace database
}  // namespace firebase
