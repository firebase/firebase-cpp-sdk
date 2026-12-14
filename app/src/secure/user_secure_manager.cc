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

#include "app/src/secure/user_secure_manager.h"

#include <cstdint>
#include <utility>

#include "app/src/base64.h"
#include "app/src/callback.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/secure/user_secure_internal.h"

// Only build this implementation on desktop. If building for iOS or Android,
// omit it entirely. Until we implement UserSecureInternal for those platforms,
// referencing this class will cause a linker error.
// TODO(b/132622988): Add mobile support.

#if FIREBASE_PLATFORM_DESKTOP

#include <condition_variable>
#include <mutex>

#include "app/src/assert.h"
#include "app/src/no_destructor.h"

#if defined(_WIN32)
#include "app/src/secure/user_secure_windows_internal.h"
#define USER_SECURE_TYPE UserSecureWindowsInternal

#elif defined(TARGET_OS_OSX) && TARGET_OS_OSX
#include "app/src/secure/user_secure_darwin_internal.h"
#define USER_SECURE_TYPE UserSecureDarwinInternal

#elif defined(__linux__)
#include "app/src/secure/user_secure_linux_internal.h"
#define USER_SECURE_TYPE UserSecureLinuxInternal

#else  // Unknown platform, use fake version.
#warning "No secure storage is available on this platform."
#include "app/src/secure/user_secure_fake_internal.h"
#define USER_SECURE_TYPE UserSecureFakeInternal
#endif

namespace firebase {
namespace app {
namespace secure {

namespace {

constexpr size_t kSecureOperationTypeCount = 4;
static_assert(kLoadUserData == 0 && kSaveUserData == 1 &&
                  kDeleteUserData == 2 && kDeleteAllData == 3,
              "SecureOperationType enumerators must stay dense [0, 3].");

struct SharedSchedulerRegistry {
  // Uses std::mutex instead of firebase::Mutex so NoDestructor never leaks a
  // Windows kernel semaphore handle.
  std::mutex mutex;
  std::weak_ptr<scheduler::Scheduler> scheduler;
};

SharedSchedulerRegistry& GetSharedSchedulerRegistry() {
  static NoDestructor<SharedSchedulerRegistry> registry;
  return *registry;
}

std::shared_ptr<scheduler::Scheduler> AcquireSharedScheduler() {
  auto& registry = GetSharedSchedulerRegistry();
  std::lock_guard<std::mutex> lock(registry.mutex);
  std::shared_ptr<scheduler::Scheduler> scheduler = registry.scheduler.lock();
  if (!scheduler) {
    scheduler = std::make_shared<scheduler::Scheduler>();
    registry.scheduler = scheduler;
  }
  return scheduler;
}

}  // namespace

struct UserSecureManager::TaskTracker {
  std::mutex mutex;
  std::condition_variable cv;
  size_t live_tasks = 0;
  bool shutting_down = false;
  // Monotonic generation per SecureOperationType. Superseding an operation
  // increments its slot under `mutex` without calling RequestHandle::Cancel(),
  // avoiding RequestStatusBlock::mutex self-deadlocks and main-thread stalls
  // behind slow OS keystore IPC.
  uint64_t latest_op_gen[kSecureOperationTypeCount] = {};
  std::function<void()> on_shutdown_for_testing;
};

class UserSecureManager::TaskToken {
 public:
  TaskToken() = default;

  // Caller must hold tracker->mutex; increments live_tasks atomically with
  // the shutting_down check.
  static TaskToken AcquireLocked(std::shared_ptr<TaskTracker> tracker) {
    ++tracker->live_tasks;
    return TaskToken(std::move(tracker));
  }

  TaskToken(TaskToken&& other) noexcept : tracker_(std::move(other.tracker_)) {}
  TaskToken& operator=(TaskToken&& other) noexcept {
    FIREBASE_ASSERT(tracker_ == nullptr);
    tracker_ = std::move(other.tracker_);
    return *this;
  }

  TaskToken(const TaskToken&) = delete;
  TaskToken& operator=(const TaskToken&) = delete;

  ~TaskToken() {
    if (!tracker_) return;
    bool drained = false;
    {
      std::lock_guard<std::mutex> lock(tracker_->mutex);
      FIREBASE_ASSERT(tracker_->live_tasks > 0);
      --tracker_->live_tasks;
      drained = (tracker_->live_tasks == 0);
    }
    if (drained) {
      tracker_->cv.notify_all();
    }
  }

  TaskTracker* tracker() const { return tracker_.get(); }

 private:
  explicit TaskToken(std::shared_ptr<TaskTracker> tracker)
      : tracker_(std::move(tracker)) {}

  std::shared_ptr<TaskTracker> tracker_;
};

template <typename T, typename WorkFn>
class UserSecureManager::ManagedSecureTask : public callback::Callback {
 public:
  ManagedSecureTask(size_t op_index, UserSecureInternal* user_secure,
                    const std::string& app_name, const std::string& user_data,
                    ReferenceCountedFutureImpl* future_api,
                    const SafeFutureHandle<T>& future_handle, WorkFn work_fn)
      : op_index_(op_index),
        gen_(0),
        user_secure_(user_secure),
        data_handle_(app_name, user_data, future_api, future_handle),
        work_fn_(std::move(work_fn)) {}

  // Called under TaskTracker::mutex right before scheduler_->Schedule().
  void AttachTokenLocked(TaskToken token, uint64_t gen) {
    token_ = std::move(token);
    gen_ = gen;
  }

  void Run() override {
    TaskTracker* tracker = token_.tracker();
    FIREBASE_ASSERT(tracker != nullptr);
    {
      std::lock_guard<std::mutex> lock(tracker->mutex);
      if (tracker->shutting_down || gen_ != tracker->latest_op_gen[op_index_]) {
        return;
      }
    }
    FIREBASE_ASSERT(user_secure_ != nullptr);
    work_fn_(*user_secure_, data_handle_);
  }

 private:
  // Declaration order is load-bearing: C++ destroys members in reverse
  // declaration order, so `work_fn_` and `data_handle_` (owning
  // `SafeFutureHandle<T>`) are ALWAYS destroyed BEFORE `token_`.
  // `~TaskToken()` only decrements `live_tasks` and wakes
  // `~UserSecureManager()` after `~SafeFutureHandle<T>()` has returned.
  TaskToken token_;
  size_t op_index_;
  uint64_t gen_;
  UserSecureInternal* user_secure_;
  UserSecureDataHandle<T> data_handle_;
  WorkFn work_fn_;
};

UserSecureManager::UserSecureManager(const char* domain, const char* app_id)
    : user_secure_(std::make_unique<USER_SECURE_TYPE>(domain, app_id)),
      future_api_(kUserSecureFnCount),
      task_tracker_(std::make_shared<TaskTracker>()),
      scheduler_(AcquireSharedScheduler()) {}

UserSecureManager::UserSecureManager(
    std::unique_ptr<UserSecureInternal> user_secure_internal)
    : user_secure_(std::move(user_secure_internal)),
      future_api_(kUserSecureFnCount),
      task_tracker_(std::make_shared<TaskTracker>()),
      scheduler_(AcquireSharedScheduler()) {}

UserSecureManager::~UserSecureManager() {
  FIREBASE_ASSERT_MESSAGE(
      !scheduler_->IsWorkerThread(),
      "UserSecureManager cannot be destroyed on its own scheduler worker "
      "thread");

  {
    std::unique_lock<std::mutex> lock(task_tracker_->mutex);
    task_tracker_->shutting_down = true;
    std::function<void()> shutdown_hook =
        std::move(task_tracker_->on_shutdown_for_testing);
    if (shutdown_hook) {
      lock.unlock();
      shutdown_hook();
      lock.lock();
    }
    task_tracker_->cv.wait(lock,
                           [this]() { return task_tracker_->live_tasks == 0; });
  }

  // Release the shared scheduler outside all locks; if this was the last
  // UserSecureManager, ~Scheduler() joins the now-idle worker thread here.
  scheduler_.reset();
}

void UserSecureManager::SetShutdownHookForTesting(std::function<void()> hook) {
  std::lock_guard<std::mutex> lock(task_tracker_->mutex);
  task_tracker_->on_shutdown_for_testing = std::move(hook);
}

template <typename T, typename WorkFn>
Future<T> UserSecureManager::ScheduleOperation(
    SecureOperationType operation_type, UserSecureFn fn_idx,
    const std::string& app_name, const std::string& user_data, WorkFn work_fn) {
  {
    std::lock_guard<std::mutex> lock(task_tracker_->mutex);
    if (task_tracker_->shutting_down) {
      return Future<T>();
    }
  }

  const SafeFutureHandle<T> future_handle = future_api_.SafeAlloc<T>(fn_idx);
  Future<T> result = MakeFuture(&future_api_, future_handle);

  const size_t op_index = static_cast<size_t>(operation_type);
  FIREBASE_ASSERT(op_index < kSecureOperationTypeCount);
  auto task = std::make_unique<ManagedSecureTask<T, WorkFn>>(
      op_index, user_secure_.get(), app_name, user_data, &future_api_,
      future_handle, std::move(work_fn));

  {
    std::lock_guard<std::mutex> lock(task_tracker_->mutex);
    if (task_tracker_->shutting_down) {
      // Returning here destroys `lock` (unlocking TaskTracker::mutex) BEFORE
      // destroying `task` (~SafeFutureHandle), `result`, and `future_handle`.
      return Future<T>();
    }
    const uint64_t gen = ++task_tracker_->latest_op_gen[op_index];
    task->AttachTokenLocked(TaskToken::AcquireLocked(task_tracker_), gen);
    scheduler_->Schedule(task.release());
  }
  return result;
}

Future<std::string> UserSecureManager::LoadUserData(
    const std::string& app_name) {
  return ScheduleOperation<std::string>(
      kLoadUserData, kUserSecureFnLoad, app_name, "",
      [](UserSecureInternal& internal,
         UserSecureDataHandle<std::string>& handle) {
        std::string result = internal.LoadUserData(handle.app_name);
        std::string empty_str("");
        if (result.empty()) {
          std::string message(
              "Failed to read user data for app (" + handle.app_name +
              ").  This could happen if the current user doesn't have access "
              "to the keystore, the keystore has been corrupted or the app "
              "intentionally deleted the stored data.");
          handle.future_api->CompleteWithResult(handle.future_handle, kNoEntry,
                                                message.c_str(), empty_str);
        } else {
          handle.future_api->CompleteWithResult(handle.future_handle, kSuccess,
                                                "", result);
        }
      });
}

Future<void> UserSecureManager::SaveUserData(const std::string& app_name,
                                             const std::string& user_data) {
  return ScheduleOperation<void>(
      kSaveUserData, kUserSecureFnSave, app_name, user_data,
      [](UserSecureInternal& internal, UserSecureDataHandle<void>& handle) {
        internal.SaveUserData(handle.app_name, handle.user_data);
        handle.future_api->Complete(handle.future_handle, kSuccess);
      });
}

Future<void> UserSecureManager::DeleteUserData(const std::string& app_name) {
  return ScheduleOperation<void>(
      kDeleteUserData, kUserSecureFnDelete, app_name, "",
      [](UserSecureInternal& internal, UserSecureDataHandle<void>& handle) {
        internal.DeleteUserData(handle.app_name);
        handle.future_api->Complete(handle.future_handle, kSuccess);
      });
}

Future<void> UserSecureManager::DeleteAllData() {
  return ScheduleOperation<void>(
      kDeleteAllData, kUserSecureFnDeleteAll, "", "",
      [](UserSecureInternal& internal, UserSecureDataHandle<void>& handle) {
        internal.DeleteAllData();
        handle.future_api->Complete(handle.future_handle, kSuccess);
      });
}

static bool IsHexDigit(char c) {
  if (c >= '0' && c <= '9') return true;
  if (c >= 'A' && c <= 'F') return true;
  return false;
}

static uint8_t HexToValue(char digit) {
  if (digit >= '0' && digit <= '9') {
    return static_cast<uint8_t>(digit - '0');
  }
  if (digit >= 'A' && digit <= 'F') {
    return 10 + static_cast<uint8_t>(digit - 'A');
  }
  FIREBASE_ASSERT("Not a hex digit" == nullptr);
  return 0;
}

// A single character at the start of the encoding specifies how it's encoded,
// in case we change to different formats in the future.
static const char kHeaderHexEncoded = '$';
static const char kHeaderBase64Encoded = '#';

bool UserSecureManager::AsciiToBinary(const std::string& encoded,
                                      std::string* decoded) {
  FIREBASE_ASSERT(decoded != nullptr);
  if (encoded.length() == 0) {
    // Should be at least one byte of header.
    *decoded = std::string();
    return false;
  }
  if (encoded[0] == kHeaderHexEncoded) {
    // Decode hex bytes.
    if (encoded.length() % 2 != 1) {
      *decoded = std::string();
      return false;
    }
    decoded->resize((encoded.length() - 1) / 2);
    for (int e = 1, d = 0; e < encoded.length(); ++d, e += 2) {
      char hi = toupper(encoded[e + 0]);
      char lo = toupper(encoded[e + 1]);
      if (!IsHexDigit(hi) || !IsHexDigit(lo)) {
        *decoded = std::string();
        return false;
      }
      (*decoded)[d] = (HexToValue(hi) << 4) | HexToValue(lo);
    }
    return true;
  } else if (encoded[0] == kHeaderBase64Encoded) {
    return internal::Base64Decode(encoded.substr(1), decoded);
  } else {
    // Unknown header byte, can't decode.
    *decoded = std::string();
    return false;
  }
}

void UserSecureManager::BinaryToAscii(const std::string& original,
                                      std::string* encoded) {
  FIREBASE_ASSERT(encoded != nullptr);

  // Use base64 encoding.
  std::string base64;
  if (internal::Base64Encode(original, &base64)) {
    *encoded = std::string() + kHeaderBase64Encoded + base64;
  } else {
    *encoded = std::string();
  }
}

}  // namespace secure
}  // namespace app
}  // namespace firebase

#endif  // FIREBASE_PLATFORM_DESKTOP
