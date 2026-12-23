// Copyright 2020 Google LLC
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

#if defined(FIREBASE_ANDROID_FOR_DESKTOP)
#include <unistd.h>
#define __ANDROID__
#include <jni.h>

#include <functional>

#include "testing/run_all_tests.h"
#endif  // defined(FIREBASE_ANDROID_FOR_DESKTOP)

#if defined(__APPLE__)
#include "TargetConditionals.h"
#endif  // defined(__APPLE__)

// [START installations_includes]
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/log.h"
#include "app/src/time.h"
#include "app/tests/include/firebase/app_for_testing.h"
#include "installations/src/include/firebase/installations.h"
#include "installations/src/installations_internal.h"
// [END installations_includes]

#if defined(FIREBASE_ANDROID_FOR_DESKTOP)
#undef __ANDROID__
#endif  // defined(FIREBASE_ANDROID_FOR_DESKTOP)

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "testing/config.h"
#include "testing/reporter.h"
#include "testing/ticker.h"

using testing::Eq;
using testing::IsNull;
using testing::NotNull;

namespace firebase {
namespace installations {

class InstallationsTest : public ::testing::Test {
 protected:
  void SetUp() override {
    firebase::testing::cppsdk::TickerReset();
    firebase::testing::cppsdk::ConfigSet("{}");
    reporter_.reset();

    firebase_app_ = testing::CreateApp();
    EXPECT_NE(firebase_app_, nullptr) << "Init app failed";
  }

  void TearDown() override {
    delete firebase_app_;
    firebase_app_ = nullptr;

    EXPECT_THAT(reporter_.getFakeReports(),
                ::testing::Eq(reporter_.getExpectations()));
  }

  // Wait for a future up to the specified number of milliseconds.
  template <typename T>
  static void WaitForFutureWithTimeout(
      const Future<T>& future,
      int timeout_milliseconds = kFutureTimeoutMilliseconds,
      FutureStatus expected_status = kFutureStatusComplete) {
    while (future.status() != expected_status && timeout_milliseconds-- > 0) {
      ::firebase::internal::Sleep(1);
    }
  }

  // Validate that a future completed successfully and has the specified
  // result.
  template <typename T>
  static void CheckSuccessWithValue(const Future<T>& future, const T& result) {
    WaitForFutureWithTimeout<T>(future);
    EXPECT_THAT(future.status(), Eq(kFutureStatusComplete));
    EXPECT_THAT(*future.result(), Eq(result));
  }

  // Validate that a future completed successfully.
  static void CheckSuccess(const Future<void>& future) {
    WaitForFutureWithTimeout<void>(future);
    EXPECT_THAT(future.status(), Eq(kFutureStatusComplete));
  }

  App* firebase_app_ = nullptr;
  firebase::testing::cppsdk::Reporter reporter_;
  // Default time to wait for future status changes.
  static const int kFutureTimeoutMilliseconds = 1000;
};

// Check SetUp and TearDown working well.
TEST_F(InstallationsTest, InitializeAndTerminate) {
  auto* installations = Installations::GetInstance(firebase_app_);
  EXPECT_THAT(installations, NotNull());
  delete installations;
}

TEST_F(InstallationsTest, InitializeTwice) {
  auto* installations1 = Installations::GetInstance(firebase_app_);
  EXPECT_THAT(installations1, NotNull());

  auto* installations2 = Installations::GetInstance(firebase_app_);
  EXPECT_THAT(installations2, NotNull());

  EXPECT_EQ(installations1, installations2);
  delete installations1;
}

TEST_F(InstallationsTest, GetId) {
  auto* installations = Installations::GetInstance(firebase_app_);
  const std::string expected_value("FakeId");
  CheckSuccessWithValue(installations->GetId(), expected_value);
  CheckSuccessWithValue(installations->GetIdLastResult(), expected_value);
  delete installations;
}

TEST_F(InstallationsTest, GetToken) {
  auto* installations = Installations::GetInstance(firebase_app_);
  const std::string expected_value("FakeToken");
  CheckSuccessWithValue(installations->GetToken(false), expected_value);
  CheckSuccessWithValue(installations->GetTokenLastResult(), expected_value);
  delete installations;
}

TEST_F(InstallationsTest, GetTokenForceRefresh) {
  auto* installations = Installations::GetInstance(firebase_app_);
  const std::string expected_value("FakeTokenForceRefresh");
  CheckSuccessWithValue(installations->GetToken(true), expected_value);
  CheckSuccessWithValue(installations->GetTokenLastResult(), expected_value);
  delete installations;
}

TEST_F(InstallationsTest, DestroyAppBeforeInstallationsClearsCachedInstance) {
  Installations* installations1 = Installations::GetInstance(firebase_app_);
  ASSERT_THAT(installations1, NotNull());
  CheckSuccessWithValue(installations1->GetId(), std::string("FakeId"));

  // Deleting the App first runs CleanupNotifier -> DeleteInternal(), which
  // tears down installations_internal_ and removes the entry from the per-App
  // map so a recreated App cannot observe a gutted Installations shell.
  delete firebase_app_;
  firebase_app_ = nullptr;
  EXPECT_EQ(installations1->GetId().status(), kFutureStatusInvalid);
  EXPECT_EQ(installations1->app(), nullptr);

  firebase_app_ = testing::CreateApp();
  ASSERT_THAT(firebase_app_, NotNull());

  Installations* installations2 = Installations::GetInstance(firebase_app_);
  ASSERT_THAT(installations2, NotNull());
  EXPECT_NE(installations2, installations1);
  CheckSuccessWithValue(installations2->GetId(), std::string("FakeId"));

  // Deleting the already-cleaned-up installations1 (for example from a
  // late-running static std::unique_ptr destructor) must be a no-op and must
  // not evict installations2 even if the allocator reused the App* address.
  delete installations1;
  EXPECT_EQ(Installations::GetInstance(firebase_app_), installations2);
  CheckSuccessWithValue(installations2->GetId(), std::string("FakeId"));

  delete installations2;
}

#if FIREBASE_PLATFORM_DESKTOP && !defined(FIREBASE_ANDROID_FOR_DESKTOP)
// Only the desktop implementation can be told to fail initialization.
TEST_F(InstallationsTest, GetInstanceReturnsNullWhenInitializationFails) {
  internal::InstallationsInternal::SetInitializationFailsForTesting(true);
  // GetInstance() also has to delete the instance it could not initialize;
  // only a leak checker can see that part.
  Installations* failed_installations =
      Installations::GetInstance(firebase_app_);
  internal::InstallationsInternal::SetInitializationFailsForTesting(false);
  EXPECT_THAT(failed_installations, IsNull());

  // The instance that failed to initialize must not be cached for the App.
  Installations* installations = Installations::GetInstance(firebase_app_);
  ASSERT_THAT(installations, NotNull());
  CheckSuccessWithValue(installations->GetId(), std::string("FakeId"));
  delete installations;
}
#endif  // FIREBASE_PLATFORM_DESKTOP && !defined(FIREBASE_ANDROID_FOR_DESKTOP)

}  // namespace installations
}  // namespace firebase
