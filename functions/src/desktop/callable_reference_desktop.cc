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

#include "functions/src/desktop/callable_reference_desktop.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/rest/completion_dispatcher.h"
#include "app/rest/request.h"
#include "app/rest/transport_curl.h"
#include "app/rest/util.h"
#include "app/src/function_registry.h"
#include "app/src/log.h"
#include "app/src/variant_util.h"
#include "functions/src/desktop/functions_desktop.h"
#include "functions/src/desktop/serialization.h"
#include "functions/src/include/firebase/functions.h"
#include "functions/src/include/firebase/functions/common.h"

namespace firebase {
namespace functions {
namespace internal {

namespace {

// Ensures that if an App Check token Future is abandoned (for example, AppCheck
// is deleted before resolving the token), the waiting CallableOperation still
// launches its HTTP request without an App Check header.
struct AppCheckPendingGuard {
  explicit AppCheckPendingGuard(std::shared_ptr<CallableOperation> operation)
      : op(std::move(operation)) {}

  ~AppCheckPendingGuard() {
    if (!invoked.exchange(true, std::memory_order_acq_rel)) {
      if (op) {
        op->OnAppCheckAbandoned();
      }
    }
  }

  std::shared_ptr<CallableOperation> op;
  std::atomic<bool> invoked{false};
};

// Takes an HTTP status code and returns the corresponding Error code.
// Standard HTTP status code -> error mapping defined in:
// https://github.com/googleapis/googleapis/blob/master/google/rpc/code.proto
Error ErrorFromHttpStatus(int status) {
  switch (status) {
    case 200:
      return kErrorNone;
    case 400:
      return kErrorInvalidArgument;
    case 401:
      return kErrorUnauthenticated;
    case 403:
      return kErrorPermissionDenied;
    case 404:
      return kErrorNotFound;
    case 409:
      return kErrorAborted;
    case 429:
      return kErrorResourceExhausted;
    case 499:
      return kErrorCancelled;
    case 500:
      return kErrorInternal;
    case 501:
      return kErrorUnimplemented;
    case 503:
      return kErrorUnavailable;
    case 504:
      return kErrorDeadlineExceeded;
  }
  return kErrorUnknown;
}

// Returns true if the given status string is a known error, and sets `error`
// with the corresponding Error enum value.
bool ErrorFromStatus(const std::string& status, Error* error) {
  if (status == "OK") {
    *error = kErrorNone;
    return true;
  }
  if (status == "CANCELLED") {
    *error = kErrorCancelled;
    return true;
  }
  if (status == "UNKNOWN") {
    *error = kErrorUnknown;
    return true;
  }
  if (status == "INVALID_ARGUMENT") {
    *error = kErrorInvalidArgument;
    return true;
  }
  if (status == "DEADLINE_EXCEEDED") {
    *error = kErrorDeadlineExceeded;
    return true;
  }
  if (status == "NOT_FOUND") {
    *error = kErrorNotFound;
    return true;
  }
  if (status == "ALREADY_EXISTS") {
    *error = kErrorAlreadyExists;
    return true;
  }
  if (status == "PERMISSION_DENIED") {
    *error = kErrorPermissionDenied;
    return true;
  }
  if (status == "UNAUTHENTICATED") {
    *error = kErrorUnauthenticated;
    return true;
  }
  if (status == "RESOURCE_EXHAUSTED") {
    *error = kErrorResourceExhausted;
    return true;
  }
  if (status == "FAILED_PRECONDITION") {
    *error = kErrorFailedPrecondition;
    return true;
  }
  if (status == "ABORTED") {
    *error = kErrorAborted;
    return true;
  }
  if (status == "OUT_OF_RANGE") {
    *error = kErrorOutOfRange;
    return true;
  }
  if (status == "UNIMPLEMENTED") {
    *error = kErrorUnimplemented;
    return true;
  }
  if (status == "INTERNAL") {
    *error = kErrorInternal;
    return true;
  }
  if (status == "UNAVAILABLE") {
    *error = kErrorUnavailable;
    return true;
  }
  if (status == "DATA_LOSS") {
    *error = kErrorDataLoss;
    return true;
  }
  *error = kErrorUnknown;
  return false;
}

}  // namespace

bool CallableOperationCoordinator::TryRegister(
    const std::shared_ptr<CallableOperation>& op) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (shutting_down_) {
    return false;
  }
  active_ops_.insert(op);
  return true;
}

void CallableOperationCoordinator::EnterCompletionCallback(
    const std::shared_ptr<CallableOperation>& op, std::thread::id tid) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    completion_threads_[op.get()] = tid;
  }
  cv_.notify_all();
}

void CallableOperationCoordinator::Unregister(
    const std::shared_ptr<CallableOperation>& op, std::thread::id tid) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = completion_threads_.find(op.get());
    if (it != completion_threads_.end() && it->second == tid) {
      completion_threads_.erase(it);
    }
    active_ops_.erase(op);
  }
  cv_.notify_all();
}

bool CallableOperationCoordinator::IsShuttingDown() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return shutting_down_;
}

void CallableOperationCoordinator::ShutdownAndDrain() {
  std::vector<std::shared_ptr<CallableOperation>> ops_to_cancel;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    shutting_down_ = true;
    ops_to_cancel.reserve(active_ops_.size());
    for (const auto& op : active_ops_) {
      ops_to_cancel.push_back(op);
    }
  }

  // Pass 1: Cancel every snapshotted operation first, aborting active curl
  // handles and collecting pre-HTTP operations that need cancellation
  // completion.
  std::vector<std::shared_ptr<CallableOperation>> pre_http_canceled_ops;
  for (const auto& op : ops_to_cancel) {
    if (op->CancelForShutdown()) {
      pre_http_canceled_ops.push_back(op);
    }
  }
  ops_to_cancel.clear();

  // Pass 2: Enqueue pre-HTTP canceled operations onto CompletionDispatcher so
  // user callbacks do not run synchronously on the teardown thread.
  for (const auto& op : pre_http_canceled_ops) {
    auto task = [op]() { op->CompleteCanceledBeforeHttp(); };
    if (!rest::internal::EnqueueCompletionTask(std::move(task))) {
      op->CompleteCanceledBeforeHttp();
    }
  }
  pre_http_canceled_ops.clear();

  // Pass 3: Drain until every remaining operation in active_ops_ is already
  // executing its completion callback on the current thread.
  const std::thread::id self_tid = std::this_thread::get_id();
  auto has_other_active_ops = [this, self_tid]() {
    for (const auto& op : active_ops_) {
      auto it = completion_threads_.find(op.get());
      if (it == completion_threads_.end() || it->second != self_tid) {
        return true;
      }
    }
    return false;
  };

  while (true) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!has_other_active_ops()) {
        return;
      }
    }

    rest::internal::PumpResult pump_result =
        rest::internal::PumpCompletionIfOnWorkerThread(
            std::chrono::milliseconds(5));
    if (pump_result == rest::internal::PumpResult::kNotOnWorkerThread) {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this, &has_other_active_ops]() {
        return !has_other_active_ops();
      });
      return;
    }
  }
}

void CallableOperation::CallableResponse::MarkCompleted() {
  rest::Response::MarkCompleted();
  owner_->OnHttpFinished(/*failed=*/false);
}

void CallableOperation::CallableResponse::MarkFailed() {
  rest::Response::MarkFailed();
  owner_->OnHttpFinished(/*failed=*/true);
}

CallableOperation::CallableOperation(
    std::shared_ptr<CallableOperationCoordinator> coordinator,
    std::shared_ptr<ReferenceCountedFutureImpl> future_impl,
    SafeFutureHandle<HttpsCallableResult> future_handle, std::string url,
    std::string auth_token, std::string json_body, int64_t timeout_ms)
    : coordinator_(std::move(coordinator)),
      future_impl_(std::move(future_impl)),
      future_handle_(std::move(future_handle)),
      timeout_ms_(timeout_ms),
      response_(this) {
  request_.set_url(url.c_str());
  request_.set_method(rest::util::kPost);
  request_.add_header(rest::util::kContentType, rest::util::kApplicationJson);
  if (!auth_token.empty()) {
    std::string bearer = "Bearer " + auth_token;
    request_.add_header("Authorization", bearer.c_str());
  }
  request_.set_post_fields(json_body.data(), json_body.size());
}

CallableOperation::~CallableOperation() = default;

bool CallableOperation::MarkAwaitingAppCheck() {
  std::lock_guard<std::mutex> lock(state_mutex_);
  if (canceled_ || state_ != CallableOpState::kCreated) {
    return false;
  }
  state_ = CallableOpState::kAwaitingAppCheck;
  return true;
}

void CallableOperation::LaunchHttp(const std::string* app_check_token) {
  std::lock_guard<std::mutex> lock(state_mutex_);
  if (canceled_ || (state_ != CallableOpState::kCreated &&
                    state_ != CallableOpState::kAwaitingAppCheck)) {
    return;
  }
  state_ = CallableOpState::kInFlight;
  in_flight_self_ = shared_from_this();

  if (app_check_token != nullptr && !app_check_token->empty()) {
    request_.add_header("X-Firebase-AppCheck", app_check_token->c_str());
  }
  if (timeout_ms_ > 0) {
    request_.options().timeout_ms = timeout_ms_;
  }

  transport_ = std::make_unique<rest::TransportCurl>();
  transport_->set_is_async(true);
  transport_->Perform(&request_, &response_, &controller_);
}

void CallableOperation::OnAppCheckAbandoned() {
  if (coordinator_->IsShuttingDown()) {
    return;
  }
  std::shared_ptr<CallableOperation> self = shared_from_this();
  rest::internal::EnqueueCompletionTask(
      [self = std::move(self)]() { self->LaunchHttp(nullptr); });
}

bool CallableOperation::CancelForShutdown() {
  std::lock_guard<std::mutex> lock(state_mutex_);
  canceled_ = true;
  switch (state_) {
    case CallableOpState::kCreated:
    case CallableOpState::kAwaitingAppCheck:
      state_ = CallableOpState::kCompleting;
      return true;
    case CallableOpState::kInFlight:
      // Hold state_mutex_ across controller_->Cancel() so OnHttpFinished()
      // cannot reset controller_ concurrently.
      if (controller_) {
        controller_->Cancel();
      }
      return false;
    case CallableOpState::kCompleting:
    case CallableOpState::kDone:
      return false;
  }
  return false;
}

void CallableOperation::CompleteCanceledBeforeHttp() {
  std::shared_ptr<CallableOperation> self = shared_from_this();
  const std::thread::id tid = std::this_thread::get_id();

  coordinator_->EnterCompletionCallback(self, tid);

  {
    std::shared_ptr<ReferenceCountedFutureImpl> local_future_impl =
        std::move(future_impl_);
    SafeFutureHandle<HttpsCallableResult> local_handle =
        std::move(future_handle_);
    if (local_future_impl) {
      local_future_impl->CompleteWithResult(
          local_handle, kErrorCancelled, GetErrorMessage(kErrorCancelled),
          HttpsCallableReferenceInternal::MakeCallableResult(Variant::Null()));
    }
  }

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    state_ = CallableOpState::kDone;
  }
  coordinator_->Unregister(self, tid);
}

void CallableOperation::OnHttpFinished(bool failed) {
  std::shared_ptr<CallableOperation> self;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (state_ != CallableOpState::kInFlight) {
      return;
    }
    state_ = CallableOpState::kCompleting;
    self = std::move(in_flight_self_);
  }
  if (!self) {
    self = shared_from_this();
  }

  const std::thread::id tid = std::this_thread::get_id();
  coordinator_->EnterCompletionCallback(self, tid);

  Error error = kErrorNone;
  std::string error_description;
  Variant data = Variant::Null();
  ParseResponse(failed, &error, &error_description, &data);

  {
    std::shared_ptr<ReferenceCountedFutureImpl> local_future_impl =
        std::move(future_impl_);
    SafeFutureHandle<HttpsCallableResult> local_handle =
        std::move(future_handle_);
    if (local_future_impl) {
      local_future_impl->CompleteWithResult(
          local_handle, error, error_description.c_str(),
          HttpsCallableReferenceInternal::MakeCallableResult(std::move(data)));
    }
  }

  controller_.reset();
  transport_.reset();

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    state_ = CallableOpState::kDone;
  }
  coordinator_->Unregister(self, tid);
}

void CallableOperation::ParseResponse(bool failed, Error* error_out,
                                      std::string* error_description_out,
                                      Variant* data_out) const {
  if (failed) {
    Error error = kErrorInternal;
    if (response_.status() == rest::util::HttpRequestTimeout) {
      error = kErrorDeadlineExceeded;
    } else if (response_.status() == rest::util::HttpNoContent) {
      error = kErrorCancelled;
    }
    *error_out = error;
    *error_description_out = GetErrorMessage(error);
    *data_out = Variant::Null();
    return;
  }

  Error error = ErrorFromHttpStatus(response_.status());
  bool has_error = (error != kErrorNone);
  std::string error_description = GetErrorMessage(error);
  Variant data = Variant::Null();

  std::string body_str = response_.GetBody();
  firebase::LogDebug("Cloud Function response body = %s", body_str.c_str());
  Variant body = util::JsonToVariant(body_str.c_str());
  if (!body.is_map()) {
    has_error = true;
    error = kErrorInternal;
    error_description = "INTERNAL";
  } else {
    auto error_it = body.map().find("error");
    if (error_it != body.map().end()) {
      if (!has_error) {
        has_error = true;
        error = kErrorInternal;
        error_description = GetErrorMessage(error);
      }
      Variant error_variant = error_it->second;
      if (error_variant.is_map()) {
        const std::map<Variant, Variant>& error_map = error_variant.map();
        auto message_it = error_map.find("message");
        if (message_it != error_map.end() && message_it->second.is_string()) {
          error_description = message_it->second.string_value();
        }
        auto status_it = error_map.find("status");
        if (status_it != error_map.end() && status_it->second.is_string()) {
          if (!ErrorFromStatus(status_it->second.string_value(), &error)) {
            error = kErrorInternal;
            error_description = "INTERNAL";
          }
        }
      }
    }

    if (!has_error) {
      auto result_it = body.map().find("result");
      auto data_it = body.map().find("data");
      if (result_it != body.map().end()) {
        data = Decode(result_it->second);
      } else if (data_it != body.map().end()) {
        data = Decode(data_it->second);
      } else {
        has_error = true;
        error = kErrorInternal;
        error_description = "Response is missing data field.";
      }
    }
  }

  *error_out = error;
  *error_description_out = std::move(error_description);
  *data_out = std::move(data);
}

HttpsCallableReferenceInternal::HttpsCallableReferenceInternal(
    FunctionsInternal* functions, const char* url,
    const HttpsCallableOptions& options)
    : functions_(functions), url_(url ? url : ""), options_(options) {}

Functions* HttpsCallableReferenceInternal::functions() const {
  return functions_
             ? Functions::GetInstance(functions_->app(), functions_->region())
             : nullptr;
}

std::string HttpsCallableReferenceInternal::GetAuthToken() const {
  std::string result;
  App* app = functions_->app();
  app->function_registry()->CallFunction(
      ::firebase::internal::FnAuthGetCurrentToken, app, nullptr, &result);
  return result;
}

/* static */
HttpsCallableResult HttpsCallableReferenceInternal::MakeCallableResult(
    Variant&& data) {
  return HttpsCallableResult(std::move(data));
}

Future<HttpsCallableResult> HttpsCallableReferenceInternal::Call(
    const Variant& data) {
  std::shared_ptr<ReferenceCountedFutureImpl> future_impl =
      functions_->future_impl();
  std::shared_ptr<CallableOperationCoordinator> coordinator =
      functions_->coordinator();
  SafeFutureHandle<HttpsCallableResult> handle =
      future_impl->SafeAlloc<HttpsCallableResult>();
  Future<HttpsCallableResult> result = MakeFuture(future_impl.get(), handle);

  std::string auth_token = GetAuthToken();
  Variant body = Variant::EmptyMap();
  body.map()["data"] = Encode(data);
  std::string json_body = util::VariantToJson(body);

  firebase::LogDebug("Calling Cloud Function with url: %s\ndata: %s",
                     url_.c_str(), json_body.c_str());

  int64_t timeout_ms = functions_->request_timeout_ms_for_testing();
  std::shared_ptr<CallableOperation> op = std::make_shared<CallableOperation>(
      coordinator, future_impl, handle, url_, std::move(auth_token),
      std::move(json_body), timeout_ms);

  if (!coordinator->TryRegister(op)) {
    future_impl->CompleteWithResult(handle, kErrorCancelled,
                                    GetErrorMessage(kErrorCancelled),
                                    MakeCallableResult(Variant::Null()));
    return result;
  }

  Future<std::string> app_check_future;
  ::firebase::internal::FunctionId token_function_id =
      options_.limited_use_app_check_token
          ? ::firebase::internal::FnAppCheckGetLimitedUseTokenAsync
          : ::firebase::internal::FnAppCheckGetTokenAsync;
  bool succeeded = functions_->app()->function_registry()->CallFunction(
      token_function_id, functions_->app(), nullptr, &app_check_future);
  if (succeeded && app_check_future.status() != kFutureStatusInvalid) {
    if (!op->MarkAwaitingAppCheck()) {
      return result;
    }
    auto guard = std::make_shared<AppCheckPendingGuard>(op);
    app_check_future.OnCompletion(
        [guard](const Future<std::string>& future_token) {
          if (guard->invoked.exchange(true, std::memory_order_acq_rel)) {
            return;
          }
          const std::string* token =
              (future_token.error() == 0 && future_token.result() != nullptr &&
               !future_token.result()->empty())
                  ? future_token.result()
                  : nullptr;
          guard->op->LaunchHttp(token);
        });
  } else {
    op->LaunchHttp(nullptr);
  }

  return result;
}

}  // namespace internal
}  // namespace functions
}  // namespace firebase
