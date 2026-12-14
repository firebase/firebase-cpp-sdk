// Copyright 2019 Google LLC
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

#ifndef FIREBASE_APP_SRC_SECURE_USER_SECURE_MANAGER_H_
#define FIREBASE_APP_SRC_SECURE_USER_SECURE_MANAGER_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "app/src/include/firebase/future.h"
#include "app/src/reference_counted_future_impl.h"
#include "app/src/scheduler.h"
#include "app/src/secure/user_secure_data_handle.h"
#include "app/src/secure/user_secure_internal.h"

namespace firebase {
namespace app {
namespace secure {

enum SecureOperationType {
  kLoadUserData,
  kSaveUserData,
  kDeleteUserData,
  kDeleteAllData,
};

class UserSecureManager {
 public:
  explicit UserSecureManager(const char* domain, const char* app_id);
  ~UserSecureManager();

  // Overloaded constructor to set the internal instance.
  explicit UserSecureManager(
      std::unique_ptr<UserSecureInternal> user_secure_internal);

  // Load persisted user data for given app name.
  Future<std::string> LoadUserData(const std::string& app_name);

  // Save user data under the key of given app name.
  Future<void> SaveUserData(const std::string& app_name,
                            const std::string& user_data);

  // Delete user data under the given app name.
  Future<void> DeleteUserData(const std::string& app_name);

  // Delete all user data.
  Future<void> DeleteAllData();

  // Decode the given ASCII string into binary data.
  static bool AsciiToBinary(const std::string& encoded, std::string* decoded);
  // Encode the given binary string into ASCII-friendly data.
  static void BinaryToAscii(const std::string& original, std::string* encoded);

  // Exposed for unit testing only.
  const scheduler::Scheduler* scheduler_for_testing() const {
    return scheduler_.get();
  }
  // Exposed for unit testing only. Invoked in ~UserSecureManager() right after
  // `shutting_down` is set and before waiting for live tasks to drain.
  void SetShutdownHookForTesting(std::function<void()> hook);

 private:
  struct TaskTracker;
  class TaskToken;
  template <typename T, typename WorkFn>
  class ManagedSecureTask;

  template <typename T, typename WorkFn>
  Future<T> ScheduleOperation(SecureOperationType operation_type,
                              UserSecureFn fn_idx, const std::string& app_name,
                              const std::string& user_data, WorkFn work_fn);

  // Member declaration order ensures reverse-order teardown destroys
  // `scheduler_` and `task_tracker_` before `future_api_` and `user_secure_`.
  std::unique_ptr<UserSecureInternal> user_secure_;
  ReferenceCountedFutureImpl future_api_;
  std::shared_ptr<TaskTracker> task_tracker_;
  std::shared_ptr<scheduler::Scheduler> scheduler_;
};

}  // namespace secure
}  // namespace app
}  // namespace firebase

#endif  // FIREBASE_APP_SRC_SECURE_USER_SECURE_MANAGER_H_
