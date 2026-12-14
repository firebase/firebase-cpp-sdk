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

#ifndef FIREBASE_FUNCTIONS_SRC_DESKTOP_FUNCTIONS_DESKTOP_H_
#define FIREBASE_FUNCTIONS_SRC_DESKTOP_FUNCTIONS_DESKTOP_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "app/src/cleanup_notifier.h"
#include "app/src/reference_counted_future_impl.h"
#include "functions/src/desktop/callable_reference_desktop.h"
#include "functions/src/include/firebase/functions/callable_reference.h"

namespace firebase {
namespace functions {
namespace internal {

class FunctionsInternal {
 public:
  FunctionsInternal(App* app, const char* region);

  ~FunctionsInternal();

  // Get the firebase::App that this Functions was created with.
  App* app() const { return app_; }

  // Get the region that this Functions was created with.
  const char* region() const { return region_.c_str(); }

  // Get a FunctionsReference for the specified path.
  HttpsCallableReferenceInternal* GetHttpsCallable(const char* name) const;

  HttpsCallableReferenceInternal* GetHttpsCallable(
      const char* name, const HttpsCallableOptions& options) const;

  // Get a FunctionsReference for the specified URL.
  HttpsCallableReferenceInternal* GetHttpsCallableFromURL(
      const char* url) const;

  HttpsCallableReferenceInternal* GetHttpsCallableFromURL(
      const char* url, const HttpsCallableOptions& options) const;

  void UseFunctionsEmulator(const char* origin);

  // Returns the URL for the endpoint with the given name.
  std::string GetUrl(const std::string& name) const;

  // Whether this object was successfully initialized by the constructor.
  bool initialized() const { return true; }

  // When this is deleted, it will clean up all FunctionsReferences and other
  // objects.
  CleanupNotifier& cleanup() { return cleanup_; }

  const std::shared_ptr<ReferenceCountedFutureImpl>& future_impl() const {
    return future_impl_;
  }

  const std::shared_ptr<CallableOperationCoordinator>& coordinator() const {
    return coordinator_;
  }

  // Test-only override forwarded to rest::RequestOptions::timeout_ms when > 0.
  void SetRequestTimeoutMsForTesting(int64_t timeout_ms) {
    request_timeout_ms_for_testing_.store(timeout_ms,
                                          std::memory_order_relaxed);
  }

  int64_t request_timeout_ms_for_testing() const {
    return request_timeout_ms_for_testing_.load(std::memory_order_relaxed);
  }

 private:
  // The firebase::App that this Functions was created with.
  App* app_;
  std::string region_;

  mutable std::mutex emulator_mutex_;
  // If non-empty, the origin to use for constructing emulator functions URLs.
  std::string emulator_origin_;

  std::atomic<int64_t> request_timeout_ms_for_testing_{0};

  CleanupNotifier cleanup_;
  std::shared_ptr<ReferenceCountedFutureImpl> future_impl_;
  std::shared_ptr<CallableOperationCoordinator> coordinator_;
};

}  // namespace internal
}  // namespace functions
}  // namespace firebase

#endif  // FIREBASE_FUNCTIONS_SRC_DESKTOP_FUNCTIONS_DESKTOP_H_
