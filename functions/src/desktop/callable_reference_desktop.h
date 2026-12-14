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

#ifndef FIREBASE_FUNCTIONS_SRC_DESKTOP_CALLABLE_REFERENCE_DESKTOP_H_
#define FIREBASE_FUNCTIONS_SRC_DESKTOP_CALLABLE_REFERENCE_DESKTOP_H_

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "app/rest/controller_interface.h"
#include "app/rest/request.h"
#include "app/rest/response.h"
#include "app/rest/transport_curl.h"
#include "app/src/include/firebase/future.h"
#include "app/src/reference_counted_future_impl.h"
#include "flatbuffers/stl_emulation.h"
#include "functions/src/include/firebase/functions.h"
#include "functions/src/include/firebase/functions/callable_reference.h"
#include "functions/src/include/firebase/functions/callable_result.h"
#include "functions/src/include/firebase/functions/common.h"

namespace firebase {
namespace functions {
namespace internal {

class FunctionsInternal;
class CallableOperation;

// Tracks all in-flight CallableOperations owned by a FunctionsInternal
// instance and coordinates cancellation and completion draining on teardown.
class CallableOperationCoordinator {
 public:
  CallableOperationCoordinator() = default;
  ~CallableOperationCoordinator() = default;

  CallableOperationCoordinator(const CallableOperationCoordinator&) = delete;
  CallableOperationCoordinator& operator=(const CallableOperationCoordinator&) =
      delete;

  bool TryRegister(const std::shared_ptr<CallableOperation>& op);
  void EnterCompletionCallback(const std::shared_ptr<CallableOperation>& op,
                               std::thread::id tid);
  void Unregister(const std::shared_ptr<CallableOperation>& op,
                  std::thread::id tid);
  void ShutdownAndDrain();
  bool IsShuttingDown() const;

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  bool shutting_down_ = false;
  std::unordered_set<std::shared_ptr<CallableOperation>> active_ops_;
  std::unordered_map<const CallableOperation*, std::thread::id>
      completion_threads_;
};

enum class CallableOpState {
  kCreated,
  kAwaitingAppCheck,
  kInFlight,
  kCompleting,
  kDone,
};

// Self-owning per-Call() RPC state decoupled from HttpsCallableReference.
class CallableOperation
    : public std::enable_shared_from_this<CallableOperation> {
 public:
  CallableOperation(std::shared_ptr<CallableOperationCoordinator> coordinator,
                    std::shared_ptr<ReferenceCountedFutureImpl> future_impl,
                    SafeFutureHandle<HttpsCallableResult> future_handle,
                    std::string url, std::string auth_token,
                    std::string json_body, int64_t timeout_ms);
  ~CallableOperation();

  CallableOperation(const CallableOperation&) = delete;
  CallableOperation& operator=(const CallableOperation&) = delete;

  bool MarkAwaitingAppCheck();
  void LaunchHttp(const std::string* app_check_token);
  void OnAppCheckAbandoned();
  // Returns true if this operation was canceled before launching HTTP and
  // needs CompleteCanceledBeforeHttp() to be scheduled.
  bool CancelForShutdown();
  void CompleteCanceledBeforeHttp();

 private:
  class CallableResponse : public rest::Response {
   public:
    explicit CallableResponse(CallableOperation* owner) : owner_(owner) {}
    void MarkCompleted() override;
    void MarkFailed() override;

   private:
    CallableOperation* owner_;
  };

  void OnHttpFinished(bool failed);
  void ParseResponse(bool failed, Error* error_out,
                     std::string* error_description_out,
                     Variant* data_out) const;

  std::shared_ptr<CallableOperationCoordinator> coordinator_;
  std::shared_ptr<ReferenceCountedFutureImpl>
      future_impl_;  // Declared before future_handle_.
  SafeFutureHandle<HttpsCallableResult> future_handle_;

  std::mutex state_mutex_;
  CallableOpState state_ = CallableOpState::kCreated;
  bool canceled_ = false;
  int64_t timeout_ms_ = 0;

  // Reverse destruction order: controller_ -> transport_ -> response_ ->
  // request_.
  rest::Request request_;
  CallableResponse response_;
  std::unique_ptr<rest::TransportCurl> transport_;
  flatbuffers::unique_ptr<rest::Controller> controller_;
  std::shared_ptr<CallableOperation> in_flight_self_;
};

class HttpsCallableReferenceInternal {
 public:
  HttpsCallableReferenceInternal(FunctionsInternal* functions, const char* url,
                                 const HttpsCallableOptions& options);
  ~HttpsCallableReferenceInternal() = default;

  HttpsCallableReferenceInternal(const HttpsCallableReferenceInternal&) =
      default;
  HttpsCallableReferenceInternal& operator=(
      const HttpsCallableReferenceInternal&) = default;
  HttpsCallableReferenceInternal(HttpsCallableReferenceInternal&&) noexcept =
      default;
  HttpsCallableReferenceInternal& operator=(
      HttpsCallableReferenceInternal&&) noexcept = default;

  // Gets the Functions instance to which this reference refers.
  Functions* functions() const;

  // Asynchronously calls this CallableReference.
  Future<HttpsCallableResult> Call() { return Call(Variant::Null()); }
  Future<HttpsCallableResult> Call(const Variant& data);

  // Pointer to the FunctionsInternal instance this reference belongs to.
  FunctionsInternal* functions_internal() const { return functions_; }

  static HttpsCallableResult MakeCallableResult(Variant&& data);

 private:
  // Returns the auth token for the current user, if Auth is present and has a
  // signed-in user with a token. Otherwise returns an empty string.
  std::string GetAuthToken() const;

  FunctionsInternal* functions_;
  std::string url_;
  HttpsCallableOptions options_;
};

}  // namespace internal
}  // namespace functions
}  // namespace firebase

#endif  // FIREBASE_FUNCTIONS_SRC_DESKTOP_CALLABLE_REFERENCE_DESKTOP_H_
