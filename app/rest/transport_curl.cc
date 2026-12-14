/*
 * Copyright 2017 Google LLC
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

#include "app/rest/transport_curl.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "app/rest/completion_dispatcher.h"
#include "app/rest/controller_curl.h"
#include "app/rest/curl/curl_handles.h"
#include "app/rest/curl/tls_policy.h"
#include "app/rest/util.h"
#include "app/src/assert.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/log.h"
#include "app/src/no_destructor.h"
#include "curl/curl.h"

#if FIREBASE_PLATFORM_WINDOWS
#if defined(_MSC_VER)
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "secur32.lib")
#pragma comment(lib, "ws2_32.lib")
#endif  // defined(_MSC_VER)
#endif  // FIREBASE_PLATFORM_WINDOWS

namespace firebase {
namespace rest {
namespace internal {

namespace {

constexpr int kIdlePollTimeoutMs = 1000;
constexpr int kPollIntervalWhenWakeupFailedMs = 33;
constexpr int kPollFailureBackoffMs = 100;

enum class TransferOutcome {
  kSucceeded,
  kCanceled,
  kTimedOut,
  kSetupFailed,
};

enum RequestedAction {
  kRequestedActionPerform,
  kRequestedActionCancel,
  kRequestedActionPause,
  kRequestedActionResume,
};

uint64_t NextTransferId() {
  static std::atomic<uint64_t> next_id{1};
  uint64_t id = next_id.fetch_add(1, std::memory_order_relaxed);
  if (id == 0) {
    id = next_id.fetch_add(1, std::memory_order_relaxed);
  }
  return id;
}

void ApplyTransferCompletion(Request* request, Response* response,
                             TransferOutcome outcome, int curl_error_code) {
  if (curl_error_code != 0) {
    response->set_sdk_error_code(curl_error_code);
  }
  switch (outcome) {
    case TransferOutcome::kCanceled:
      response->set_status(util::HttpNoContent);
      request->MarkFailed();
      response->MarkFailed();
      break;
    case TransferOutcome::kTimedOut:
      response->set_status(util::HttpRequestTimeout);
      request->MarkFailed();
      response->MarkFailed();
      break;
    case TransferOutcome::kSetupFailed:
      // Leave response->status() at util::HttpInvalid with sdk_error_code
      // preserved so callers distinguish setup failures from cancellation.
      request->MarkFailed();
      response->MarkFailed();
      break;
    case TransferOutcome::kSucceeded:
      request->MarkCompleted();
      response->MarkCompleted();
      break;
  }
}

// Called when curl has received a header from the server.
size_t CurlHeaderCallback(char* buffer, size_t size, size_t nitems,
                          void* userdata) {
  FIREBASE_ASSERT_RETURN(0, userdata != nullptr);
  Response* response = static_cast<Response*>(userdata);
  // Size is always 1, see https://curl.haxx.se/mail/lib-2010-12/0123.html.
  if (response->ProcessHeader(buffer, size * nitems)) {
    return size * nitems;
  }
  return 0;
}

// Called when curl has received body data from the server.
size_t CurlWriteCallback(char* buffer, size_t size, size_t nmemb,
                         void* userdata) {
  FIREBASE_ASSERT_RETURN(0, userdata != nullptr);
  Response* response = static_cast<Response*>(userdata);
  // Size is always 1, see https://curl.haxx.se/mail/lib-2010-12/0123.html.
  if (response->ProcessBody(buffer, size * nmemb)) {
    return size * nmemb;
  }
  return 0;
}

// Called when curl is ready to send body data to the server.
size_t CurlReadCallback(char* buffer, size_t size, size_t nitems,
                        void* userdata) {
  FIREBASE_ASSERT_RETURN(0, userdata != nullptr);
  Request* request = reinterpret_cast<Request*>(userdata);
  bool abort = false;
  size_t data_read = request->ReadBody(buffer, size * nitems, &abort);
  return abort ? CURL_READFUNC_ABORT : data_read;
}

struct SyncTransferLatch {
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  TransferOutcome outcome = TransferOutcome::kSucceeded;
  int curl_error_code = 0;

  void Signal(TransferOutcome result, int err_code) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      outcome = result;
      curl_error_code = err_code;
      done = true;
    }
    cv.notify_one();
  }

  void Wait() {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [this]() { return done; });
  }
};

}  // namespace

struct CurlGlobalGuard {
  CurlGlobalGuard() { curl::AcquireCurlGlobal(); }
  ~CurlGlobalGuard() { curl::ReleaseCurlGlobal(); }
};

class TransferTracker {
 public:
  void OnCurlTransferStarted() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++active_curl_transfers_;
  }

  void SignalCurlTransferComplete() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (active_curl_transfers_ > 0) {
      --active_curl_transfers_;
    }
    if (active_curl_transfers_ == 0) {
      cv_.notify_all();
    }
  }

  // Atomically checks whether TransportCurl is still alive and marks a
  // completion callback active on `tid`. Returns false if ~TransportCurl() has
  // already marked this tracker destroyed.
  bool TryBeginCompletion(std::thread::id tid) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroyed_) {
      return false;
    }
    ++active_completions_;
    completion_tid_ = tid;
    return true;
  }

  void EndCompletion() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (active_completions_ > 0) {
      --active_completions_;
    }
    if (active_completions_ == 0) {
      completion_tid_ = std::thread::id();
      cv_.notify_all();
    }
  }

  // Marks this TransportCurl destroyed so unstarted queued completions skip
  // safely, and waits until CurlThread I/O and any completion already running
  // on another thread have finished. Does not self-deadlock if called
  // re-entrantly from inside the completion callback on `completion_tid_`.
  void MarkDestroyedAndWaitForIdle() {
    const std::thread::id self_tid = std::this_thread::get_id();
    std::unique_lock<std::mutex> lock(mutex_);
    destroyed_ = true;
    cv_.wait(lock, [this, self_tid]() {
      return active_curl_transfers_ == 0 &&
             (active_completions_ == 0 || completion_tid_ == self_tid);
    });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  int active_curl_transfers_ = 0;
  int active_completions_ = 0;
  bool destroyed_ = false;
  std::thread::id completion_tid_;
};

namespace {

void RunTrackedCompletion(const std::shared_ptr<TransferTracker>& tracker,
                          Request* request, Response* response,
                          TransferOutcome outcome, int curl_error_code) {
  if (!tracker->TryBeginCompletion(std::this_thread::get_id())) {
    return;
  }
  ApplyTransferCompletion(request, response, outcome, curl_error_code);
  tracker->EndCompletion();
}

struct TransportCurlActionData {
  RequestedAction action = kRequestedActionPerform;
  uint64_t transfer_id = 0;
  CURL* curl = nullptr;
  Request* request = nullptr;
  Response* response = nullptr;
  bool is_async = false;
  std::shared_ptr<ControllerState> controller_state;
  std::shared_ptr<TransferTracker> tracker;
  std::shared_ptr<SyncTransferLatch> sync_latch;

  static TransportCurlActionData Perform(
      uint64_t transfer_id, CURL* curl, Request* request, Response* response,
      bool is_async, std::shared_ptr<ControllerState> controller_state,
      std::shared_ptr<TransferTracker> tracker,
      std::shared_ptr<SyncTransferLatch> sync_latch) {
    TransportCurlActionData data;
    data.action = kRequestedActionPerform;
    data.transfer_id = transfer_id;
    data.curl = curl;
    data.request = request;
    data.response = response;
    data.is_async = is_async;
    data.controller_state = std::move(controller_state);
    data.tracker = std::move(tracker);
    data.sync_latch = std::move(sync_latch);
    return data;
  }

  static TransportCurlActionData Control(RequestedAction action,
                                         uint64_t transfer_id) {
    TransportCurlActionData data;
    data.action = action;
    data.transfer_id = transfer_id;
    return data;
  }
};

// Owns per-transfer curl configuration and headers exclusively on CurlThread.
class BackgroundTransportCurl {
 public:
  BackgroundTransportCurl(uint64_t transfer_id, CURLM* curl_multi, CURL* curl,
                          Request* request, Response* response, bool is_async,
                          std::shared_ptr<ControllerState> controller_state,
                          std::shared_ptr<TransferTracker> tracker,
                          std::shared_ptr<SyncTransferLatch> sync_latch)
      : transfer_id_(transfer_id),
        curl_multi_(curl_multi),
        curl_(curl),
        request_(request),
        response_(response),
        is_async_(is_async),
        controller_state_(std::move(controller_state)),
        tracker_(std::move(tracker)),
        sync_latch_(std::move(sync_latch)) {
    assert(curl_multi_ != nullptr);
    assert(curl_ != nullptr);
    err_buf_[0] = '\0';
  }

  ~BackgroundTransportCurl() { CleanupCurlResources(); }

  BackgroundTransportCurl(const BackgroundTransportCurl&) = delete;
  BackgroundTransportCurl& operator=(const BackgroundTransportCurl&) = delete;

  bool PerformBackground();
  void CleanupCurlResources();

  uint64_t transfer_id() const { return transfer_id_; }
  CURL* curl() const { return curl_; }
  CURLcode err_code() const { return err_code_; }
  Request* request() const { return request_; }
  Response* response() const { return response_; }
  bool is_async() const { return is_async_; }
  const std::shared_ptr<ControllerState>& controller_state() const {
    return controller_state_;
  }
  std::shared_ptr<TransferTracker> take_tracker() {
    return std::move(tracker_);
  }
  std::shared_ptr<SyncTransferLatch> take_sync_latch() {
    return std::move(sync_latch_);
  }

 private:
  void CheckOk(CURLcode code, const char* msg);

  uint64_t transfer_id_;
  CURLM* curl_multi_;
  CURL* curl_;
  char err_buf_[CURL_ERROR_SIZE];
  CURLcode err_code_ = CURLE_OK;
  curl_slist* request_header_ = nullptr;
  Request* request_;
  Response* response_;
  bool is_async_;
  bool added_to_multi_ = false;
  std::shared_ptr<ControllerState> controller_state_;
  std::shared_ptr<TransferTracker> tracker_;
  std::shared_ptr<SyncTransferLatch> sync_latch_;
};

void BackgroundTransportCurl::CheckOk(CURLcode code, const char* msg) {
  if (code == CURLE_OK) {
    return;
  }
  LogError("failed to %s with error code (%d) %s", msg, code, err_buf_);
  if (err_code_ == CURLE_OK) {
    // Keep the first error code since later errors are often cascading.
    err_code_ = code;
  }
}

void BackgroundTransportCurl::CleanupCurlResources() {
  if (added_to_multi_) {
    curl_multi_remove_handle(curl_multi_, curl_);
    added_to_multi_ = false;
  }
  if (curl_ != nullptr) {
    // Reset options so no pointers to err_buf_, request_header_, request_, or
    // response_ linger on the reused easy handle; keeps connection/DNS cache.
    curl_easy_reset(curl_);
    curl_ = nullptr;
  }
  if (request_header_ != nullptr) {
    curl_slist_free_all(request_header_);
    request_header_ = nullptr;
  }
  if (controller_state_) {
    controller_state_->is_paused.store(false, std::memory_order_release);
    controller_state_->transferring.store(false, std::memory_order_release);
  }
}

bool BackgroundTransportCurl::PerformBackground() {
  curl_easy_reset(curl_);
  err_buf_[0] = '\0';
  err_code_ = CURLE_OK;

  RequestOptions& options = request_->options();
  // Set the error buffer before all other curl_easy_setopt calls since
  // CheckOk() logs err_buf_.
  CheckOk(curl_easy_setopt(curl_, CURLOPT_ERRORBUFFER, err_buf_),
          "set error buffer");

  // Ensure that we are only accepting HTTP(S) traffic.
  CheckOk(curl_easy_setopt(curl_, CURLOPT_PROTOCOLS_STR, "http,https"),
          "set valid protocols");

  // Peer/hostname verification, TLS 1.2 minimum, and OS trust store selection
  // are centralized in app/rest/curl/tls_policy.h.
  CheckOk(curl::ApplyTlsPolicy(curl_), "apply TLS policy");

  // Set callback functions.
  CheckOk(curl_easy_setopt(curl_, CURLOPT_HEADERFUNCTION, CurlHeaderCallback),
          "set http header callback");
  CheckOk(curl_easy_setopt(curl_, CURLOPT_HEADERDATA, response_),
          "set http header callback data");
  CheckOk(curl_easy_setopt(curl_, CURLOPT_WRITEFUNCTION, CurlWriteCallback),
          "set http body write callback");
  CheckOk(curl_easy_setopt(curl_, CURLOPT_WRITEDATA, response_),
          "set http body write callback data");
  CheckOk(curl_easy_setopt(curl_, CURLOPT_READFUNCTION, CurlReadCallback),
          "set http body read callback");
  CheckOk(curl_easy_setopt(curl_, CURLOPT_READDATA, request_),
          "set http body read callback data");
  CheckOk(curl_easy_setopt(curl_, CURLOPT_TIMEOUT_MS,
                           static_cast<long>(options.timeout_ms)),  // NOLINT
          "set http timeout milliseconds");

  // Force HTTP/1.1 even when linked against a libcurl build that defaults to
  // HTTP/2: Response::ProcessHeader() parses status lines with
  // "HTTP/%*d.%*d %d", and streaming POST uploads rely on HTTP/1.1 chunked
  // transfer encoding.
  CheckOk(curl_easy_setopt(curl_, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1),
          "set http version to http1");

  // Set VERBOSE for debug; does not affect the HTTP connection.
  if (options.verbose) {
    curl_easy_setopt(curl_, CURLOPT_VERBOSE, 1L);
  }

  if (request_header_ != nullptr) {
    curl_slist_free_all(request_header_);
    request_header_ = nullptr;
  }

  for (const auto& pair : options.header) {
    std::string header;
    header.reserve(pair.first.size() + pair.second.size() + 1);
    header.append(pair.first);
    header.append(1, util::kHttpHeaderSeparator);
    header.append(pair.second);
    request_header_ = curl_slist_append(request_header_, header.c_str());
  }

  std::string method = util::ToUpper(options.method);
  if (method == util::kPost && options.stream_post_fields) {
    size_t transfer_size = request_->GetPostFieldsSize();
    if (transfer_size == ~static_cast<size_t>(0)) {
      request_header_ =
          curl_slist_append(request_header_, "Transfer-Encoding: chunked");
    } else {
      CheckOk(curl_easy_setopt(curl_, CURLOPT_POSTFIELDSIZE_LARGE,
                               static_cast<curl_off_t>(transfer_size)),
              "set http stream post field size");
      if (controller_state_) {
        controller_state_->UpdateTransferSize(
            static_cast<int64_t>(transfer_size));
      }
    }
  }

  if (request_header_ != nullptr) {
    CheckOk(curl_easy_setopt(curl_, CURLOPT_HTTPHEADER, request_header_),
            "set http header");
  }

  CheckOk(curl_easy_setopt(curl_, CURLOPT_PRIVATE, this),
          "set private pointer");
  CheckOk(curl_easy_setopt(curl_, CURLOPT_URL, options.url.c_str()),
          "set http url");

  if (method == util::kGet) {
    CheckOk(curl_easy_setopt(curl_, CURLOPT_HTTPGET, 1L), "set http method");
  } else if (method == util::kPost) {
    CheckOk(curl_easy_setopt(curl_, CURLOPT_POST, 1L), "set http method");
  } else {
    CheckOk(curl_easy_setopt(curl_, CURLOPT_CUSTOMREQUEST, method.c_str()),
            "set http method");
  }

  // If streaming is disabled, copy post fields into a string to upload in a
  // single chunk.
  std::string post_fields_temp;
  if (!options.stream_post_fields &&
      request_->ReadBodyIntoString(&post_fields_temp)) {
    options.post_fields = std::move(post_fields_temp);
    CheckOk(
        curl_easy_setopt(curl_, CURLOPT_POSTFIELDSIZE_LARGE,
                         static_cast<curl_off_t>(options.post_fields.size())),
        "set http post field size");
    CheckOk(curl_easy_setopt(curl_, CURLOPT_POSTFIELDS,
                             options.post_fields.c_str()),
            "set http post fields");
    if (controller_state_) {
      controller_state_->UpdateTransferSize(
          static_cast<int64_t>(options.post_fields.size()));
    }
  }

  if (err_code_ != CURLE_OK) {
    return false;
  }

  CURLMcode multi_code = curl_multi_add_handle(curl_multi_, curl_);
  if (multi_code != CURLM_OK) {
    LogError("failed to add curl handle to multi (%d): %s",
             static_cast<int>(multi_code), curl_multi_strerror(multi_code));
    return false;
  }
  added_to_multi_ = true;
  return true;
}

void UpdateTransferProgress(BackgroundTransportCurl* bg) {
  const std::shared_ptr<ControllerState>& state = bg->controller_state();
  if (!state) {
    return;
  }
  CURLINFO size_getter;
  CURLINFO transferred_getter;
  switch (state->direction) {
    case kTransferDirectionUpload:
      size_getter = CURLINFO_CONTENT_LENGTH_UPLOAD_T;
      transferred_getter = CURLINFO_SIZE_UPLOAD_T;
      static_assert((CURLINFO_CONTENT_LENGTH_UPLOAD_T & CURLINFO_TYPEMASK) ==
                        CURLINFO_OFF_T,
                    "Unexpected transfer_size type");
      static_assert(
          (CURLINFO_SIZE_UPLOAD_T & CURLINFO_TYPEMASK) == CURLINFO_OFF_T,
          "Unexpected bytes_transferred type");
      break;
    case kTransferDirectionDownload:
      size_getter = CURLINFO_CONTENT_LENGTH_DOWNLOAD_T;
      transferred_getter = CURLINFO_SIZE_DOWNLOAD_T;
      static_assert((CURLINFO_CONTENT_LENGTH_DOWNLOAD_T & CURLINFO_TYPEMASK) ==
                        CURLINFO_OFF_T,
                    "Unexpected transfer_size type");
      static_assert(
          (CURLINFO_SIZE_DOWNLOAD_T & CURLINFO_TYPEMASK) == CURLINFO_OFF_T,
          "Unexpected bytes_transferred type");
      break;
  }

  curl_off_t value = 0;
  if (curl_easy_getinfo(bg->curl(), size_getter, &value) == CURLE_OK) {
    state->UpdateTransferSize(static_cast<int64_t>(value));
  }
  value = 0;
  if (curl_easy_getinfo(bg->curl(), transferred_getter, &value) == CURLE_OK) {
    state->UpdateBytesTransferred(static_cast<int64_t>(value));
  }
}

}  // namespace

// Dedicated single libcurl I/O thread. Never invokes MarkCompleted(),
// MarkFailed(), or user callbacks; dispatches async completions onto
// CompletionDispatcher and signals SyncTransferLatch for sync transfers.
class CurlThread {
 public:
  explicit CurlThread(CompletionDispatcher* dispatcher);
  ~CurlThread();

  CurlThread(const CurlThread&) = delete;
  CurlThread& operator=(const CurlThread&) = delete;

  bool IsInitialized() const { return curl_multi_ != nullptr; }

  void ScheduleAction(TransportCurlActionData action_data);
  void CancelRequest(uint64_t transfer_id);

 private:
  void WakeUp();
  void ProcessRequests();
  void FinishTransfer(std::unique_ptr<BackgroundTransportCurl> bg,
                      TransferOutcome outcome, int curl_error_code);
  void DispatchCompletion(Request* request, Response* response, bool is_async,
                          std::shared_ptr<TransferTracker> tracker,
                          std::shared_ptr<SyncTransferLatch> sync_latch,
                          TransferOutcome outcome, int curl_error_code);

  CompletionDispatcher* dispatcher_;
  // Declared before background_thread_ so ~CurlThread() joins
  // background_thread_ before curl_multi_cleanup().
  curl::UniqueMulti curl_multi_;
  std::mutex mutex_;
  std::deque<TransportCurlActionData> action_data_queue_;
  bool quit_requested_ = false;
  std::atomic<bool> wakeup_failed_{false};
  // Private to CurlThread once background_thread_ starts.
  std::unordered_map<uint64_t, std::unique_ptr<BackgroundTransportCurl>>
      active_transfers_;
  std::thread background_thread_;
};

CurlThread::CurlThread(CompletionDispatcher* dispatcher)
    : dispatcher_(dispatcher) {
  curl_multi_.reset(curl_multi_init());
  if (!curl_multi_) {
    LogError("curl_multi_init() failed; REST transfers will fail");
    return;
  }
  background_thread_ = std::thread(&CurlThread::ProcessRequests, this);
}

CurlThread::~CurlThread() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    quit_requested_ = true;
  }
  WakeUp();
  if (background_thread_.joinable()) {
    background_thread_.join();
  }
}

void CurlThread::WakeUp() {
  if (!curl_multi_) {
    return;
  }
  CURLMcode code = curl_multi_wakeup(curl_multi_.get());
  if (code != CURLM_OK) {
    wakeup_failed_.store(true, std::memory_order_relaxed);
  }
}

void CurlThread::ScheduleAction(TransportCurlActionData action_data) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    action_data_queue_.push_back(std::move(action_data));
  }
  WakeUp();
}

void CurlThread::CancelRequest(uint64_t transfer_id) {
  bool found_queued_perform = false;
  TransportCurlActionData canceled_perform;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = action_data_queue_.begin();
    while (it != action_data_queue_.end()) {
      if (it->transfer_id != transfer_id) {
        ++it;
        continue;
      }
      if (it->action == kRequestedActionPerform && !found_queued_perform) {
        canceled_perform = std::move(*it);
        found_queued_perform = true;
        it = action_data_queue_.erase(it);
      } else if (it->action == kRequestedActionPause ||
                 it->action == kRequestedActionResume ||
                 it->action == kRequestedActionCancel) {
        it = action_data_queue_.erase(it);
      } else {
        ++it;
      }
    }
    if (!found_queued_perform) {
      action_data_queue_.push_back(TransportCurlActionData::Control(
          kRequestedActionCancel, transfer_id));
    }
  }

  if (found_queued_perform) {
    if (canceled_perform.controller_state) {
      canceled_perform.controller_state->is_paused.store(
          false, std::memory_order_release);
      canceled_perform.controller_state->transferring.store(
          false, std::memory_order_release);
    }
    DispatchCompletion(
        canceled_perform.request, canceled_perform.response,
        canceled_perform.is_async, std::move(canceled_perform.tracker),
        std::move(canceled_perform.sync_latch), TransferOutcome::kCanceled, 0);
  } else {
    WakeUp();
  }
}

void CurlThread::DispatchCompletion(
    Request* request, Response* response, bool is_async,
    std::shared_ptr<TransferTracker> tracker,
    std::shared_ptr<SyncTransferLatch> sync_latch, TransferOutcome outcome,
    int curl_error_code) {
  if (!is_async) {
    sync_latch->Signal(outcome, curl_error_code);
    return;
  }

  tracker->SignalCurlTransferComplete();
  // Capture only TransferTracker (never CurlRuntime) so CompletionDispatcher
  // closures do not pin CurlRuntime during CleanupTransportCurl().
  auto task = [tracker, request, response, outcome, curl_error_code]() {
    RunTrackedCompletion(tracker, request, response, outcome, curl_error_code);
  };
  if (!dispatcher_->Enqueue(std::move(task))) {
    RunTrackedCompletion(tracker, request, response, outcome, curl_error_code);
  }
}

void CurlThread::FinishTransfer(std::unique_ptr<BackgroundTransportCurl> bg,
                                TransferOutcome outcome, int curl_error_code) {
  bg->CleanupCurlResources();
  Request* request = bg->request();
  Response* response = bg->response();
  const bool is_async = bg->is_async();
  std::shared_ptr<TransferTracker> tracker = bg->take_tracker();
  std::shared_ptr<SyncTransferLatch> sync_latch = bg->take_sync_latch();
  bg.reset();
  DispatchCompletion(request, response, is_async, std::move(tracker),
                     std::move(sync_latch), outcome, curl_error_code);
}

void CurlThread::ProcessRequests() {
  while (true) {
    std::vector<TransportCurlActionData> batch;
    bool quit = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      quit = quit_requested_;
      batch.reserve(action_data_queue_.size());
      while (!action_data_queue_.empty()) {
        batch.push_back(std::move(action_data_queue_.front()));
        action_data_queue_.pop_front();
      }
    }

    for (TransportCurlActionData& action : batch) {
      if (quit) {
        if (action.action == kRequestedActionPerform) {
          if (action.controller_state) {
            action.controller_state->is_paused.store(false,
                                                     std::memory_order_release);
            action.controller_state->transferring.store(
                false, std::memory_order_release);
          }
          DispatchCompletion(action.request, action.response, action.is_async,
                             std::move(action.tracker),
                             std::move(action.sync_latch),
                             TransferOutcome::kCanceled, 0);
        }
        continue;
      }

      switch (action.action) {
        case kRequestedActionPerform: {
          auto bg = std::make_unique<BackgroundTransportCurl>(
              action.transfer_id, curl_multi_.get(), action.curl,
              action.request, action.response, action.is_async,
              std::move(action.controller_state), std::move(action.tracker),
              std::move(action.sync_latch));
          if (bg->PerformBackground()) {
            active_transfers_.emplace(action.transfer_id, std::move(bg));
          } else {
            int err_code = (bg->err_code() != CURLE_OK)
                               ? static_cast<int>(bg->err_code())
                               : static_cast<int>(CURLE_FAILED_INIT);
            FinishTransfer(std::move(bg), TransferOutcome::kSetupFailed,
                           err_code);
          }
          break;
        }
        case kRequestedActionCancel: {
          auto it = active_transfers_.find(action.transfer_id);
          if (it != active_transfers_.end()) {
            std::unique_ptr<BackgroundTransportCurl> bg = std::move(it->second);
            active_transfers_.erase(it);
            FinishTransfer(std::move(bg), TransferOutcome::kCanceled, 0);
          }
          break;
        }
        case kRequestedActionPause: {
          auto it = active_transfers_.find(action.transfer_id);
          if (it != active_transfers_.end()) {
            curl_easy_pause(it->second->curl(), CURLPAUSE_ALL);
          }
          break;
        }
        case kRequestedActionResume: {
          auto it = active_transfers_.find(action.transfer_id);
          if (it != active_transfers_.end()) {
            curl_easy_pause(it->second->curl(), CURLPAUSE_CONT);
          }
          break;
        }
      }
    }

    if (quit) {
      std::vector<std::unique_ptr<BackgroundTransportCurl>> remaining;
      remaining.reserve(active_transfers_.size());
      for (auto& entry : active_transfers_) {
        remaining.push_back(std::move(entry.second));
      }
      active_transfers_.clear();
      for (auto& bg : remaining) {
        FinishTransfer(std::move(bg), TransferOutcome::kCanceled, 0);
      }
      std::lock_guard<std::mutex> lock(mutex_);
      if (action_data_queue_.empty()) {
        break;
      }
      continue;
    }

    for (const auto& entry : active_transfers_) {
      UpdateTransferProgress(entry.second.get());
    }

    if (!active_transfers_.empty()) {
      int running_handles = 0;
      curl_multi_perform(curl_multi_.get(), &running_handles);

      int message_count = 0;
      CURLMsg* message = nullptr;
      while (
          (message = curl_multi_info_read(curl_multi_.get(), &message_count))) {
        if (message->msg != CURLMSG_DONE) {
          continue;
        }
        CURL* handle = message->easy_handle;
        CURLcode result = message->data.result;
        char* private_ptr = nullptr;
        curl_easy_getinfo(handle, CURLINFO_PRIVATE, &private_ptr);
        auto* raw_bg = reinterpret_cast<BackgroundTransportCurl*>(private_ptr);
        if (raw_bg == nullptr) {
          curl_multi_remove_handle(curl_multi_.get(), handle);
          continue;
        }
        auto it = active_transfers_.find(raw_bg->transfer_id());
        if (it == active_transfers_.end()) {
          curl_multi_remove_handle(curl_multi_.get(), handle);
          continue;
        }
        std::unique_ptr<BackgroundTransportCurl> bg = std::move(it->second);
        active_transfers_.erase(it);

        UpdateTransferProgress(bg.get());

        TransferOutcome outcome = (result == CURLE_OPERATION_TIMEDOUT)
                                      ? TransferOutcome::kTimedOut
                                      : TransferOutcome::kSucceeded;
        int err_code = (result != CURLE_OK) ? static_cast<int>(result) : 0;
        FinishTransfer(std::move(bg), outcome, err_code);
      }
    }

    int poll_timeout_ms = wakeup_failed_.load(std::memory_order_relaxed)
                              ? kPollIntervalWhenWakeupFailedMs
                              : kIdlePollTimeoutMs;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!action_data_queue_.empty() || quit_requested_) {
        poll_timeout_ms = 0;
      }
    }
    if (poll_timeout_ms == 0) {
      continue;
    }

    CURLMcode poll_code = curl_multi_poll(curl_multi_.get(), nullptr, 0,
                                          poll_timeout_ms, nullptr);
    if (poll_code != CURLM_OK) {
      LogDebug("curl_multi_poll failed (%d): %s", static_cast<int>(poll_code),
               curl_multi_strerror(poll_code));
      std::this_thread::sleep_for(
          std::chrono::milliseconds(kPollFailureBackoffMs));
    }
  }
}

class CurlRuntime {
 public:
  CurlRuntime()
      : curl_global_guard_(std::make_shared<CurlGlobalGuard>()),
        completion_dispatcher_(curl_global_guard_),
        curl_thread_(std::make_unique<CurlThread>(&completion_dispatcher_)) {}

  CurlThread* curl_thread() { return curl_thread_.get(); }
  CompletionDispatcher* completion_dispatcher() {
    return &completion_dispatcher_;
  }

 private:
  // Reverse destruction order:
  // 1. curl_thread_ joins so no new I/O completions are enqueued.
  // 2. completion_dispatcher_ drains and joins (or drains and self-detaches).
  // 3. curl_global_guard_ drops (also held by CompletionDispatcher::State
  //    until WorkerLoop() exits).
  std::shared_ptr<CurlGlobalGuard> curl_global_guard_;
  CompletionDispatcher completion_dispatcher_;
  std::unique_ptr<CurlThread> curl_thread_;
};

namespace {

struct RuntimeRegistry {
  std::mutex mutex;
  int ref_count = 0;
  std::shared_ptr<CurlRuntime> runtime;
};

RuntimeRegistry& GetRuntimeRegistry() {
  static firebase::internal::NoDestructor<RuntimeRegistry> registry;
  return *registry;
}

std::shared_ptr<CurlRuntime> AcquireRuntimeForTransport() {
  {
    RuntimeRegistry& reg = GetRuntimeRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    if (reg.runtime != nullptr) {
      return reg.runtime;
    }
  }
  return std::make_shared<CurlRuntime>();
}

}  // namespace

bool EnqueueCompletionTask(std::function<void()> task) {
  std::shared_ptr<CurlRuntime> runtime;
  {
    RuntimeRegistry& reg = GetRuntimeRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    runtime = reg.runtime;
  }
  if (!runtime) {
    return false;
  }
  return runtime->completion_dispatcher()->Enqueue(std::move(task));
}

PumpResult PumpCompletionIfOnWorkerThread(std::chrono::milliseconds timeout) {
  std::shared_ptr<CurlRuntime> runtime;
  {
    RuntimeRegistry& reg = GetRuntimeRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    runtime = reg.runtime;
  }
  if (!runtime) {
    return PumpResult::kNotOnWorkerThread;
  }
  return runtime->completion_dispatcher()->TryPumpIfOnWorkerThread(timeout);
}

}  // namespace internal

void InitTransportCurl() {
  internal::RuntimeRegistry& reg = internal::GetRuntimeRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  if (reg.ref_count == 0) {
    assert(reg.runtime == nullptr);
    reg.runtime = std::make_shared<internal::CurlRuntime>();
  }
  ++reg.ref_count;
}

void CleanupTransportCurl() {
  std::shared_ptr<internal::CurlRuntime> runtime_to_destroy;
  {
    internal::RuntimeRegistry& reg = internal::GetRuntimeRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    assert(reg.ref_count > 0);
    --reg.ref_count;
    if (reg.ref_count == 0) {
      runtime_to_destroy = std::move(reg.runtime);
    }
  }
  // Tear down CurlRuntime strictly outside RuntimeRegistry::mutex so draining
  // callbacks can safely call InitTransportCurl()/CleanupTransportCurl().
  runtime_to_destroy.reset();
}

TransportCurl::TransportCurl()
    : runtime_(internal::AcquireRuntimeForTransport()),
      tracker_(std::make_shared<internal::TransferTracker>()),
      curl_(util::CreateCurlPtr()),
      is_async_(false) {
  assert(curl_ != nullptr);
}

TransportCurl::~TransportCurl() {
  tracker_->MarkDestroyedAndWaitForIdle();
  util::DestroyCurlPtr(curl_);
  curl_ = nullptr;
}

void TransportCurl::PerformInternal(
    Request* request, Response* response,
    flatbuffers::unique_ptr<Controller>* controller_out) {
  const uint64_t transfer_id = internal::NextTransferId();
  std::shared_ptr<internal::ControllerState> controller_state;
  if (controller_out != nullptr) {
    TransferDirection direction =
        (util::ToUpper(request->options().method) == util::kGet)
            ? kTransferDirectionDownload
            : kTransferDirectionUpload;
    controller_state =
        std::make_shared<internal::ControllerState>(direction, transfer_id);
  }

  std::shared_ptr<internal::CurlRuntime> runtime = runtime_;
  if (!runtime || !runtime->curl_thread()->IsInitialized() ||
      curl_ == nullptr) {
    if (controller_state) {
      controller_state->is_paused.store(false, std::memory_order_release);
      controller_state->transferring.store(false, std::memory_order_release);
      controller_out->reset(new ControllerCurl(this, controller_state));
    }
    if (!is_async_) {
      internal::ApplyTransferCompletion(request, response,
                                        internal::TransferOutcome::kSetupFailed,
                                        CURLE_FAILED_INIT);
    } else if (runtime) {
      std::shared_ptr<internal::TransferTracker> tracker = tracker_;
      auto task = [tracker, request, response]() {
        internal::RunTrackedCompletion(tracker, request, response,
                                       internal::TransferOutcome::kSetupFailed,
                                       CURLE_FAILED_INIT);
      };
      if (!runtime->completion_dispatcher()->Enqueue(std::move(task))) {
        internal::RunTrackedCompletion(tracker, request, response,
                                       internal::TransferOutcome::kSetupFailed,
                                       CURLE_FAILED_INIT);
      }
    } else {
      internal::RunTrackedCompletion(tracker_, request, response,
                                     internal::TransferOutcome::kSetupFailed,
                                     CURLE_FAILED_INIT);
    }
    return;
  }

  std::shared_ptr<internal::SyncTransferLatch> sync_latch;
  if (!is_async_) {
    sync_latch = std::make_shared<internal::SyncTransferLatch>();
  }

  // Publish `*controller_out` before scheduling onto CurlThread so an async
  // completion cannot race with caller-side controller ownership.
  if (controller_out != nullptr) {
    controller_out->reset(new ControllerCurl(this, controller_state));
  }
  tracker_->OnCurlTransferStarted();
  runtime->curl_thread()->ScheduleAction(
      internal::TransportCurlActionData::Perform(
          transfer_id, reinterpret_cast<CURL*>(curl_), request, response,
          is_async_, controller_state, tracker_, sync_latch));

  if (!is_async_) {
    sync_latch->Wait();
    // Signal Curl I/O completion before ApplyTransferCompletion() so a sync
    // callback that re-entrantly destroys `this` cannot self-deadlock or UAF.
    tracker_->SignalCurlTransferComplete();
    internal::ApplyTransferCompletion(request, response, sync_latch->outcome,
                                      sync_latch->curl_error_code);
  }
}

void TransportCurl::CancelRequest(uint64_t transfer_id) {
  std::shared_ptr<internal::CurlRuntime> runtime = runtime_;
  if (runtime) {
    runtime->curl_thread()->CancelRequest(transfer_id);
  }
}

void TransportCurl::PauseRequest(uint64_t transfer_id) {
  std::shared_ptr<internal::CurlRuntime> runtime = runtime_;
  if (runtime) {
    runtime->curl_thread()->ScheduleAction(
        internal::TransportCurlActionData::Control(
            internal::kRequestedActionPause, transfer_id));
  }
}

void TransportCurl::ResumeRequest(uint64_t transfer_id) {
  std::shared_ptr<internal::CurlRuntime> runtime = runtime_;
  if (runtime) {
    runtime->curl_thread()->ScheduleAction(
        internal::TransportCurlActionData::Control(
            internal::kRequestedActionResume, transfer_id));
  }
}

}  // namespace rest
}  // namespace firebase
