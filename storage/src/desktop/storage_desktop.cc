// Copyright 2017 Google LLC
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

#include "storage/src/desktop/storage_desktop.h"

#include <assert.h>

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "app/rest/transport_curl.h"
#include "app/rest/util.h"
#include "app/src/app_common.h"
#include "app/src/function_registry.h"
#include "app/src/include/firebase/app.h"
#include "app/src/log.h"
#include "storage/src/desktop/storage_reference_desktop.h"

namespace firebase {
namespace storage {
namespace internal {

StorageInternal::StorageInternal(App* app, const char* url)
    : app_(app),
      lifetime_gate_(std::make_shared<LifetimeGate<StorageInternal>>(this)) {
  if (url != nullptr) {
    url_ = url;
    root_ = StoragePath(url_);
  } else if (app_ != nullptr) {
    const char* bucket = app_->options().storage_bucket();
    root_ = StoragePath(bucket != nullptr && bucket[0] != '\0'
                            ? std::string(kGsScheme) + bucket
                            : "");
  }

  max_download_retry_time_ = 600.0;
  max_operation_retry_time_ = 120.0;
  max_upload_retry_time_ = 600.0;

  firebase::rest::util::Initialize();
  firebase::rest::InitTransportCurl();

  if (app_ != nullptr) {
    // Spin up the token auto-update thread in Auth.
    app_->function_registry()->CallFunction(
        ::firebase::internal::FnAuthStartTokenListener, app_, nullptr, nullptr);
  }

  std::string sdk;
  std::string version;
  app_common::GetOuterMostSdkAndVersion(&sdk, &version);
  assert(!sdk.empty() && !version.empty());
  user_agent_ =
      sdk.substr(sizeof(FIREBASE_USER_AGENT_PREFIX) - 1) + "/" + version;
}

StorageInternal::~StorageInternal() {
  // Defensive shutdown so direct unit-test construction of StorageInternal
  // drains all operations before CleanupTransportCurl() and ~FutureManager().
  Shutdown();
  cleanup().CleanupAll();
  firebase::rest::CleanupTransportCurl();
  firebase::rest::util::Terminate();
  if (app_ != nullptr) {
    // Stop the token auto-update thread in Auth.
    app_->function_registry()->CallFunction(
        ::firebase::internal::FnAuthStopTokenListener, app_, nullptr, nullptr);
    app_ = nullptr;
  }
}

void StorageInternal::Shutdown() {
  owner_storage_.store(nullptr, std::memory_order_release);
  if (!lifetime_gate_->BeginShutdown()) {
    return;
  }
  executor_.Shutdown();
  callback_dispatcher_.Shutdown();
  lifetime_gate_->WaitForOtherThreadsAndClear();
}

StorageReferenceInternal* StorageInternal::GetReference() {
  {
    std::lock_guard<std::mutex> lock(config_mutex_);
    configured_ = true;
  }
  return new StorageReferenceInternal(root_, this);
}

StorageReferenceInternal* StorageInternal::GetReference(const char* path) {
  {
    std::lock_guard<std::mutex> lock(config_mutex_);
    configured_ = true;
  }
  return new StorageReferenceInternal(
      root_.GetChild(path != nullptr ? path : ""), this);
}

StorageReferenceInternal* StorageInternal::GetReferenceFromUrl(
    const char* url) {
  {
    std::lock_guard<std::mutex> lock(config_mutex_);
    configured_ = true;
  }
  return new StorageReferenceInternal(
      url != nullptr ? std::string(url) : std::string(), this);
}

double StorageInternal::max_download_retry_time() const {
  std::lock_guard<std::mutex> lock(config_mutex_);
  return max_download_retry_time_;
}

void StorageInternal::set_max_download_retry_time(
    double max_download_retry_time) {
  std::lock_guard<std::mutex> lock(config_mutex_);
  max_download_retry_time_ = max_download_retry_time;
}

double StorageInternal::max_upload_retry_time() const {
  std::lock_guard<std::mutex> lock(config_mutex_);
  return max_upload_retry_time_;
}

void StorageInternal::set_max_upload_retry_time(double max_upload_retry_time) {
  std::lock_guard<std::mutex> lock(config_mutex_);
  max_upload_retry_time_ = max_upload_retry_time;
}

double StorageInternal::max_operation_retry_time() const {
  std::lock_guard<std::mutex> lock(config_mutex_);
  return max_operation_retry_time_;
}

void StorageInternal::set_max_operation_retry_time(
    double max_operation_retry_time) {
  std::lock_guard<std::mutex> lock(config_mutex_);
  max_operation_retry_time_ = max_operation_retry_time;
}

std::string StorageInternal::GetAuthToken() {
  std::string result;
  if (app_ != nullptr) {
    app_->function_registry()->CallFunction(
        ::firebase::internal::FnAuthGetCurrentToken, app_, nullptr, &result);
  }
  return result;
}

void StorageInternal::UseEmulator(const char* host, int port) {
  if (host == nullptr || host[0] == '\0') {
    LogError("Emulator host cannot be null or empty.");
    return;
  }

  if (port <= 0) {
    LogError("Emulator port must be a positive number.");
    return;
  }

  std::lock_guard<std::mutex> lock(config_mutex_);
  if (configured_) {
    LogError(
        "Cannot connect to emulator after Storage SDK initialization. "
        "Call use_emulator(host, port) before creating a Storage "
        "reference or trying to load data.");
    return;
  }

  scheme_ = "http";
  port_ = port;
  host_ = host;
}

std::string StorageInternal::get_host() const {
  std::lock_guard<std::mutex> lock(config_mutex_);
  return host_;
}

int StorageInternal::get_port() const {
  std::lock_guard<std::mutex> lock(config_mutex_);
  return port_;
}

std::string StorageInternal::get_scheme() const {
  std::lock_guard<std::mutex> lock(config_mutex_);
  return scheme_;
}

EndpointConfig StorageInternal::GetEndpointConfig() const {
  EndpointConfig config;
  {
    std::lock_guard<std::mutex> lock(config_mutex_);
    config.scheme = scheme_;
    config.host = host_;
    config.port = port_;
  }
  config.user_agent = user_agent_;
  return config;
}

void StorageInternal::SetTransportFactoryForTesting(TransportFactory factory) {
  std::lock_guard<std::mutex> lock(config_mutex_);
  transport_factory_ = std::move(factory);
}

TransportFactory StorageInternal::GetTransportFactory() const {
  std::lock_guard<std::mutex> lock(config_mutex_);
  return transport_factory_;
}

void StorageInternal::SetRetryBackoffForTesting(
    std::chrono::milliseconds initial_backoff,
    std::chrono::milliseconds max_backoff) {
  std::lock_guard<std::mutex> lock(config_mutex_);
  initial_backoff_ = initial_backoff;
  max_backoff_ = max_backoff;
}

std::pair<std::chrono::milliseconds, std::chrono::milliseconds>
StorageInternal::GetRetryBackoff() const {
  std::lock_guard<std::mutex> lock(config_mutex_);
  return {initial_backoff_, max_backoff_};
}

void StorageInternal::SetAppCheckTimeoutForTesting(
    std::chrono::milliseconds timeout) {
  std::lock_guard<std::mutex> lock(config_mutex_);
  app_check_timeout_ = timeout;
}

std::chrono::milliseconds StorageInternal::GetAppCheckTimeout() const {
  std::lock_guard<std::mutex> lock(config_mutex_);
  return app_check_timeout_;
}

}  // namespace internal
}  // namespace storage
}  // namespace firebase
