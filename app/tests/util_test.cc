/*
 * Copyright 2020 Google LLC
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

#include "app/src/util.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace firebase {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;

struct ScopedAppCallbackReset {
  ~ScopedAppCallbackReset() { AppCallback::ResetAllToDefaults(); }
};

std::vector<std::string>* g_created_order = nullptr;
std::vector<std::string>* g_destroyed_order = nullptr;
bool g_duplicate_invoked = false;

InitResult RecordCreated(const char* name, InitResult result) {
  if (g_created_order != nullptr) g_created_order->push_back(name);
  return result;
}

void RecordDestroyed(const char* name) {
  if (g_destroyed_order != nullptr) g_destroyed_order->push_back(name);
}

InitResult CreatedM(App* /*app*/) {
  return RecordCreated("util_test_cb_m", kInitResultSuccess);
}
void DestroyedM(App* /*app*/) { RecordDestroyed("util_test_cb_m"); }

InitResult CreatedZ(App* /*app*/) {
  return RecordCreated("util_test_cb_z", kInitResultFailedMissingDependency);
}
void DestroyedZ(App* /*app*/) { RecordDestroyed("util_test_cb_z"); }

InitResult CreatedA(App* /*app*/) {
  return RecordCreated("util_test_cb_a", kInitResultSuccess);
}
void DestroyedA(App* /*app*/) { RecordDestroyed("util_test_cb_a"); }

InitResult CreatedC(App* /*app*/) {
  return RecordCreated("util_test_cb_c", kInitResultSuccess);
}
void DestroyedC(App* /*app*/) { RecordDestroyed("util_test_cb_c"); }

InitResult CreatedDuplicateM(App* /*app*/) {
  g_duplicate_invoked = true;
  return kInitResultFailedMissingDependency;
}
void DestroyedDuplicateM(App* /*app*/) { g_duplicate_invoked = true; }

// Registered in unsorted order (middle, tail, head, middle, duplicate) with
// static storage duration so the intrusive list nodes remain valid until exit.
AppCallback g_cb_m("util_test_cb_m", CreatedM, DestroyedM, false);
AppCallback g_cb_z("util_test_cb_z", CreatedZ, DestroyedZ, false);
AppCallback g_cb_a("util_test_cb_a", CreatedA, DestroyedA, false);
AppCallback g_cb_c("util_test_cb_c", CreatedC, DestroyedC, false);
AppCallback g_cb_m_dup("util_test_cb_m", CreatedDuplicateM, DestroyedDuplicateM,
                       true);

TEST(UtilTest, SplitStringRegularCase) {
  EXPECT_THAT(SplitString("a/b/c", '/'), ElementsAre("a", "b", "c"));
}

TEST(UtilTest, SplitStringNoDelimeters) {
  EXPECT_THAT(SplitString("a", '/'), ElementsAre("a"));
}

TEST(UtilTest, SplitStringTrailingDelimeter) {
  EXPECT_THAT(SplitString("a/b/c/", '/'), ElementsAre("a", "b", "c"));
}

TEST(UtilTest, SplitStringLeadingDelimeter) {
  EXPECT_THAT(SplitString("/a/b/c", '/'), ElementsAre("a", "b", "c"));
}

TEST(UtilTest, SplitStringConsecutiveDelimeters) {
  EXPECT_THAT(SplitString("a///b/c", '/'), ElementsAre("a", "b", "c"));
  EXPECT_THAT(SplitString("///a///b///c///", '/'), ElementsAre("a", "b", "c"));
}

TEST(UtilTest, SplitStringEmptyString) {
  EXPECT_THAT(SplitString("", '/'), IsEmpty());
}

TEST(UtilTest, SplitStringDelimetersOnly) {
  EXPECT_THAT(SplitString("///", '/'), IsEmpty());
}

TEST(UtilTest, CreateApiIdentifierUnique) {
  int v1, v2;
  EXPECT_STRNE(CreateApiIdentifier("Test", &v1).c_str(),
               CreateApiIdentifier("Test", &v2).c_str());
}

TEST(UtilTest, CreateApiIdentifierReallyUnique) {
  int v1;
  EXPECT_STRNE(CreateApiIdentifier("Test", &v1).c_str(),
               CreateApiIdentifier("Test", &v1).c_str());
}

TEST(UtilTest, StaticFutureDataCreateCleanupAndRecreate) {
  int module_a = 0;
  int module_b = 0;

  StaticFutureData* data_a =
      StaticFutureData::GetFutureDataForModule(&module_a, 2);
  ASSERT_NE(data_a, nullptr);
  EXPECT_EQ(StaticFutureData::GetFutureDataForModule(&module_a, 2), data_a);

  StaticFutureData* data_b =
      StaticFutureData::GetFutureDataForModule(&module_b, 3);
  ASSERT_NE(data_b, nullptr);
  EXPECT_NE(data_a, data_b);

  StaticFutureData::CleanupFutureDataForModule(&module_a);
  StaticFutureData::CleanupFutureDataForModule(&module_b);

  StaticFutureData* recreated_a =
      StaticFutureData::GetFutureDataForModule(&module_a, 2);
  ASSERT_NE(recreated_a, nullptr);
  StaticFutureData::CleanupFutureDataForModule(&module_a);
}

TEST(UtilTest, StaticFutureDataReentrantCleanupInCallbackDestructor) {
  int module_id = 0;
  int destructor_calls = 0;

  struct ReentrantGuard {
    ReentrantGuard(const void* mod, int* calls)
        : module_ptr(mod), calls_ptr(calls) {}
    ReentrantGuard(const ReentrantGuard&) = delete;
    ReentrantGuard(ReentrantGuard&&) = delete;
    ReentrantGuard& operator=(const ReentrantGuard&) = delete;
    ReentrantGuard& operator=(ReentrantGuard&&) = delete;
    ~ReentrantGuard() {
      ++(*calls_ptr);
      // Re-entering CleanupFutureDataForModule for the same module while its
      // ReferenceCountedFutureImpl is being destroyed must be a safe no-op.
      StaticFutureData::CleanupFutureDataForModule(module_ptr);
    }

    const void* module_ptr;
    int* calls_ptr;
  };

  StaticFutureData* data =
      StaticFutureData::GetFutureDataForModule(&module_id, 1);
  ASSERT_NE(data, nullptr);
  SafeFutureHandle<void> handle = data->api()->SafeAlloc<void>(0);
  Future<void> future(data->api(), handle.get());
  auto guard = std::make_shared<ReentrantGuard>(&module_id, &destructor_calls);
  future.OnCompletion([guard](const Future<void>&) {});
  guard.reset();

  EXPECT_EQ(future.status(), kFutureStatusPending);
  EXPECT_EQ(destructor_calls, 0);
  StaticFutureData::CleanupFutureDataForModule(&module_id);
  EXPECT_EQ(destructor_calls, 1);

  // Ensure future data can be recreated cleanly after re-entrant cleanup.
  StaticFutureData* recreated =
      StaticFutureData::GetFutureDataForModule(&module_id, 1);
  ASSERT_NE(recreated, nullptr);
  StaticFutureData::CleanupFutureDataForModule(&module_id);
}

TEST(UtilTest, AppCallbackIntrusiveListSortedAndDeduplicated) {
  ScopedAppCallbackReset reset_guard;

  // Duplicate registration of "util_test_cb_m" with enabled_by_default=true
  // must have been ignored, preserving the original enabled_by_default=false
  // entry.
  EXPECT_FALSE(AppCallback::GetEnabledByName("util_test_cb_m"));
  EXPECT_FALSE(AppCallback::GetEnabledByName("util_test_cb_nonexistent"));

  // Unknown names must be a safe no-op.
  AppCallback::SetEnabledByName("util_test_cb_nonexistent", true);
  EXPECT_FALSE(AppCallback::GetEnabledByName("util_test_cb_nonexistent"));

  AppCallback::SetEnabledAll(false);
  AppCallback::SetEnabledByName("util_test_cb_z", true);
  AppCallback::SetEnabledByName("util_test_cb_a", true);
  AppCallback::SetEnabledByName("util_test_cb_m", true);
  AppCallback::SetEnabledByName("util_test_cb_c", true);
  EXPECT_TRUE(AppCallback::GetEnabledByName("util_test_cb_a"));
  EXPECT_TRUE(AppCallback::GetEnabledByName("util_test_cb_c"));
  EXPECT_TRUE(AppCallback::GetEnabledByName("util_test_cb_m"));
  EXPECT_TRUE(AppCallback::GetEnabledByName("util_test_cb_z"));

  std::vector<std::string> created;
  std::vector<std::string> destroyed;
  g_created_order = &created;
  g_destroyed_order = &destroyed;
  g_duplicate_invoked = false;

  std::map<std::string, InitResult> results;
  AppCallback::NotifyAllAppCreated(nullptr, &results);
  AppCallback::NotifyAllAppDestroyed(nullptr);

  g_created_order = nullptr;
  g_destroyed_order = nullptr;

  EXPECT_FALSE(g_duplicate_invoked);
  EXPECT_THAT(created, ElementsAre("util_test_cb_a", "util_test_cb_c",
                                   "util_test_cb_m", "util_test_cb_z"));
  EXPECT_THAT(destroyed, ElementsAre("util_test_cb_a", "util_test_cb_c",
                                     "util_test_cb_m", "util_test_cb_z"));
  EXPECT_EQ(results["util_test_cb_a"], kInitResultSuccess);
  EXPECT_EQ(results["util_test_cb_c"], kInitResultSuccess);
  EXPECT_EQ(results["util_test_cb_m"], kInitResultSuccess);
  EXPECT_EQ(results["util_test_cb_z"], kInitResultFailedMissingDependency);

  AppCallback::ResetAllToDefaults();
  EXPECT_FALSE(AppCallback::GetEnabledByName("util_test_cb_a"));
  EXPECT_FALSE(AppCallback::GetEnabledByName("util_test_cb_m"));
}

}  // namespace
}  // namespace firebase
