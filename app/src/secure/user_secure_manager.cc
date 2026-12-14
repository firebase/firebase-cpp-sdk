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

using callback::NewCallback;

Mutex* UserSecureManager::s_scheduler_mutex_ = new Mutex();
scheduler::Scheduler* UserSecureManager::s_scheduler_;
int32_t UserSecureManager::s_scheduler_ref_count_;

UserSecureManager::UserSecureManager(const char* domain, const char* app_id)
    : future_api_(kUserSecureFnCount), safe_this_(this) {
  user_secure_ = std::make_unique<USER_SECURE_TYPE>(domain, app_id);
  CreateScheduler();
}

UserSecureManager::UserSecureManager(
    std::unique_ptr<UserSecureInternal> user_secure_internal)
    : user_secure_(std::move(user_secure_internal)),
      future_api_(kUserSecureFnCount),
      safe_this_(this) {
  CreateScheduler();
}

UserSecureManager::~UserSecureManager() {
  CancelScheduledTasks();
  // Clear safe reference so all active callbacks finish and release any local
  // SafeFutureHandle before future_api_ is destroyed.
  safe_this_.ClearReference();
  {
    MutexLock lock(operation_handles_mutex_);
    pending_string_handles_.clear();
    pending_void_handles_.clear();
  }
  DestroyScheduler();
}

Future<std::string> UserSecureManager::LoadUserData(
    const std::string& app_name) {
  const auto future_handle =
      future_api_.SafeAlloc<std::string>(kUserSecureFnLoad);

  uint64_t op_id = 0;
  ScheduledOperation previous_op;
  {
    MutexLock lock(operation_handles_mutex_);
    op_id = ++next_op_id_;
    pending_string_handles_.emplace(op_id, future_handle);
    auto it = operation_handles_.find(kLoadUserData);
    if (it != operation_handles_.end()) {
      previous_op = it->second;
      operation_handles_.erase(it);
    }
    auto callback = NewCallback(
        [](ThisRef ref, uint64_t id, std::string name) {
          ThisRefLock ref_lock(&ref);
          UserSecureManager* self = ref_lock.GetReference();
          if (self == nullptr) {
            return;
          }
          SafeFutureHandle<std::string> handle;
          bool has_handle = false;
          {
            MutexLock handle_lock(self->operation_handles_mutex_);
            auto handle_it = self->pending_string_handles_.find(id);
            if (handle_it != self->pending_string_handles_.end()) {
              handle = handle_it->second;
              self->pending_string_handles_.erase(handle_it);
              has_handle = true;
            }
          }
          if (!has_handle) {
            return;
          }
          FIREBASE_ASSERT(self->user_secure_);
          std::string result = self->user_secure_->LoadUserData(name);
          std::string empty_str("");
          if (result.empty()) {
            std::string message(
                "Failed to read user data for app (" + name +
                ").  This could happen if the current user doesn't have access "
                "to the keystore, the keystore has been corrupted or the app "
                "intentionally deleted the stored data.");
            self->future_api_.CompleteWithResult(handle, kNoEntry,
                                                 message.c_str(), empty_str);
          } else {
            self->future_api_.CompleteWithResult(handle, kSuccess, "", result);
          }
        },
        safe_this_, op_id, app_name);
    operation_handles_[kLoadUserData] =
        ScheduledOperation{s_scheduler_->Schedule(callback), op_id};
  }
  FinishCancelOperation(previous_op);
  return MakeFuture(&future_api_, future_handle);
}

Future<void> UserSecureManager::SaveUserData(const std::string& app_name,
                                             const std::string& user_data) {
  const auto future_handle = future_api_.SafeAlloc<void>(kUserSecureFnSave);

  uint64_t op_id = 0;
  ScheduledOperation previous_op;
  {
    MutexLock lock(operation_handles_mutex_);
    op_id = ++next_op_id_;
    pending_void_handles_.emplace(op_id, future_handle);
    auto it = operation_handles_.find(kSaveUserData);
    if (it != operation_handles_.end()) {
      previous_op = it->second;
      operation_handles_.erase(it);
    }
    auto callback = NewCallback(
        [](ThisRef ref, uint64_t id, std::string name, std::string data) {
          ThisRefLock ref_lock(&ref);
          UserSecureManager* self = ref_lock.GetReference();
          if (self == nullptr) {
            return;
          }
          SafeFutureHandle<void> handle;
          bool has_handle = false;
          {
            MutexLock handle_lock(self->operation_handles_mutex_);
            auto handle_it = self->pending_void_handles_.find(id);
            if (handle_it != self->pending_void_handles_.end()) {
              handle = handle_it->second;
              self->pending_void_handles_.erase(handle_it);
              has_handle = true;
            }
          }
          if (!has_handle) {
            return;
          }
          FIREBASE_ASSERT(self->user_secure_);
          self->user_secure_->SaveUserData(name, data);
          self->future_api_.Complete(handle, kSuccess);
        },
        safe_this_, op_id, app_name, user_data);
    operation_handles_[kSaveUserData] =
        ScheduledOperation{s_scheduler_->Schedule(callback), op_id};
  }
  FinishCancelOperation(previous_op);
  return MakeFuture(&future_api_, future_handle);
}

Future<void> UserSecureManager::DeleteUserData(const std::string& app_name) {
  const auto future_handle = future_api_.SafeAlloc<void>(kUserSecureFnDelete);

  uint64_t op_id = 0;
  ScheduledOperation previous_op;
  {
    MutexLock lock(operation_handles_mutex_);
    op_id = ++next_op_id_;
    pending_void_handles_.emplace(op_id, future_handle);
    auto it = operation_handles_.find(kDeleteUserData);
    if (it != operation_handles_.end()) {
      previous_op = it->second;
      operation_handles_.erase(it);
    }
    auto callback = NewCallback(
        [](ThisRef ref, uint64_t id, std::string name) {
          ThisRefLock ref_lock(&ref);
          UserSecureManager* self = ref_lock.GetReference();
          if (self == nullptr) {
            return;
          }
          SafeFutureHandle<void> handle;
          bool has_handle = false;
          {
            MutexLock handle_lock(self->operation_handles_mutex_);
            auto handle_it = self->pending_void_handles_.find(id);
            if (handle_it != self->pending_void_handles_.end()) {
              handle = handle_it->second;
              self->pending_void_handles_.erase(handle_it);
              has_handle = true;
            }
          }
          if (!has_handle) {
            return;
          }
          FIREBASE_ASSERT(self->user_secure_);
          self->user_secure_->DeleteUserData(name);
          self->future_api_.Complete(handle, kSuccess);
        },
        safe_this_, op_id, app_name);
    operation_handles_[kDeleteUserData] =
        ScheduledOperation{s_scheduler_->Schedule(callback), op_id};
  }
  FinishCancelOperation(previous_op);
  return MakeFuture(&future_api_, future_handle);
}

Future<void> UserSecureManager::DeleteAllData() {
  auto future_handle = future_api_.SafeAlloc<void>(kUserSecureFnDeleteAll);

  uint64_t op_id = 0;
  ScheduledOperation previous_op;
  {
    MutexLock lock(operation_handles_mutex_);
    op_id = ++next_op_id_;
    pending_void_handles_.emplace(op_id, future_handle);
    auto it = operation_handles_.find(kDeleteAllData);
    if (it != operation_handles_.end()) {
      previous_op = it->second;
      operation_handles_.erase(it);
    }
    auto callback = NewCallback(
        [](ThisRef ref, uint64_t id) {
          ThisRefLock ref_lock(&ref);
          UserSecureManager* self = ref_lock.GetReference();
          if (self == nullptr) {
            return;
          }
          SafeFutureHandle<void> handle;
          bool has_handle = false;
          {
            MutexLock handle_lock(self->operation_handles_mutex_);
            auto handle_it = self->pending_void_handles_.find(id);
            if (handle_it != self->pending_void_handles_.end()) {
              handle = handle_it->second;
              self->pending_void_handles_.erase(handle_it);
              has_handle = true;
            }
          }
          if (!has_handle) {
            return;
          }
          FIREBASE_ASSERT(self->user_secure_);
          self->user_secure_->DeleteAllData();
          self->future_api_.Complete(handle, kSuccess);
        },
        safe_this_, op_id);
    operation_handles_[kDeleteAllData] =
        ScheduledOperation{s_scheduler_->Schedule(callback), op_id};
  }
  FinishCancelOperation(previous_op);
  return MakeFuture(&future_api_, future_handle);
}

void UserSecureManager::CreateScheduler() {
  MutexLock lock(*s_scheduler_mutex_);
  if (s_scheduler_ == nullptr) {
    s_scheduler_ = new scheduler::Scheduler();
    // reset count
    s_scheduler_ref_count_ = 0;
  }
  s_scheduler_ref_count_++;
}

void UserSecureManager::DestroyScheduler() {
  MutexLock lock(*s_scheduler_mutex_);
  if (s_scheduler_ == nullptr) {
    // reset count
    s_scheduler_ref_count_ = 0;
    return;
  }
  s_scheduler_ref_count_--;
  if (s_scheduler_ref_count_ <= 0) {
    delete s_scheduler_;
    s_scheduler_ = nullptr;
    // reset count
    s_scheduler_ref_count_ = 0;
  }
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

void UserSecureManager::CancelScheduledTasks() {
  std::map<SecureOperationType, ScheduledOperation> to_cancel;
  {
    MutexLock lock(operation_handles_mutex_);
    to_cancel.swap(operation_handles_);
  }
  for (auto& entry : to_cancel) {
    entry.second.request_handle.Cancel();
  }
}

void UserSecureManager::FinishCancelOperation(const ScheduledOperation& op) {
  if (!op.request_handle.IsValid()) {
    return;
  }
  scheduler::RequestHandle handle = op.request_handle;
  if (handle.Cancel()) {
    MutexLock lock(operation_handles_mutex_);
    pending_string_handles_.erase(op.op_id);
    pending_void_handles_.erase(op.op_id);
  }
}

}  // namespace secure
}  // namespace app
}  // namespace firebase

#endif  // FIREBASE_PLATFORM_DESKTOP
