// Copyright 2026 Google LLC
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

#include "storage/src/desktop/desktop_operation.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "app/rest/transport_curl.h"
#include "app/rest/util.h"
#include "app/src/function_registry.h"
#include "app/src/include/firebase/app.h"
#include "app/src/log.h"
#include "app/src/variant_util.h"
#include "storage/src/common/list_result_internal.h"
#include "storage/src/desktop/controller_desktop.h"
#include "storage/src/desktop/curl_requests.h"
#include "storage/src/desktop/metadata_desktop.h"
#include "storage/src/desktop/storage_desktop.h"
#include "storage/src/desktop/storage_reference_desktop.h"
#include "storage/src/include/firebase/storage/common.h"
#include "storage/src/include/firebase/storage/list_result.h"
#include "storage/src/include/firebase/storage/metadata.h"

namespace firebase {
namespace storage {
namespace internal {

// External test hook referenced by storage/integration_test.
bool g_retry_all_errors_for_testing = false;

struct DispatcherState {
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<std::function<void()>> queue;
  bool stopping = false;
  bool started = false;
  std::thread::id thread_id;
};

struct TimerEntry {
  enum class Kind {
    kRetryBackoff,
    kAppCheckTimeout,
  };

  std::chrono::steady_clock::time_point due;
  Kind kind = Kind::kRetryBackoff;
  uint64_t generation = 0;
  std::weak_ptr<DesktopOperation> op;

  bool operator>(const TimerEntry& other) const { return due > other.due; }
};

struct ExecutorState {
  std::mutex mutex;
  std::condition_variable cv;
  bool stopping = false;
  bool started = false;
  std::deque<ExecutorEvent> immediate_queue;
  std::priority_queue<TimerEntry, std::vector<TimerEntry>,
                      std::greater<TimerEntry>>
      retry_heap;
  std::unordered_map<uint64_t, std::shared_ptr<DesktopOperation>> active_ops;
};

namespace {

void PostEventToState(const std::shared_ptr<ExecutorState>& state,
                      ExecutorEvent event) {
  if (!state) return;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->stopping) return;
    state->immediate_queue.push_back(std::move(event));
  }
  state->cv.notify_one();
}

void PushTimerToState(const std::shared_ptr<ExecutorState>& state,
                      TimerEntry entry) {
  if (!state) return;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->stopping) return;
    state->retry_heap.push(std::move(entry));
  }
  state->cv.notify_one();
}

void RemoveActiveOperation(const std::shared_ptr<ExecutorState>& state,
                           uint64_t operation_id) {
  if (!state) return;
  std::shared_ptr<DesktopOperation> removed;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    auto it = state->active_ops.find(operation_id);
    if (it != state->active_ops.end()) {
      removed = std::move(it->second);
      state->active_ops.erase(it);
    }
  }
}

bool IsTransferOperation(OperationKind kind) {
  return kind == OperationKind::kGetFile || kind == OperationKind::kGetBytes ||
         kind == OperationKind::kPutBytes || kind == OperationKind::kPutFile;
}

bool IsSuccessStatus(const OperationSpec& spec, const AttemptOutcome& outcome) {
  if (outcome.local_file_error || outcome.buffer_overflow ||
      outcome.cancelled) {
    return false;
  }
  return spec.kind == OperationKind::kDelete
             ? outcome.http_status == rest::util::HttpNoContent
             : outcome.http_status == rest::util::HttpSuccess;
}

bool IsRetryable(const OperationSpec& spec, const AttemptOutcome& outcome) {
  if (outcome.cancelled || outcome.buffer_overflow ||
      IsSuccessStatus(spec, outcome)) {
    return false;
  }
  if (g_retry_all_errors_for_testing) return true;
  if (outcome.local_file_error) return false;
  return outcome.timed_out || outcome.http_status == 408 ||
         outcome.http_status == 429 ||
         (outcome.http_status >= 500 && outcome.http_status < 600);
}

std::string BuildListUrl(const OperationSpec& spec) {
  std::string url = spec.endpoint.scheme;
  url += "://";
  url += spec.endpoint.host;
  url += ":";
  url += std::to_string(spec.endpoint.port);
  url += "/v0/b/";
  url += spec.path.GetBucket();
  url += "/o";

  std::string prefix = spec.path.GetPath().str();
  if (!prefix.empty() && prefix.back() != '/') {
    prefix += "/";
  }

  url += "?delimiter=/";
  if (!prefix.empty()) {
    url += "&prefix=" + rest::util::EncodeUrl(prefix);
  }
  if (spec.max_results_per_page > 0) {
    url += "&maxResults=" + std::to_string(spec.max_results_per_page);
  }
  if (!spec.page_token.empty()) {
    url += "&pageToken=" + rest::util::EncodeUrl(spec.page_token);
  }
  return url;
}

void ApplyCommonHeaders(rest::Request* request, const OperationSpec& spec,
                        const std::string& auth_token,
                        const std::string& app_check_token,
                        const char* content_type) {
  request->options().timeout_ms = 0;
  if (!auth_token.empty()) {
    std::string auth_header = "Bearer " + auth_token;
    request->add_header("Authorization", auth_header.c_str());
  }
  if (content_type != nullptr && content_type[0] != '\0') {
    request->add_header("Content-Type", content_type);
  }
  if (!spec.endpoint.user_agent.empty()) {
    request->add_header("X-Firebase-Storage-Version",
                        spec.endpoint.user_agent.c_str());
  }
  if (!app_check_token.empty()) {
    request->add_header("X-Firebase-AppCheck", app_check_token.c_str());
  }
}

void CompleteErrorOnHandle(ReferenceCountedFutureImpl* future_impl,
                           StorageFutureHandle& local_handle, Error error_code,
                           const char* error_message) {
  if (auto* h = std::get_if<SafeFutureHandle<void>>(&local_handle)) {
    future_impl->Complete(std::move(*h), error_code, error_message);
  } else if (auto* h = std::get_if<SafeFutureHandle<size_t>>(&local_handle)) {
    future_impl->Complete(std::move(*h), error_code, error_message);
  } else if (auto* h =
                 std::get_if<SafeFutureHandle<std::string>>(&local_handle)) {
    future_impl->Complete(std::move(*h), error_code, error_message);
  } else if (auto* h = std::get_if<SafeFutureHandle<Metadata>>(&local_handle)) {
    future_impl->CompleteWithResult(std::move(*h), error_code, error_message,
                                    MetadataInternal::GetInvalidMetadata());
  } else if (auto* h = std::get_if<SafeFutureHandle<StorageListResult>>(
                 &local_handle)) {
    future_impl->CompleteWithResult(std::move(*h), error_code, error_message,
                                    StorageListResult());
  }
}

void CompleteHttpError(ReferenceCountedFutureImpl* future_impl,
                       StorageFutureHandle& local_handle,
                       const OperationSpec& spec,
                       const AttemptOutcome& outcome) {
  Error err = HttpToErrorCode(outcome.http_status);
  if (spec.kind == OperationKind::kDelete &&
      outcome.http_status == rest::util::HttpSuccess) {
    err = kErrorUnknown;
  }
  StorageNetworkError parsed;
  std::string parsed_message;
  const char* msg = kInvalidJsonResponse;
  if (parsed.Parse(outcome.response_body.c_str())) {
    parsed_message = parsed.error_message();
    msg = parsed_message.c_str();
  }
  CompleteErrorOnHandle(future_impl, local_handle, err, msg);
}

void CompleteFutureFromOutcome(StorageInternal* storage,
                               ReferenceCountedFutureImpl* future_impl,
                               StorageFutureHandle& local_handle,
                               const OperationSpec& spec,
                               const AttemptOutcome& outcome) {
  if (outcome.cancelled) {
    CompleteErrorOnHandle(future_impl, local_handle, kErrorCancelled,
                          GetErrorMessage(kErrorCancelled));
    return;
  }
  if (outcome.timed_out) {
    CompleteErrorOnHandle(future_impl, local_handle, kErrorRetryLimitExceeded,
                          GetErrorMessage(kErrorRetryLimitExceeded));
    return;
  }
  if (outcome.buffer_overflow) {
    CompleteErrorOnHandle(future_impl, local_handle, kErrorDownloadSizeExceeded,
                          GetErrorMessage(kErrorDownloadSizeExceeded));
    return;
  }
  if (outcome.local_file_error) {
    const char* msg = outcome.error_message.empty()
                          ? GetErrorMessage(kErrorUnknown)
                          : outcome.error_message.c_str();
    CompleteErrorOnHandle(future_impl, local_handle, kErrorUnknown, msg);
    return;
  }

  if (!IsSuccessStatus(spec, outcome)) {
    CompleteHttpError(future_impl, local_handle, spec, outcome);
    return;
  }

  switch (spec.kind) {
    case OperationKind::kDelete: {
      if (auto* h = std::get_if<SafeFutureHandle<void>>(&local_handle)) {
        future_impl->Complete(std::move(*h), kErrorNone, "");
      }
      break;
    }
    case OperationKind::kGetBytes:
    case OperationKind::kGetFile: {
      if (auto* h = std::get_if<SafeFutureHandle<size_t>>(&local_handle)) {
        future_impl->CompleteWithResult(std::move(*h), kErrorNone, "",
                                        outcome.bytes_transferred);
      }
      break;
    }
    case OperationKind::kGetDownloadUrl: {
      auto* h = std::get_if<SafeFutureHandle<std::string>>(&local_handle);
      if (!h) break;
      StorageReference ref = StorageReferenceInternal::Wrap(
          new StorageReferenceInternal(spec.path, storage));
      MetadataInternal meta(ref);
      if (meta.ImportFromJson(outcome.response_body.c_str())) {
        future_impl->CompleteWithResult(std::move(*h), kErrorNone, "",
                                        std::string(meta.download_url()));
      } else {
        future_impl->Complete(std::move(*h), kErrorUnknown,
                              kInvalidJsonResponse);
      }
      break;
    }
    case OperationKind::kGetMetadata:
    case OperationKind::kUpdateMetadata:
    case OperationKind::kPutBytes:
    case OperationKind::kPutFile: {
      auto* h = std::get_if<SafeFutureHandle<Metadata>>(&local_handle);
      if (!h) break;
      StorageReference ref = StorageReferenceInternal::Wrap(
          new StorageReferenceInternal(spec.path, storage));
      auto* meta_internal = new MetadataInternal(ref);
      if (meta_internal->ImportFromJson(outcome.response_body.c_str())) {
        Metadata result = MetadataInternal::AsMetadata(meta_internal);
        future_impl->Complete<Metadata>(
            *h, kErrorNone, "",
            [&result](Metadata* data) { *data = std::move(result); });
      } else {
        delete meta_internal;
        future_impl->CompleteWithResult(std::move(*h), kErrorUnknown,
                                        kInvalidJsonResponse,
                                        MetadataInternal::GetInvalidMetadata());
      }
      break;
    }
    case OperationKind::kList: {
      auto* h = std::get_if<SafeFutureHandle<StorageListResult>>(&local_handle);
      if (!h) break;
      Variant response_variant =
          util::JsonToVariant(outcome.response_body.c_str());
      if (response_variant.is_map()) {
        auto& map = response_variant.map();
        std::vector<StorageReference> prefixes;
        std::vector<StorageReference> items;
        std::string next_page_token;

        auto prefixes_it = map.find(Variant("prefixes"));
        if (prefixes_it != map.end() && prefixes_it->second.is_vector()) {
          for (const auto& prefix_variant : prefixes_it->second.vector()) {
            if (prefix_variant.is_string()) {
              std::string prefix_str = prefix_variant.string_value();
              if (!prefix_str.empty() && prefix_str.back() == '/') {
                prefix_str.pop_back();
              }
              prefixes.push_back(StorageReferenceInternal::Wrap(
                  storage->GetReference(prefix_str.c_str())));
            }
          }
        }

        auto items_it = map.find(Variant("items"));
        if (items_it != map.end() && items_it->second.is_vector()) {
          for (const auto& item_variant : items_it->second.vector()) {
            if (item_variant.is_map()) {
              const auto& item_map = item_variant.map();
              auto name_it = item_map.find(Variant("name"));
              if (name_it != item_map.end() && name_it->second.is_string()) {
                items.push_back(StorageReferenceInternal::Wrap(
                    storage->GetReference(name_it->second.string_value())));
              }
            }
          }
        }

        auto token_it = map.find(Variant("nextPageToken"));
        if (token_it != map.end() && token_it->second.is_string()) {
          next_page_token = token_it->second.string_value();
        }

        auto* result_internal =
            new StorageListResultInternal(prefixes, items, next_page_token);
        StorageListResult list_result =
            StorageListResultInternal::AsStorageListResult(result_internal);
        future_impl->Complete<StorageListResult>(
            *h, kErrorNone, "", [&list_result](StorageListResult* data) {
              *data = std::move(list_result);
            });
      } else {
        LogWarning("Failed to parse list response. Buffer: %s",
                   outcome.response_body.c_str());
        future_impl->CompleteWithResult(std::move(*h), kErrorUnknown,
                                        kInvalidJsonResponse,
                                        StorageListResult());
      }
      break;
    }
  }
}

}  // namespace

struct ExecutorRuntime {
  static void DispatchCompletion(const std::shared_ptr<ExecutorState>& exec,
                                 const std::shared_ptr<DesktopOperation>& op,
                                 AttemptOutcome outcome) {
    auto guard = LifetimeGate<StorageInternal>::TryEnter(op->storage_gate());
    if (!guard) {
      op->MarkControllerFinished(/*clear_operation=*/true);
      DetachListenerOperation(op->listener_weak(), op->operation_id());
      return;
    }

    guard.get()->callback_dispatcher().Post(
        [exec, op, outcome = std::move(outcome)]() {
          // Run controller finalization and listener detach on
          // CallbackDispatcher so all previously queued progress/pause events
          // see a valid Controller and cannot re-insert detached map entries.
          op->MarkControllerFinished(/*clear_operation=*/true);
          DetachListenerOperation(op->listener_weak(), op->operation_id());

          auto cb_guard =
              LifetimeGate<StorageInternal>::TryEnter(op->storage_gate());
          if (!cb_guard) {
            return;
          }

          RemoveActiveOperation(exec, op->operation_id());

          ReferenceCountedFutureImpl* future_impl = nullptr;
          StorageFutureHandle local_handle;
          op->ExtractFutureForCompletion(&future_impl, &local_handle);
          if (future_impl == nullptr || !HasStorageFutureHandle(local_handle)) {
            return;
          }

          CompleteFutureFromOutcome(cb_guard.get(), future_impl, local_handle,
                                    op->spec(), outcome);
          // Never dereference cb_guard.get() after CompleteFutureFromOutcome
          // because OnCompletion callbacks may destroy Storage re-entrantly.
        });
  }

  static void BeginAttemptOrAppCheck(
      const std::shared_ptr<ExecutorState>& exec,
      const std::shared_ptr<DesktopOperation>& op) {
    if (op->is_cancelled_or_shutting_down()) {
      AttemptOutcome cancelled;
      cancelled.cancelled = true;
      {
        std::lock_guard<std::mutex> lock(op->mutex_);
        op->phase_ = DesktopOperation::Phase::kCompleting;
      }
      DispatchCompletion(exec, op, std::move(cancelled));
      return;
    }

    std::string auth_token;
    Future<std::string> app_check_future;
    bool has_app_check = false;
    std::chrono::milliseconds app_check_timeout(10000);
    {
      auto guard = LifetimeGate<StorageInternal>::TryEnter(op->storage_gate());
      if (!guard) return;
      auth_token = guard.get()->GetAuthToken();
      app_check_timeout = guard.get()->GetAppCheckTimeout();
      if (App* app = guard.get()->app()) {
        has_app_check = app->function_registry()->CallFunction(
            ::firebase::internal::FnAppCheckGetTokenAsync, app, nullptr,
            &app_check_future);
      }
    }

    if (!has_app_check || app_check_future.status() == kFutureStatusInvalid) {
      StartHttpAttempt(exec, op, auth_token, /*app_check_token=*/"");
      return;
    }

    if (app_check_future.status() == kFutureStatusComplete) {
      std::string token;
      if (app_check_future.error() == 0 &&
          app_check_future.result() != nullptr) {
        token = *app_check_future.result();
      }
      StartHttpAttempt(exec, op, auth_token, token);
      return;
    }

    // Event-driven App Check wait with timer entry on retry_heap.
    uint64_t timer_gen = 0;
    uint64_t wait_id = 0;
    {
      std::lock_guard<std::mutex> lock(op->mutex_);
      if (op->phase_ == DesktopOperation::Phase::kCancelling ||
          op->phase_ == DesktopOperation::Phase::kCompleting ||
          op->phase_ == DesktopOperation::Phase::kTerminal ||
          op->is_cancelled_or_shutting_down()) {
        op->phase_ = DesktopOperation::Phase::kCompleting;
        AttemptOutcome cancelled;
        cancelled.cancelled = true;
        // Unlock before dispatching completion.
        timer_gen = 0;
      } else {
        op->phase_ = DesktopOperation::Phase::kWaitingAppCheckToken;
        op->pending_auth_token_ = auth_token;
        op->pending_app_check_future_ = app_check_future;
        timer_gen = ++op->timer_generation_;
        wait_id = ++op->app_check_wait_id_;
      }
    }

    if (timer_gen == 0) {
      AttemptOutcome cancelled;
      cancelled.cancelled = true;
      DispatchCompletion(exec, op, std::move(cancelled));
      return;
    }

    TimerEntry timeout_entry;
    timeout_entry.due = std::chrono::steady_clock::now() + app_check_timeout;
    timeout_entry.kind = TimerEntry::Kind::kAppCheckTimeout;
    timeout_entry.generation = timer_gen;
    timeout_entry.op = op;
    PushTimerToState(exec, std::move(timeout_entry));

    std::weak_ptr<ExecutorState> exec_weak = exec;
    std::weak_ptr<DesktopOperation> op_weak = op;
    auto cb_handle = app_check_future.AddOnCompletion(
        [exec_weak, op_weak, wait_id](const Future<std::string>& f) {
          auto locked_exec = exec_weak.lock();
          auto locked_op = op_weak.lock();
          if (!locked_exec || !locked_op) return;
          std::string token;
          if (f.error() == 0 && f.result() != nullptr) {
            token = *f.result();
          }
          ExecutorEvent ev;
          ev.type = ExecutorEvent::Type::kAppCheckTokenReady;
          ev.op = std::move(locked_op);
          ev.attempt_id = wait_id;
          ev.app_check_token = std::move(token);
          PostEventToState(locked_exec, std::move(ev));
        });

    Future<std::string> future_to_remove;
    bool remove_callback = false;
    {
      std::lock_guard<std::mutex> lock(op->mutex_);
      if (op->phase_ == DesktopOperation::Phase::kWaitingAppCheckToken &&
          op->app_check_wait_id_ == wait_id) {
        op->app_check_cb_handle_ = cb_handle;
      } else {
        future_to_remove = app_check_future;
        remove_callback = true;
      }
    }
    if (remove_callback) {
      future_to_remove.RemoveOnCompletion(cb_handle);
    }
  }

  static void StartHttpAttempt(const std::shared_ptr<ExecutorState>& exec,
                               const std::shared_ptr<DesktopOperation>& op,
                               const std::string& auth_token,
                               const std::string& app_check_token) {
    bool in_phase2 = false;
    uint64_t attempt_id = 0;
    {
      std::lock_guard<std::mutex> lock(op->mutex_);
      if (op->phase_ == DesktopOperation::Phase::kCancelling ||
          op->phase_ == DesktopOperation::Phase::kCompleting ||
          op->phase_ == DesktopOperation::Phase::kTerminal ||
          op->is_cancelled_or_shutting_down()) {
        op->phase_ = DesktopOperation::Phase::kCompleting;
        attempt_id = 0;
      } else {
        in_phase2 = op->in_phase2_;
        attempt_id = ++op->active_attempt_id_;
        op->phase_ = in_phase2 ? DesktopOperation::Phase::kInFlightPhase2
                               : DesktopOperation::Phase::kInFlight;
        op->paused_ = false;
      }
    }

    if (attempt_id == 0) {
      AttemptOutcome cancelled;
      cancelled.cancelled = true;
      DispatchCompletion(exec, op, std::move(cancelled));
      return;
    }

    const OperationSpec& spec = op->spec();
    const bool report_progress = !in_phase2 && IsTransferOperation(spec.kind);

    if (report_progress) {
      // Reset progress counter cleanly at the start of every Phase 1 attempt.
      op->bytes_transferred_.store(0, std::memory_order_relaxed);
      if (spec.kind == OperationKind::kPutBytes) {
        op->total_byte_count_.store(static_cast<int64_t>(spec.buffer_size),
                                    std::memory_order_relaxed);
      } else if (spec.kind == OperationKind::kGetBytes ||
                 spec.kind == OperationKind::kGetFile) {
        op->total_byte_count_.store(-1, std::memory_order_relaxed);
      }
    }

    std::unique_ptr<rest::Request> request;
    if (in_phase2) {
      auto req =
          std::make_unique<AttemptRequest>(op, /*report_progress=*/false);
      req->set_url(spec.path.AsHttpUrl(spec.endpoint).c_str());
      req->set_method("PATCH");
      ApplyCommonHeaders(req.get(), spec, auth_token, app_check_token,
                         "application/json");
      if (spec.patch_metadata_json.has_value()) {
        req->set_post_fields(spec.patch_metadata_json->c_str(),
                             spec.patch_metadata_json->size());
      }
      request = std::move(req);
    } else {
      switch (spec.kind) {
        case OperationKind::kDelete: {
          auto req =
              std::make_unique<AttemptRequest>(op, /*report_progress=*/false);
          req->set_url(spec.path.AsHttpUrl(spec.endpoint).c_str());
          req->set_method("DELETE");
          ApplyCommonHeaders(req.get(), spec, auth_token, app_check_token,
                             nullptr);
          request = std::move(req);
          break;
        }
        case OperationKind::kGetFile:
        case OperationKind::kGetBytes: {
          auto req =
              std::make_unique<AttemptRequest>(op, /*report_progress=*/false);
          req->set_url(spec.path.AsHttpUrl(spec.endpoint).c_str());
          req->set_method(rest::util::kGet);
          ApplyCommonHeaders(req.get(), spec, auth_token, app_check_token,
                             nullptr);
          request = std::move(req);
          break;
        }
        case OperationKind::kGetMetadata:
        case OperationKind::kGetDownloadUrl: {
          auto req =
              std::make_unique<AttemptRequest>(op, /*report_progress=*/false);
          req->set_url(spec.path.AsHttpMetadataUrl(spec.endpoint).c_str());
          req->set_method(rest::util::kGet);
          ApplyCommonHeaders(req.get(), spec, auth_token, app_check_token,
                             nullptr);
          request = std::move(req);
          break;
        }
        case OperationKind::kUpdateMetadata: {
          auto req =
              std::make_unique<AttemptRequest>(op, /*report_progress=*/false);
          req->set_url(spec.path.AsHttpUrl(spec.endpoint).c_str());
          req->set_method("PATCH");
          ApplyCommonHeaders(req.get(), spec, auth_token, app_check_token,
                             "application/json");
          if (spec.patch_metadata_json.has_value()) {
            req->set_post_fields(spec.patch_metadata_json->c_str(),
                                 spec.patch_metadata_json->size());
          }
          request = std::move(req);
          break;
        }
        case OperationKind::kList: {
          auto req =
              std::make_unique<AttemptRequest>(op, /*report_progress=*/false);
          std::string list_url = BuildListUrl(spec);
          req->set_url(list_url.c_str());
          req->set_method(rest::util::kGet);
          ApplyCommonHeaders(req.get(), spec, auth_token, app_check_token,
                             nullptr);
          request = std::move(req);
          break;
        }
        case OperationKind::kPutBytes: {
          auto req = std::make_unique<AttemptRequestBinary>(
              static_cast<const char*>(spec.upload_buffer), spec.buffer_size,
              op, report_progress);
          req->set_url(spec.path.AsHttpUrl(spec.endpoint).c_str());
          req->set_method(rest::util::kPost);
          ApplyCommonHeaders(req.get(), spec, auth_token, app_check_token,
                             spec.content_type.c_str());
          request = std::move(req);
          break;
        }
        case OperationKind::kPutFile: {
          auto req = std::make_unique<AttemptRequestFile>(
              spec.local_file_path.c_str(), 0, op, report_progress);
          if (!req->IsFileOpen()) {
            AttemptOutcome file_err;
            file_err.local_file_error = true;
            file_err.error_message = "Could not read file.";
            HandleAttemptFinished(exec, op, attempt_id, std::move(file_err));
            return;
          }
          op->total_byte_count_.store(static_cast<int64_t>(req->file_size()),
                                      std::memory_order_relaxed);
          req->set_url(spec.path.AsHttpUrl(spec.endpoint).c_str());
          req->set_method(rest::util::kPost);
          ApplyCommonHeaders(req.get(), spec, auth_token, app_check_token,
                             spec.content_type.c_str());
          request = std::move(req);
          break;
        }
      }
    }

    auto response =
        std::make_unique<AttemptResponse>(op, attempt_id, report_progress);
    auto attempt =
        std::make_shared<RestAttempt>(std::move(request), std::move(response));

    TransportFactory factory;
    {
      auto guard = LifetimeGate<StorageInternal>::TryEnter(op->storage_gate());
      if (!guard) return;
      factory = guard.get()->GetTransportFactory();
    }

    if (!attempt->Start(factory)) {
      AttemptOutcome failed;
      failed.http_status = 0;
      HandleAttemptFinished(exec, op, attempt_id, std::move(failed));
      return;
    }

    bool cancel_immediately = false;
    bool post_pause = false;
    while (true) {
      {
        std::lock_guard<std::mutex> lock(op->mutex_);
        if (op->active_attempt_id_ != attempt_id ||
            op->phase_ == DesktopOperation::Phase::kCancelling ||
            op->phase_ == DesktopOperation::Phase::kCompleting ||
            op->phase_ == DesktopOperation::Phase::kTerminal ||
            op->is_cancelled_or_shutting_down()) {
          op->active_attempt_ = attempt;
          cancel_immediately = true;
          break;
        }
        if (in_phase2 || !op->pending_pause_) {
          op->active_attempt_ = attempt;
          break;
        }
      }

      // Apply pending_pause_ before publishing active_attempt_ so Resume() and
      // is_paused() never observe a transient unpaused state or race
      // attempt->Pause().
      const bool paused_ok = attempt->Pause();
      bool need_resume = false;
      {
        std::lock_guard<std::mutex> lock(op->mutex_);
        if (op->active_attempt_id_ != attempt_id ||
            op->phase_ == DesktopOperation::Phase::kCancelling ||
            op->phase_ == DesktopOperation::Phase::kCompleting ||
            op->phase_ == DesktopOperation::Phase::kTerminal ||
            op->is_cancelled_or_shutting_down()) {
          op->active_attempt_ = attempt;
          cancel_immediately = true;
          break;
        }
        if (!op->pending_pause_) {
          need_resume = paused_ok;
        } else {
          op->active_attempt_ = attempt;
          op->pending_pause_ = false;
          op->paused_ = paused_ok;
          post_pause = paused_ok;
          break;
        }
      }
      if (need_resume) {
        attempt->Resume();
      }
    }

    if (cancel_immediately) {
      attempt->Cancel();
    } else if (post_pause) {
      HandlePauseNotify(op);
    }
  }

  static void HandleAttemptFinished(const std::shared_ptr<ExecutorState>& exec,
                                    const std::shared_ptr<DesktopOperation>& op,
                                    uint64_t attempt_id,
                                    AttemptOutcome outcome) {
    std::shared_ptr<RestAttempt> finished_attempt;
    bool should_ignore = false;
    bool was_cancelled = false;
    bool in_phase2 = false;
    {
      std::lock_guard<std::mutex> lock(op->mutex_);
      if (attempt_id != op->active_attempt_id_ ||
          op->phase_ == DesktopOperation::Phase::kCompleting ||
          op->phase_ == DesktopOperation::Phase::kTerminal) {
        should_ignore = true;
      } else {
        finished_attempt = std::move(op->active_attempt_);
        op->paused_ = false;
        in_phase2 = op->in_phase2_;
        was_cancelled = (op->phase_ == DesktopOperation::Phase::kCancelling) ||
                        op->is_cancelled_or_shutting_down() ||
                        outcome.cancelled;
      }
    }
    if (should_ignore) return;

    // Destroy finished_attempt outside op->mutex_ so ~TransportCurl() waits
    // until CurlThread has finished CompleteOperation() before buffers can be
    // freed by caller callbacks or retries can reuse output streams/buffers.
    finished_attempt.reset();

    if (op->storage_gate()->IsShuttingDown()) {
      return;
    }

    if (was_cancelled) {
      outcome.cancelled = true;
      {
        std::lock_guard<std::mutex> lock(op->mutex_);
        op->phase_ = DesktopOperation::Phase::kCompleting;
      }
      DispatchCompletion(exec, op, std::move(outcome));
      return;
    }

    const OperationSpec& spec = op->spec();
    // Phase 1 upload succeeded and metadata PATCH is needed -> advance to
    // Phase 2.
    if (!in_phase2 && IsSuccessStatus(spec, outcome) &&
        (spec.kind == OperationKind::kPutBytes ||
         spec.kind == OperationKind::kPutFile) &&
        spec.patch_metadata_json.has_value()) {
      std::pair<std::chrono::milliseconds, std::chrono::milliseconds> backoff(
          std::chrono::milliseconds(1000), std::chrono::milliseconds(30000));
      {
        auto guard =
            LifetimeGate<StorageInternal>::TryEnter(op->storage_gate());
        if (!guard) return;
        backoff = guard.get()->GetRetryBackoff();
      }
      {
        std::lock_guard<std::mutex> lock(op->mutex_);
        op->in_phase2_ = true;
        op->pending_pause_ = false;
        op->paused_ = false;
        op->next_backoff_ = backoff.first;
        op->max_backoff_ = backoff.second;
        op->phase_deadline_ =
            std::chrono::steady_clock::now() +
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(
                    spec.max_metadata_retry_time_seconds));
      }
      BeginAttemptOrAppCheck(exec, op);
      return;
    }

    // Retryable failure within phase deadline -> schedule exponential backoff.
    if (IsRetryable(spec, outcome)) {
      auto now = std::chrono::steady_clock::now();
      std::chrono::milliseconds sleep_duration(0);
      uint64_t timer_gen = 0;
      bool can_retry = false;
      {
        std::lock_guard<std::mutex> lock(op->mutex_);
        if (!op->is_cancelled_or_shutting_down() &&
            now + op->next_backoff_ <= op->phase_deadline_) {
          sleep_duration = op->next_backoff_;
          op->next_backoff_ = std::min(op->next_backoff_ * 2, op->max_backoff_);
          op->phase_ = DesktopOperation::Phase::kWaitingRetry;
          timer_gen = ++op->timer_generation_;
          can_retry = true;
        }
      }
      if (can_retry) {
        TimerEntry retry_entry;
        retry_entry.due = now + sleep_duration;
        retry_entry.kind = TimerEntry::Kind::kRetryBackoff;
        retry_entry.generation = timer_gen;
        retry_entry.op = op;
        PushTimerToState(exec, std::move(retry_entry));
        return;
      }
    }

    // Terminal completion (success or non-retryable / deadline-exhausted
    // error).
    {
      std::lock_guard<std::mutex> lock(op->mutex_);
      op->phase_ = DesktopOperation::Phase::kCompleting;
    }
    DispatchCompletion(exec, op, std::move(outcome));
  }

  static void HandleCancelEvent(const std::shared_ptr<ExecutorState>& exec,
                                const std::shared_ptr<DesktopOperation>& op) {
    Future<std::string> app_check_future;
    detail::CompletionCallbackHandle cb_handle;
    bool remove_app_check = false;
    std::shared_ptr<RestAttempt> attempt_to_cancel;
    bool complete_now = false;
    {
      std::lock_guard<std::mutex> lock(op->mutex_);
      if (op->phase_ == DesktopOperation::Phase::kCompleting ||
          op->phase_ == DesktopOperation::Phase::kTerminal) {
        return;
      }
      op->cancelled_.store(true, std::memory_order_release);
      ++op->timer_generation_;
      ++op->app_check_wait_id_;
      op->paused_ = false;
      op->pending_pause_ = false;
      if (op->pending_app_check_future_.status() != kFutureStatusInvalid) {
        app_check_future = std::move(op->pending_app_check_future_);
        cb_handle = op->app_check_cb_handle_;
        op->app_check_cb_handle_ = detail::CompletionCallbackHandle();
        remove_app_check = true;
      }
      if (op->active_attempt_) {
        // Wait for AttemptFinishedEvent so CurlThread finishes
        // CompleteOperation and ~RestAttempt() drains before Future::Complete
        // returns to caller.
        op->phase_ = DesktopOperation::Phase::kCancelling;
        attempt_to_cancel = op->active_attempt_;
      } else {
        op->phase_ = DesktopOperation::Phase::kCompleting;
        complete_now = true;
      }
    }

    if (remove_app_check) {
      app_check_future.RemoveOnCompletion(cb_handle);
    }
    if (attempt_to_cancel) {
      attempt_to_cancel->Cancel();
    }
    if (complete_now && !op->storage_gate()->IsShuttingDown()) {
      AttemptOutcome cancelled;
      cancelled.cancelled = true;
      DispatchCompletion(exec, op, std::move(cancelled));
    }
  }

  static void HandleProgressEvent(const std::shared_ptr<DesktopOperation>& op) {
    op->ConsumeProgressNotification();
    if (op->is_cancelled_or_shutting_down()) return;

    const int64_t bytes = op->bytes_transferred();
    const int64_t total = op->total_byte_count();

    if (const auto& ctrl = op->controller_state()) {
      std::lock_guard<std::mutex> lock(ctrl->mutex);
      ctrl->cached_bytes_transferred = bytes;
      if (total >= 0) {
        ctrl->cached_total_byte_count = total;
      }
    }

    auto ls = op->listener_weak().lock();
    if (!ls) return;

    auto guard = LifetimeGate<StorageInternal>::TryEnter(op->storage_gate());
    if (!guard) return;

    std::weak_ptr<ListenerState> listener_weak = op->listener_weak();
    std::shared_ptr<ControllerState> ctrl_state = op->controller_state();
    const uint64_t op_id = op->operation_id();

    guard.get()->callback_dispatcher().Post(
        [listener_weak, ctrl_state, op_id, bytes, total]() {
          auto state = listener_weak.lock();
          if (!state) return;
          auto listener_guard = LifetimeGate<Listener>::TryEnter(state->gate);
          if (!listener_guard) return;

          bool should_notify = false;
          {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (!state->detached) {
              auto it = state->attachments.find(op_id);
              if (it != state->attachments.end() &&
                  (it->second.bytes_transferred != bytes ||
                   it->second.total_byte_count != total)) {
                it->second.bytes_transferred = bytes;
                it->second.total_byte_count = total;
                should_notify = true;
              }
            }
          }
          if (should_notify) {
            Controller controller = ControllerInternal::Wrap(ctrl_state);
            listener_guard.get()->OnProgress(&controller);
          }
          // Never dereference listener_guard.get() after OnProgress.
        });
  }

  static void HandlePauseNotify(const std::shared_ptr<DesktopOperation>& op) {
    if (op->is_cancelled_or_shutting_down()) return;
    auto ls = op->listener_weak().lock();
    if (!ls) return;

    auto guard = LifetimeGate<StorageInternal>::TryEnter(op->storage_gate());
    if (!guard) return;

    std::weak_ptr<ListenerState> listener_weak = op->listener_weak();
    std::shared_ptr<ControllerState> ctrl_state = op->controller_state();
    const uint64_t op_id = op->operation_id();

    guard.get()->callback_dispatcher().Post(
        [listener_weak, ctrl_state, op_id]() {
          auto state = listener_weak.lock();
          if (!state) return;
          auto listener_guard = LifetimeGate<Listener>::TryEnter(state->gate);
          if (!listener_guard) return;
          {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->detached ||
                state->attachments.find(op_id) == state->attachments.end()) {
              return;
            }
          }
          Controller controller = ControllerInternal::Wrap(ctrl_state);
          listener_guard.get()->OnPaused(&controller);
          // Never dereference listener_guard.get() after OnPaused.
        });
  }

  static void HandleEvent(const std::shared_ptr<ExecutorState>& exec,
                          ExecutorEvent event) {
    if (!event.op) return;
    switch (event.type) {
      case ExecutorEvent::Type::kStart: {
        std::pair<std::chrono::milliseconds, std::chrono::milliseconds> backoff(
            std::chrono::milliseconds(1000), std::chrono::milliseconds(30000));
        {
          auto guard =
              LifetimeGate<StorageInternal>::TryEnter(event.op->storage_gate());
          if (!guard) return;
          backoff = guard.get()->GetRetryBackoff();
        }
        {
          std::lock_guard<std::mutex> lock(event.op->mutex_);
          event.op->next_backoff_ = backoff.first;
          event.op->max_backoff_ = backoff.second;
          event.op->phase_deadline_ =
              std::chrono::steady_clock::now() +
              std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                  std::chrono::duration<double>(
                      event.op->spec().max_retry_time_seconds));
        }
        BeginAttemptOrAppCheck(exec, event.op);
        break;
      }
      case ExecutorEvent::Type::kAppCheckTokenReady: {
        std::string auth_token;
        bool proceed = false;
        {
          std::lock_guard<std::mutex> lock(event.op->mutex_);
          if (event.op->phase_ ==
                  DesktopOperation::Phase::kWaitingAppCheckToken &&
              event.op->app_check_wait_id_ == event.attempt_id) {
            ++event.op->timer_generation_;
            ++event.op->app_check_wait_id_;
            event.op->pending_app_check_future_.Release();
            event.op->app_check_cb_handle_ = detail::CompletionCallbackHandle();
            auth_token = event.op->pending_auth_token_;
            proceed = true;
          }
        }
        if (proceed) {
          StartHttpAttempt(exec, event.op, auth_token, event.app_check_token);
        }
        break;
      }
      case ExecutorEvent::Type::kAttemptFinished: {
        HandleAttemptFinished(exec, event.op, event.attempt_id,
                              std::move(event.outcome));
        break;
      }
      case ExecutorEvent::Type::kCancel: {
        HandleCancelEvent(exec, event.op);
        break;
      }
      case ExecutorEvent::Type::kPauseNotify: {
        HandlePauseNotify(event.op);
        break;
      }
      case ExecutorEvent::Type::kProgress: {
        HandleProgressEvent(event.op);
        break;
      }
    }
  }

  static void HandleTimer(const std::shared_ptr<ExecutorState>& exec,
                          TimerEntry entry) {
    auto op = entry.op.lock();
    if (!op) return;
    if (entry.kind == TimerEntry::Kind::kRetryBackoff) {
      bool proceed = false;
      {
        std::lock_guard<std::mutex> lock(op->mutex_);
        if (op->phase_ == DesktopOperation::Phase::kWaitingRetry &&
            op->timer_generation_ == entry.generation &&
            !op->is_cancelled_or_shutting_down()) {
          proceed = true;
        }
      }
      if (proceed) {
        BeginAttemptOrAppCheck(exec, op);
      }
    } else if (entry.kind == TimerEntry::Kind::kAppCheckTimeout) {
      Future<std::string> app_check_future;
      detail::CompletionCallbackHandle cb_handle;
      std::string auth_token;
      bool timed_out = false;
      {
        std::lock_guard<std::mutex> lock(op->mutex_);
        if (op->phase_ == DesktopOperation::Phase::kWaitingAppCheckToken &&
            op->timer_generation_ == entry.generation) {
          ++op->timer_generation_;
          ++op->app_check_wait_id_;
          app_check_future = std::move(op->pending_app_check_future_);
          cb_handle = op->app_check_cb_handle_;
          op->app_check_cb_handle_ = detail::CompletionCallbackHandle();
          auth_token = op->pending_auth_token_;
          timed_out = true;
        }
      }
      if (timed_out) {
        if (app_check_future.status() != kFutureStatusInvalid) {
          app_check_future.RemoveOnCompletion(cb_handle);
        }
        StartHttpAttempt(exec, op, auth_token, /*app_check_token=*/"");
      }
    }
  }
};

void DetachListenerOperation(const std::weak_ptr<ListenerState>& listener_weak,
                             uint64_t operation_id) {
  auto ls = listener_weak.lock();
  if (!ls) return;
  std::lock_guard<std::mutex> lock(ls->mutex);
  ls->attachments.erase(operation_id);
}

// RestAttempt

RestAttempt::RestAttempt(std::unique_ptr<rest::Request> request,
                         std::unique_ptr<AttemptResponse> response)
    : request_(std::move(request)), response_(std::move(response)) {}

RestAttempt::~RestAttempt() = default;

bool RestAttempt::Start(const TransportFactory& factory) {
  flatbuffers::unique_ptr<rest::Transport> transport;
  if (factory) {
    transport = factory();
  } else {
    auto* curl_transport = new rest::TransportCurl();
    curl_transport->set_is_async(true);
    transport.reset(curl_transport);
  }
  if (!transport) return false;

  flatbuffers::unique_ptr<rest::Controller> controller;
  transport->Perform(request_.get(), response_.get(), &controller);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    rest_controller_ = std::move(controller);
    transport_ = std::move(transport);
  }
  return true;
}

bool RestAttempt::Pause() {
  std::lock_guard<std::mutex> lock(mutex_);
  return rest_controller_ ? rest_controller_->Pause() : false;
}

bool RestAttempt::Resume() {
  std::lock_guard<std::mutex> lock(mutex_);
  return rest_controller_ ? rest_controller_->Resume() : false;
}

bool RestAttempt::Cancel() {
  std::lock_guard<std::mutex> lock(mutex_);
  return rest_controller_ ? rest_controller_->Cancel() : false;
}

// CallbackDispatcher

CallbackDispatcher::CallbackDispatcher()
    : state_(std::make_shared<DispatcherState>()) {}

CallbackDispatcher::~CallbackDispatcher() { Shutdown(); }

void CallbackDispatcher::Post(std::function<void()> task) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping) return;
    if (!state_->started) {
      state_->started = true;
      thread_ = std::thread(&CallbackDispatcher::RunLoop, state_);
      state_->thread_id = thread_.get_id();
    }
    state_->queue.push_back(std::move(task));
  }
  state_->cv.notify_one();
}

void CallbackDispatcher::Shutdown() {
  std::deque<std::function<void()>> discarded;
  std::thread thread_to_join;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->stopping = true;
    discarded.swap(state_->queue);
    if (thread_.joinable()) {
      if (state_->started && state_->thread_id == std::this_thread::get_id()) {
        // Re-entrant Storage destruction inside OnCompletion/OnProgress: detach
        // so RunLoop unwinds safely through shared_ptr<DispatcherState> and
        // exits immediately upon seeing stopping == true.
        thread_.detach();
      } else {
        thread_to_join = std::move(thread_);
      }
    }
  }
  state_->cv.notify_all();
  discarded.clear();
  if (thread_to_join.joinable()) {
    thread_to_join.join();
  }
}

void CallbackDispatcher::RunLoop(std::shared_ptr<DispatcherState> state) {
  while (true) {
    std::function<void()> task;
    {
      std::unique_lock<std::mutex> lock(state->mutex);
      state->cv.wait(lock,
                     [&] { return state->stopping || !state->queue.empty(); });
      if (state->stopping) break;
      task = std::move(state->queue.front());
      state->queue.pop_front();
    }
    if (task) {
      task();
    }
  }
}

// OperationExecutor

OperationExecutor::OperationExecutor()
    : state_(std::make_shared<ExecutorState>()) {}

OperationExecutor::~OperationExecutor() { Shutdown(); }

void OperationExecutor::Submit(std::shared_ptr<DesktopOperation> op) {
  if (!op) return;
  bool accepted = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->stopping) {
      if (!state_->started) {
        state_->started = true;
        thread_ = std::thread(&OperationExecutor::RunLoop, state_);
      }
      state_->active_ops.emplace(op->operation_id(), op);
      ExecutorEvent ev;
      ev.type = ExecutorEvent::Type::kStart;
      ev.op = op;
      state_->immediate_queue.push_back(std::move(ev));
      accepted = true;
    }
  }
  if (accepted) {
    state_->cv.notify_one();
  } else {
    auto attempt = op->CancelForShutdown();
    attempt.reset();
  }
}

void OperationExecutor::PostEvent(ExecutorEvent event) {
  PostEventToState(state_, std::move(event));
}

void OperationExecutor::Shutdown() {
  std::thread thread_to_join;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->stopping = true;
    if (thread_.joinable()) {
      thread_to_join = std::move(thread_);
    }
  }
  state_->cv.notify_all();
  // Always join OperationExecutor (user callbacks run on CallbackDispatcher,
  // never on OperationExecutor).
  if (thread_to_join.joinable()) {
    thread_to_join.join();
  }

  // Worker thread has exited; drain active_ops and queues exclusively here.
  std::unordered_map<uint64_t, std::shared_ptr<DesktopOperation>> ops_to_drain;
  std::deque<ExecutorEvent> discarded_events;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    ops_to_drain.swap(state_->active_ops);
    discarded_events.swap(state_->immediate_queue);
    while (!state_->retry_heap.empty()) {
      state_->retry_heap.pop();
    }
  }
  discarded_events.clear();

  // Pass 1: Cancel every active RestAttempt in parallel, remove App Check
  // callbacks, invalidate controllers/listeners, and drop StorageFutureHandles
  // while FutureManager is still alive.
  std::vector<std::shared_ptr<RestAttempt>> attempts_to_drain;
  attempts_to_drain.reserve(ops_to_drain.size());
  for (auto& entry : ops_to_drain) {
    auto attempt = entry.second->CancelForShutdown();
    if (attempt) {
      attempts_to_drain.push_back(std::move(attempt));
    }
  }
  // Pass 2: Destroy all RestAttempts (blocking in ~TransportCurl() until
  // CurlThread has completely finished CompleteOperation() on each transfer).
  attempts_to_drain.clear();
  ops_to_drain.clear();
}

void OperationExecutor::RunLoop(std::shared_ptr<ExecutorState> state) {
  while (true) {
    ExecutorEvent event;
    bool has_event = false;
    TimerEntry due_timer;
    bool has_timer = false;

    {
      std::unique_lock<std::mutex> lock(state->mutex);
      while (true) {
        if (state->stopping) break;
        if (!state->immediate_queue.empty()) {
          event = std::move(state->immediate_queue.front());
          state->immediate_queue.pop_front();
          has_event = true;
          break;
        }
        if (!state->retry_heap.empty()) {
          auto now = std::chrono::steady_clock::now();
          if (state->retry_heap.top().due <= now) {
            due_timer = state->retry_heap.top();
            state->retry_heap.pop();
            has_timer = true;
            break;
          }
          state->cv.wait_until(lock, state->retry_heap.top().due);
        } else {
          state->cv.wait(lock);
        }
      }
      if (state->stopping) break;
    }

    if (has_event) {
      ExecutorRuntime::HandleEvent(state, std::move(event));
    } else if (has_timer) {
      ExecutorRuntime::HandleTimer(state, std::move(due_timer));
    }
  }
}

// DesktopOperation

DesktopOperation::DesktopOperation(
    uint64_t operation_id, OperationSpec spec,
    std::shared_ptr<LifetimeGate<StorageInternal>> storage_gate,
    std::weak_ptr<ExecutorState> executor_state,
    std::shared_ptr<ControllerState> controller_state,
    std::weak_ptr<ListenerState> listener_weak,
    ReferenceCountedFutureImpl* future_impl, StorageFutureHandle handle)
    : operation_id_(operation_id),
      spec_(std::move(spec)),
      storage_gate_(std::move(storage_gate)),
      executor_state_(std::move(executor_state)),
      controller_state_(std::move(controller_state)),
      listener_weak_(std::move(listener_weak)),
      future_impl_(future_impl),
      handle_(std::move(handle)) {}

bool DesktopOperation::Pause() {
  auto storage_guard = LifetimeGate<StorageInternal>::TryEnter(storage_gate_);
  if (!storage_guard) return false;

  std::shared_ptr<RestAttempt> attempt;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (in_phase2_ || cancelled_.load(std::memory_order_acquire)) {
      return false;
    }
    if (phase_ == Phase::kPendingStart ||
        phase_ == Phase::kWaitingAppCheckToken ||
        (phase_ == Phase::kInFlight && !active_attempt_)) {
      pending_pause_ = true;
      return true;
    }
    if (phase_ != Phase::kInFlight || paused_ || !active_attempt_) {
      return false;
    }
    attempt = active_attempt_;
  }

  if (!attempt->Pause()) {
    return false;
  }

  bool notify = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (phase_ == Phase::kInFlight && !paused_) {
      paused_ = true;
      notify = true;
    }
  }
  if (notify) {
    if (auto exec = executor_state_.lock()) {
      ExecutorEvent ev;
      ev.type = ExecutorEvent::Type::kPauseNotify;
      ev.op = shared_from_this();
      PostEventToState(exec, std::move(ev));
    }
  }
  return notify;
}

bool DesktopOperation::Resume() {
  auto storage_guard = LifetimeGate<StorageInternal>::TryEnter(storage_gate_);
  if (!storage_guard) return false;

  std::shared_ptr<RestAttempt> attempt;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (in_phase2_ || cancelled_.load(std::memory_order_acquire)) {
      return false;
    }
    if (phase_ == Phase::kPendingStart ||
        phase_ == Phase::kWaitingAppCheckToken ||
        (phase_ == Phase::kInFlight && !active_attempt_)) {
      return std::exchange(pending_pause_, false);
    }
    if (phase_ != Phase::kInFlight || !paused_ || !active_attempt_) {
      return false;
    }
    attempt = active_attempt_;
  }

  if (!attempt->Resume()) {
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (phase_ == Phase::kInFlight) {
      paused_ = false;
    }
  }
  return true;
}

bool DesktopOperation::Cancel() {
  auto storage_guard = LifetimeGate<StorageInternal>::TryEnter(storage_gate_);
  if (!storage_guard) return false;

  std::shared_ptr<RestAttempt> attempt;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (phase_ == Phase::kCancelling || phase_ == Phase::kCompleting ||
        phase_ == Phase::kTerminal) {
      return false;
    }
    cancelled_.store(true, std::memory_order_release);
    phase_ = Phase::kCancelling;
    paused_ = false;
    pending_pause_ = false;
    attempt = active_attempt_;
  }

  if (attempt) {
    attempt->Cancel();
  }
  // Destroy local shared_ptr<RestAttempt> while storage_guard is still held.
  attempt.reset();

  if (auto exec = executor_state_.lock()) {
    ExecutorEvent ev;
    ev.type = ExecutorEvent::Type::kCancel;
    ev.op = shared_from_this();
    PostEventToState(exec, std::move(ev));
  }
  return true;
}

bool DesktopOperation::is_valid_for_controller() const {
  if (storage_gate_->IsShuttingDown()) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  switch (phase_) {
    case Phase::kPendingStart:
    case Phase::kWaitingAppCheckToken:
    case Phase::kInFlight:
    case Phase::kInFlightPhase2:
    case Phase::kWaitingRetry:
      return true;
    case Phase::kCompleting:
      // Keep the controller valid for queued non-cancelled OnProgress events
      // until CallbackDispatcher executes MarkControllerFinished() right before
      // Future completion.
      return !cancelled_.load(std::memory_order_acquire);
    case Phase::kCancelling:
    case Phase::kTerminal:
      return false;
  }
  return false;
}

bool DesktopOperation::is_paused() const {
  if (storage_gate_->IsShuttingDown()) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  if (in_phase2_) return false;
  if (phase_ == Phase::kPendingStart ||
      phase_ == Phase::kWaitingAppCheckToken ||
      (phase_ == Phase::kInFlight && !active_attempt_)) {
    return pending_pause_;
  }
  if (phase_ == Phase::kInFlight) {
    return paused_;
  }
  return false;
}

void DesktopOperation::OnTransferProgress(int64_t bytes_transferred,
                                          int64_t total_byte_count,
                                          bool report_progress) {
  if (!report_progress) return;
  if (bytes_transferred >= 0) {
    bytes_transferred_.store(bytes_transferred, std::memory_order_relaxed);
  }
  if (total_byte_count >= 0) {
    total_byte_count_.store(total_byte_count, std::memory_order_relaxed);
  }
  if (!progress_notification_pending_.exchange(true,
                                               std::memory_order_acq_rel)) {
    if (auto exec = executor_state_.lock()) {
      ExecutorEvent ev;
      ev.type = ExecutorEvent::Type::kProgress;
      ev.op = shared_from_this();
      PostEventToState(exec, std::move(ev));
    }
  }
}

void DesktopOperation::PostAttemptFinished(uint64_t attempt_id,
                                           AttemptOutcome outcome) {
  if (auto exec = executor_state_.lock()) {
    ExecutorEvent ev;
    ev.type = ExecutorEvent::Type::kAttemptFinished;
    ev.op = shared_from_this();
    ev.attempt_id = attempt_id;
    ev.outcome = std::move(outcome);
    PostEventToState(exec, std::move(ev));
  }
}

void DesktopOperation::MarkControllerFinished(bool clear_operation) {
  if (!controller_state_) return;
  const int64_t final_bytes = bytes_transferred();
  const int64_t final_total = total_byte_count();
  std::lock_guard<std::mutex> lock(controller_state_->mutex);
  controller_state_->cached_bytes_transferred = final_bytes;
  if (final_total >= 0) {
    controller_state_->cached_total_byte_count = final_total;
  }
  controller_state_->valid = false;
  controller_state_->paused = false;
  if (clear_operation) {
    controller_state_->operation.reset();
  }
}

void DesktopOperation::ExtractFutureForCompletion(
    ReferenceCountedFutureImpl** future_impl_out,
    StorageFutureHandle* handle_out) {
  std::lock_guard<std::mutex> lock(mutex_);
  phase_ = Phase::kTerminal;
  *future_impl_out = future_impl_;
  future_impl_ = nullptr;
  *handle_out = std::exchange(handle_, std::monostate{});
}

std::shared_ptr<RestAttempt> DesktopOperation::CancelForShutdown() {
  std::shared_ptr<RestAttempt> attempt;
  Future<std::string> app_check_future;
  detail::CompletionCallbackHandle cb_handle;
  bool remove_app_check = false;
  StorageFutureHandle local_handle;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_.store(true, std::memory_order_release);
    phase_ = Phase::kTerminal;
    paused_ = false;
    pending_pause_ = false;
    ++timer_generation_;
    ++app_check_wait_id_;
    attempt = std::move(active_attempt_);
    if (pending_app_check_future_.status() != kFutureStatusInvalid) {
      app_check_future = std::move(pending_app_check_future_);
      cb_handle = app_check_cb_handle_;
      app_check_cb_handle_ = detail::CompletionCallbackHandle();
      remove_app_check = true;
    }
    future_impl_ = nullptr;
    local_handle = std::exchange(handle_, std::monostate{});
  }

  if (remove_app_check) {
    app_check_future.RemoveOnCompletion(cb_handle);
  }
  MarkControllerFinished(/*clear_operation=*/true);
  DetachListenerOperation(listener_weak_, operation_id_);
  if (attempt) {
    attempt->Cancel();
  }
  // Destroy local_handle outside mutex_ while FutureManager is still alive,
  // without completing the future or invoking user callbacks.
  local_handle = std::monostate{};
  return attempt;
}

}  // namespace internal
}  // namespace storage
}  // namespace firebase
