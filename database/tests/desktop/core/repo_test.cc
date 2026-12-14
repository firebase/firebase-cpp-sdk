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

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "app/src/callback.h"
#include "app/src/function_registry.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/future.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/include/firebase/variant.h"
#include "app/src/reference_counted_future_impl.h"
#include "app/src/semaphore.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "database/src/desktop/connection/persistent_connection.h"
#include "database/src/desktop/database_desktop.h"
#include "database/src/desktop/transaction_data.h"
#include "database/src/include/firebase/database/common.h"
#include "database/src/include/firebase/database/data_snapshot.h"
#include "database/src/include/firebase/database/database_reference.h"
#include "database/src/include/firebase/database/mutable_data.h"
#include "database/src/include/firebase/database/transaction.h"
#include "gtest/gtest.h"

namespace firebase {
namespace database {
namespace internal {

namespace connection {

class PersistentConnectionTestPeer {
 public:
  static size_t OutstandingPutCount(const PersistentConnection& conn) {
    return conn.outstanding_puts_.size();
  }

  static bool DeliverOldestPutResponse(PersistentConnection* conn,
                                       const Variant& message) {
    if (conn->outstanding_puts_.empty()) {
      return false;
    }
    auto it = conn->outstanding_puts_.begin();
    const uint64_t write_id = it->first;
    ResponsePtr response = it->second->response;
    conn->HandlePutResponse(message, response, write_id);
    return true;
  }
};

}  // namespace connection

namespace {

constexpr int kWaitTimeoutMs = 5000;
constexpr char kTestDatabaseUrl[] = "https://repo-test.firebaseio.com";
constexpr char kTestPackageName[] = "com.google.firebase.database.repo_test";

Variant MakeServerPutResponse(const char* status, const char* data = nullptr) {
  Variant message = Variant::EmptyMap();
  message.map()["s"] = status;
  if (data != nullptr) {
    message.map()["d"] = data;
  }
  return message;
}

class RepoTransactionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auth_future_api_ = std::make_unique<ReferenceCountedFutureImpl>(1);
    {
      MutexLock lock(auth_mutex_);
      active_test_ = this;
    }

    AppOptions options = firebase::testing::MockAppOptions();
    options.set_package_name(kTestPackageName);
    options.set_database_url(kTestDatabaseUrl);
    app_.reset(firebase::testing::CreateApp(options));
    ASSERT_NE(app_, nullptr);

    // Hold PersistentConnection in kGettingToken until GoOffline() interrupts
    // it so no real network sockets or DNS lookups occur.
    app_->function_registry()->RegisterFunction(
        ::firebase::internal::FnAuthGetTokenAsync, &FakeAuthGetTokenAsync);

    db_ = std::make_unique<DatabaseInternal>(app_.get());
    db_->GoOffline();
    FlushScheduler();
    ASSERT_NE(db_->repo(), nullptr);
    ASSERT_NE(db_->repo()->server_sync_tree(), nullptr);
  }

  void TearDown() override {
    if (db_ && db_->repo()) {
      FlushScheduler();
    }
    db_.reset();

    {
      MutexLock lock(auth_mutex_);
      for (const auto& handle : pending_auth_handles_) {
        auth_future_api_->Complete(handle, kErrorNone);
      }
      pending_auth_handles_.clear();
      active_test_ = nullptr;
    }

    app_.reset();
    auth_future_api_.reset();
  }

  static bool FakeAuthGetTokenAsync(App* /*app*/, void* /*args*/, void* out) {
    MutexLock lock(auth_mutex_);
    if (active_test_ == nullptr || active_test_->auth_future_api_ == nullptr) {
      return false;
    }
    SafeFutureHandle<std::string> handle =
        active_test_->auth_future_api_->SafeAlloc<std::string>(0);
    active_test_->pending_auth_handles_.push_back(handle);
    *static_cast<Future<std::string>*>(out) =
        MakeFuture(active_test_->auth_future_api_.get(), handle);
    return true;
  }

  void FlushScheduler() {
    auto sem = std::make_shared<Semaphore>(0);
    Repo::scheduler().Schedule([sem]() { sem->Post(); });
    ASSERT_TRUE(sem->TimedWait(kWaitTimeoutMs));
  }

  size_t GetOutstandingPutCount() {
    auto count = std::make_shared<std::atomic<size_t>>(0);
    auto sem = std::make_shared<Semaphore>(0);
    Repo::ThisRef repo_ref = db_->repo()->this_ref();
    Repo::scheduler().Schedule([repo_ref, count, sem]() mutable {
      Repo::ThisRefLock lock(&repo_ref);
      if (Repo* repo = lock.GetReference()) {
        if (repo->connection() != nullptr) {
          count->store(
              connection::PersistentConnectionTestPeer::OutstandingPutCount(
                  *repo->connection()));
        }
      }
      sem->Post();
    });
    EXPECT_TRUE(sem->TimedWait(kWaitTimeoutMs));
    return count->load();
  }

  bool DeliverPutResponse(const Variant& message) {
    auto delivered = std::make_shared<std::atomic<bool>>(false);
    auto sem = std::make_shared<Semaphore>(0);
    Repo::ThisRef repo_ref = db_->repo()->this_ref();
    Repo::scheduler().Schedule([repo_ref, message, delivered, sem]() mutable {
      Repo::ThisRefLock lock(&repo_ref);
      if (Repo* repo = lock.GetReference()) {
        if (repo->connection() != nullptr) {
          delivered->store(
              connection::PersistentConnectionTestPeer::
                  DeliverOldestPutResponse(repo->connection(), message));
        }
      }
      sem->Post();
    });
    EXPECT_TRUE(sem->TimedWait(kWaitTimeoutMs));
    return delivered->load();
  }

  void WaitForFuture(const FutureBase& future) {
    auto sem = std::make_shared<Semaphore>(0);
    future.OnCompletion([sem](const FutureBase&) { sem->Post(); });
    ASSERT_TRUE(sem->TimedWait(kWaitTimeoutMs));
    // Flush any deferred RemoveEventCallback scheduled by
    // RerunTransactionQueue before the test tears down Repo.
    FlushScheduler();
  }

  static Mutex auth_mutex_;
  static RepoTransactionTest* active_test_;

  std::unique_ptr<ReferenceCountedFutureImpl> auth_future_api_;
  std::vector<SafeFutureHandle<std::string>> pending_auth_handles_;
  std::unique_ptr<App> app_;
  std::unique_ptr<DatabaseInternal> db_;
};

Mutex RepoTransactionTest::auth_mutex_;
RepoTransactionTest* RepoTransactionTest::active_test_ = nullptr;

TEST_F(RepoTransactionTest, PermissionDeniedWithCustomMessagePropagates) {
  DatabaseReference ref = db_->GetReference("items/fenced");
  Future<DataSnapshot> future = ref.RunTransaction([](MutableData* data) {
    data->set_value(42);
    return kTransactionResultSuccess;
  });

  FlushScheduler();
  ASSERT_EQ(GetOutstandingPutCount(), 1u);
  ASSERT_TRUE(DeliverPutResponse(MakeServerPutResponse(
      "permission_denied", "Permission denied by security rules")));

  WaitForFuture(future);
  EXPECT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kErrorPermissionDenied);
  EXPECT_STREQ(future.error_message(), "Permission denied by security rules");
}

TEST_F(RepoTransactionTest,
       PermissionDeniedEmptyMessageFallsBackToDefaultErrorMessage) {
  DatabaseReference ref = db_->GetReference("items/empty_msg");
  Future<DataSnapshot> future = ref.RunTransaction([](MutableData* data) {
    data->set_value("attempt");
    return kTransactionResultSuccess;
  });

  FlushScheduler();
  ASSERT_EQ(GetOutstandingPutCount(), 1u);
  ASSERT_TRUE(
      DeliverPutResponse(MakeServerPutResponse("permission_denied", "")));

  WaitForFuture(future);
  EXPECT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kErrorPermissionDenied);
  EXPECT_STREQ(future.error_message(), GetErrorMessage(kErrorPermissionDenied));
}

TEST_F(RepoTransactionTest,
       PermissionDeniedMissingMessageFallsBackToDefaultErrorMessage) {
  DatabaseReference ref = db_->GetReference("items/missing_msg");
  Future<DataSnapshot> future = ref.RunTransaction([](MutableData* data) {
    data->set_value("attempt");
    return kTransactionResultSuccess;
  });

  FlushScheduler();
  ASSERT_EQ(GetOutstandingPutCount(), 1u);
  ASSERT_TRUE(DeliverPutResponse(MakeServerPutResponse("permission_denied")));

  WaitForFuture(future);
  EXPECT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kErrorPermissionDenied);
  EXPECT_STREQ(future.error_message(), GetErrorMessage(kErrorPermissionDenied));
}

TEST_F(RepoTransactionTest, ServerMaxRetriesWithCustomMessagePropagates) {
  DatabaseReference ref = db_->GetReference("items/server_maxretries");
  Future<DataSnapshot> future = ref.RunTransaction([](MutableData* data) {
    data->set_value(7);
    return kTransactionResultSuccess;
  });

  FlushScheduler();
  ASSERT_EQ(GetOutstandingPutCount(), 1u);
  ASSERT_TRUE(DeliverPutResponse(MakeServerPutResponse(
      "maxretries", "Server rejected after too many retries")));

  WaitForFuture(future);
  EXPECT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kErrorMaxRetries);
  EXPECT_STREQ(future.error_message(),
               "Server rejected after too many retries");
}

TEST_F(RepoTransactionTest,
       ServerMaxRetriesEmptyMessageFallsBackToDefaultErrorMessage) {
  DatabaseReference ref = db_->GetReference("items/server_maxretries_empty");
  Future<DataSnapshot> future = ref.RunTransaction([](MutableData* data) {
    data->set_value(8);
    return kTransactionResultSuccess;
  });

  FlushScheduler();
  ASSERT_EQ(GetOutstandingPutCount(), 1u);
  ASSERT_TRUE(DeliverPutResponse(MakeServerPutResponse("maxretries", "")));

  WaitForFuture(future);
  EXPECT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kErrorMaxRetries);
  EXPECT_STREQ(future.error_message(), GetErrorMessage(kErrorMaxRetries));
}

TEST_F(RepoTransactionTest,
       LocalMaxRetriesAfterDataStalePropagatesErrorAndMessage) {
  std::atomic<int> invocations{0};
  DatabaseReference ref = db_->GetReference("items/local_maxretries");
  Future<DataSnapshot> future =
      ref.RunTransaction([&invocations](MutableData* data) {
        data->set_value(++invocations);
        return kTransactionResultSuccess;
      });

  FlushScheduler();
  for (int i = 0; i < TransactionData::kTransactionMaxRetries; ++i) {
    ASSERT_EQ(GetOutstandingPutCount(), 1u) << "iteration " << i;
    ASSERT_TRUE(DeliverPutResponse(MakeServerPutResponse("datastale", "")))
        << "iteration " << i;
  }

  WaitForFuture(future);
  EXPECT_EQ(invocations.load(), TransactionData::kTransactionMaxRetries);
  EXPECT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kErrorMaxRetries);
  EXPECT_STREQ(future.error_message(), GetErrorMessage(kErrorMaxRetries));
}

TEST_F(RepoTransactionTest, OtherServerErrorsAndUnknownStatusPropagate) {
  {
    DatabaseReference ref = db_->GetReference("items/unavailable");
    Future<DataSnapshot> future = ref.RunTransaction([](MutableData* data) {
      data->set_value(1);
      return kTransactionResultSuccess;
    });
    FlushScheduler();
    ASSERT_TRUE(DeliverPutResponse(
        MakeServerPutResponse("unavailable", "Service temporarily offline")));
    WaitForFuture(future);
    EXPECT_EQ(future.error(), kErrorUnavailable);
    EXPECT_STREQ(future.error_message(), "Service temporarily offline");
  }

  {
    DatabaseReference ref = db_->GetReference("items/disconnected");
    Future<DataSnapshot> future = ref.RunTransaction([](MutableData* data) {
      data->set_value(2);
      return kTransactionResultSuccess;
    });
    FlushScheduler();
    ASSERT_TRUE(DeliverPutResponse(MakeServerPutResponse("disconnected", "")));
    WaitForFuture(future);
    EXPECT_EQ(future.error(), kErrorDisconnected);
    EXPECT_STREQ(future.error_message(), GetErrorMessage(kErrorDisconnected));
  }

  {
    DatabaseReference ref = db_->GetReference("items/unrecognized");
    Future<DataSnapshot> future = ref.RunTransaction([](MutableData* data) {
      data->set_value(3);
      return kTransactionResultSuccess;
    });
    FlushScheduler();
    ASSERT_TRUE(DeliverPutResponse(MakeServerPutResponse(
        "unrecognized_status", "Custom unknown failure detail")));
    WaitForFuture(future);
    EXPECT_EQ(future.error(), kErrorUnknownError);
    EXPECT_STREQ(future.error_message(), "Custom unknown failure detail");
  }
  {
    DatabaseReference ref = db_->GetReference("items/operation_failed");
    Future<DataSnapshot> future = ref.RunTransaction([](MutableData* data) {
      data->set_value(4);
      return kTransactionResultSuccess;
    });
    FlushScheduler();
    ASSERT_TRUE(DeliverPutResponse(
        MakeServerPutResponse("failure", "Backend validation failed")));
    WaitForFuture(future);
    EXPECT_EQ(future.error(), kErrorOperationFailed);
    EXPECT_STREQ(future.error_message(), "Backend validation failed");
  }
}

TEST_F(RepoTransactionTest, DataStaleThenPermissionDeniedPropagatesError) {
  std::atomic<int> invocations{0};
  DatabaseReference ref = db_->GetReference("items/stale_then_denied");
  Future<DataSnapshot> future =
      ref.RunTransaction([&invocations](MutableData* data) {
        data->set_value(++invocations);
        return kTransactionResultSuccess;
      });

  FlushScheduler();
  ASSERT_EQ(GetOutstandingPutCount(), 1u);
  ASSERT_TRUE(DeliverPutResponse(MakeServerPutResponse("datastale", "")));
  ASSERT_EQ(GetOutstandingPutCount(), 1u);
  ASSERT_TRUE(DeliverPutResponse(
      MakeServerPutResponse("permission_denied", "Denied after rerun")));

  WaitForFuture(future);
  EXPECT_EQ(invocations.load(), 2);
  EXPECT_EQ(future.error(), kErrorPermissionDenied);
  EXPECT_STREQ(future.error_message(), "Denied after rerun");
}

TEST_F(RepoTransactionTest, SuccessCompletesWithNoErrorAndSnapshot) {
  DatabaseReference ref = db_->GetReference("items/ok");
  Future<DataSnapshot> future = ref.RunTransaction([](MutableData* data) {
    data->set_value("committed");
    return kTransactionResultSuccess;
  });

  FlushScheduler();
  ASSERT_EQ(GetOutstandingPutCount(), 1u);
  ASSERT_TRUE(DeliverPutResponse(MakeServerPutResponse("ok", "")));

  WaitForFuture(future);
  EXPECT_EQ(future.status(), kFutureStatusComplete);
  EXPECT_EQ(future.error(), kErrorNone);
  EXPECT_STREQ(future.error_message(), "");
  ASSERT_NE(future.result(), nullptr);
  EXPECT_EQ(future.result()->value(), Variant("committed"));
}

}  // namespace
}  // namespace internal
}  // namespace database
}  // namespace firebase
