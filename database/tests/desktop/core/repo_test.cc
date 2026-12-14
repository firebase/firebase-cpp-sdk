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

#include <memory>
#include <vector>

#include "app/src/callback.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/future.h"
#include "app/src/include/firebase/variant.h"
#include "app/src/optional.h"
#include "app/src/path.h"
#include "app/src/semaphore.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "database/src/desktop/connection/persistent_connection.h"
#include "database/src/desktop/core/tag.h"
#include "database/src/desktop/database_desktop.h"
#include "database/src/include/firebase/database/common.h"
#include "database/src/include/firebase/database/data_snapshot.h"
#include "database/src/include/firebase/database/database_reference.h"
#include "database/src/include/firebase/database/mutable_data.h"
#include "database/src/include/firebase/database/transaction.h"
#include "gtest/gtest.h"

namespace firebase {
namespace database {
namespace internal {
namespace {

// Loopback IPv4 literal avoids any external DNS lookup during Repo startup.
constexpr char kDefaultDatabaseUrl[] = "http://127.0.0.1";
constexpr int kSchedulerBarrierTimeoutMs = 5000;

class RepoTransactionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    AppOptions options = firebase::testing::MockAppOptions();
    options.set_database_url(kDefaultDatabaseUrl);
    app_.reset(firebase::testing::CreateApp(options));
    database_ = std::make_unique<DatabaseInternal>(app_.get());
    // Go offline immediately so Repo never attempts a live network connection.
    database_->GoOffline();
    FlushScheduler();
  }

  void TearDown() override {
    FlushScheduler();
    database_.reset();
    app_.reset();
  }

  void FlushScheduler() {
    auto sem = std::make_shared<Semaphore>(0);
    Repo::scheduler().Schedule(callback::NewCallback(
        [](std::shared_ptr<Semaphore> s) { s->Post(); }, sem));
    ASSERT_TRUE(sem->TimedWait(kSchedulerBarrierTimeoutMs));
  }

  void ApplyServerData(const Path& path, const Variant& value) {
    Repo* repo = database_->repo();
    ASSERT_NE(repo, nullptr);
    Repo::scheduler().Schedule(callback::NewCallback(
        [](Repo::ThisRef ref, Path p, Variant v) {
          Repo::ThisRefLock lock(&ref);
          if (lock.GetReference() != nullptr) {
            lock.GetReference()->OnDataUpdate(p, v, /*is_merge=*/false, Tag());
          }
        },
        repo->this_ref(), path, value));
    FlushScheduler();
  }

  std::unique_ptr<App> app_;
  std::unique_ptr<DatabaseInternal> database_;
};

TEST_F(RepoTransactionTest, TransactionAbortOnInitialInvocation) {
  DatabaseReference ref = database_->GetReference("counter");
  // Keep the path synchronized so SyncTree retains seeded server updates.
  ref.SetKeepSynchronized(true);
  FlushScheduler();
  ApplyServerData(Path("counter"), Variant(42));

  struct CallbackState {
    int invocation_count = 0;
    Variant observed_value;
  };
  auto state = std::make_shared<CallbackState>();

  Future<DataSnapshot> future = ref.RunTransaction([state](MutableData* data) {
    ++state->invocation_count;
    state->observed_value = data->value();
    data->set_value(99);
    return kTransactionResultAbort;
  });

  FlushScheduler();

  EXPECT_EQ(state->invocation_count, 1);
  EXPECT_EQ(state->observed_value, Variant(42));
  ASSERT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kErrorTransactionAbortedByUser);
  ASSERT_NE(future.error_message(), nullptr);
  EXPECT_STREQ(future.error_message(),
               GetErrorMessage(kErrorTransactionAbortedByUser));
  EXPECT_STRNE(future.error_message(), "");
  ASSERT_NE(future.result(), nullptr);
  EXPECT_EQ(future.result()->value(), Variant(42));
}

TEST_F(RepoTransactionTest, TransactionAbortOnInitialInvocationWithNullState) {
  DatabaseReference ref = database_->GetReference("empty_counter");
  auto invocation_count = std::make_shared<int>(0);

  Future<DataSnapshot> future =
      ref.RunTransaction([invocation_count](MutableData* data) {
        ++(*invocation_count);
        EXPECT_EQ(data->value(), Variant::Null());
        return kTransactionResultAbort;
      });

  FlushScheduler();

  EXPECT_EQ(*invocation_count, 1);
  ASSERT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kErrorTransactionAbortedByUser);
  ASSERT_NE(future.error_message(), nullptr);
  EXPECT_STREQ(future.error_message(),
               GetErrorMessage(kErrorTransactionAbortedByUser));
  EXPECT_STRNE(future.error_message(), "");
  ASSERT_NE(future.result(), nullptr);
  EXPECT_EQ(future.result()->value(), Variant::Null());
}

TEST_F(RepoTransactionTest, TransactionAbortOnDataStaleRerun) {
  const Path path("fenced_counter");
  DatabaseReference ref = database_->GetReference("fenced_counter");
  // Keep the path synchronized so SyncTree retains seeded server updates.
  ref.SetKeepSynchronized(true);
  FlushScheduler();
  ApplyServerData(path, Variant(10));

  struct CallbackState {
    int invocation_count = 0;
    std::vector<Variant> observed_values;
  };
  auto state = std::make_shared<CallbackState>();

  Future<DataSnapshot> future = ref.RunTransaction([state](MutableData* data) {
    ++state->invocation_count;
    state->observed_values.push_back(data->value());
    if (state->invocation_count == 1) {
      data->set_value(11);
      return kTransactionResultSuccess;
    }
    return kTransactionResultAbort;
  });

  // Allow StartTransaction() and SendTransactionQueue() to queue the write.
  FlushScheduler();
  EXPECT_EQ(state->invocation_count, 1);
  EXPECT_EQ(future.status(), kFutureStatusPending);

  // Simulate another writer updating the path on the server followed by a
  // datastale response to the outstanding CompareAndPut transaction request.
  Repo* repo = database_->repo();
  ASSERT_NE(repo, nullptr);
  Repo::scheduler().Schedule(callback::NewCallback(
      [](Repo::ThisRef ref, Path p) {
        Repo::ThisRefLock lock(&ref);
        if (lock.GetReference() != nullptr) {
          lock.GetReference()->OnDataUpdate(p, Variant(20), /*is_merge=*/false,
                                            Tag());
          lock.GetReference()->connection()->PurgeOutstandingWrites(
              kErrorDataStale);
        }
      },
      repo->this_ref(), path));

  // First flush runs HandleTransactionResponse -> RerunTransactionQueue;
  // second flush runs the deferred RemoveEventCallback.
  FlushScheduler();
  FlushScheduler();

  EXPECT_EQ(state->invocation_count, 2);
  ASSERT_EQ(state->observed_values.size(), 2u);
  EXPECT_EQ(state->observed_values[0], Variant(10));
  EXPECT_EQ(state->observed_values[1], Variant(20));

  ASSERT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kErrorTransactionAbortedByUser);
  ASSERT_NE(future.error_message(), nullptr);
  EXPECT_STREQ(future.error_message(),
               GetErrorMessage(kErrorTransactionAbortedByUser));
  EXPECT_STRNE(future.error_message(), "");
  ASSERT_NE(future.result(), nullptr);
  EXPECT_EQ(future.result()->value(), Variant(20));

  // Verify the optimistic local overwrite (11) was reverted to the server
  // state (20).
  auto cached_state = std::make_shared<Optional<Variant>>();
  Repo::scheduler().Schedule(callback::NewCallback(
      [](Repo::ThisRef ref, Path p, std::shared_ptr<Optional<Variant>> out) {
        Repo::ThisRefLock lock(&ref);
        if (lock.GetReference() != nullptr) {
          *out =
              lock.GetReference()->server_sync_tree()->CalcCompleteEventCache(
                  p, {});
        }
      },
      repo->this_ref(), path, cached_state));
  FlushScheduler();
  ASSERT_TRUE(cached_state->has_value());
  EXPECT_EQ(**cached_state, Variant(20));
}

}  // namespace
}  // namespace internal
}  // namespace database
}  // namespace firebase
