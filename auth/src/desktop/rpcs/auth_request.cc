// Copyright 2018 Google LLC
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

#include "auth/src/desktop/rpcs/auth_request.h"

#include <assert.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>

#include "app/src/app_common.h"
#include "app/src/function_registry.h"
#include "app/src/heartbeat/heartbeat_controller_desktop.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/future.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/semaphore.h"
#include "auth/src/desktop/auth_desktop.h"
#include "auth/src/include/firebase/auth.h"
#include "firebase/log.h"

namespace {
constexpr int kAppCheckTokenTimeoutMs = 10000;
constexpr int64_t kAuthConnectTimeoutMs = 10000;
constexpr int64_t kAuthTimeoutMs = 30000;
constexpr int64_t kAuthLowSpeedLimitBytesPerSec = 1;
constexpr int64_t kAuthLowSpeedTimeSeconds = 15;
}  // namespace

namespace firebase {
namespace auth {

// Key name for header when sending language code data.
const char* kHeaderFirebaseLocale = "X-Firebase-Locale";

AuthRequest::AuthRequest(::firebase::App& app, const char* schema,
                         bool deliver_heartbeat, AuthData* auth_data)
    : RequestJson(schema), app(app), auth_data_(auth_data) {
  options_.connect_timeout_ms = kAuthConnectTimeoutMs;
  options_.timeout_ms = kAuthTimeoutMs;
  options_.low_speed_limit_bytes_per_sec = kAuthLowSpeedLimitBytesPerSec;
  options_.low_speed_time_seconds = kAuthLowSpeedTimeSeconds;

  AuthImpl* auth_impl = (auth_data_ && auth_data_->auth_impl)
                            ? static_cast<AuthImpl*>(auth_data_->auth_impl)
                            : nullptr;
  if (auth_impl && auth_impl->IsShuttingDown()) {
    return;
  }
  if (deliver_heartbeat) {
    std::shared_ptr<heartbeat::HeartbeatController> heartbeat_controller =
        app.GetHeartbeatController();
    if (heartbeat_controller) {
      std::string payload = heartbeat_controller->GetAndResetStoredHeartbeats();
      std::string gmp_app_id = app.options().app_id();
      if (!payload.empty()) {
        add_header(app_common::kApiClientHeader, payload.c_str());
        add_header(app_common::kXFirebaseGmpIdHeader, gmp_app_id.c_str());
      }
    }
  }

  // Add AppCheck attestation token if available.
  // This is required when AppCheck enforcement is enabled on the project.
  ::firebase::internal::FunctionRegistry* registry = app.function_registry();
  if (registry) {
    Future<std::string> app_check_future;
    bool succeeded =
        registry->CallFunction(::firebase::internal::FnAppCheckGetTokenAsync,
                               &app, nullptr, &app_check_future);
    if (succeeded && app_check_future.status() != kFutureStatusInvalid) {
      if (auth_impl != nullptr) {
        auto wakeup_sem = std::make_shared<Semaphore>(0);
        bool registered = false;
        {
          MutexLock lock(auth_impl->active_request_mutex_);
          if (!auth_impl->IsShuttingDown()) {
            auth_impl->active_app_check_wakeups_.push_back(wakeup_sem);
            registered = true;
          }
        }
        if (registered) {
          auto callback_handle = app_check_future.AddOnCompletion(
              [wakeup_sem](const Future<std::string>&) { wakeup_sem->Post(); });
          wakeup_sem->TimedWait(kAppCheckTokenTimeoutMs);
          app_check_future.RemoveOnCompletion(callback_handle);
          {
            MutexLock lock(auth_impl->active_request_mutex_);
            auto& wakeups = auth_impl->active_app_check_wakeups_;
            wakeups.erase(
                std::remove(wakeups.begin(), wakeups.end(), wakeup_sem),
                wakeups.end());
          }
        }
      } else {
        app_check_future.Await(kAppCheckTokenTimeoutMs);
      }
      if ((!auth_impl || !auth_impl->IsShuttingDown()) &&
          app_check_future.status() == kFutureStatusComplete &&
          app_check_future.error() == 0 &&
          app_check_future.result() != nullptr &&
          !app_check_future.result()->empty()) {
        add_header("X-Firebase-AppCheck", app_check_future.result()->c_str());
      }
    }
  }
}

std::string AuthRequest::GetUrl(const char* server_url) {
  if (server_url == nullptr) {
    return "";
  }
  std::string assigned_emulator_url;
  if (auth_data_ != nullptr && auth_data_->auth_impl != nullptr) {
    assigned_emulator_url = GetEmulatorUrl(*auth_data_);
  } else {
    Auth* auth_ptr = Auth::FindAuth(&app);
    if (auth_ptr != nullptr && auth_ptr->auth_data_ != nullptr) {
      assigned_emulator_url = GetEmulatorUrl(*auth_ptr->auth_data_);
    }
  }

  if (assigned_emulator_url.empty()) {
    std::string url(kHttps);
    url += server_url;
    return url;
  } else {
    std::string url(kHttp);
    url += assigned_emulator_url;
    url += "/";
    url += server_url;
    return url;
  }
}

}  // namespace auth
}  // namespace firebase
