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

#include <algorithm>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "app/rest/controller_curl.h"
#include "app/rest/curl/curl_handles.h"
#include "app/rest/curl/tls_policy.h"
#include "app/rest/util.h"
#include "app/src/assert.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/semaphore.h"
#include "app/src/thread.h"
#include "app/src/util.h"
#include "curl/curl.h"

#if FIREBASE_PLATFORM_WINDOWS
#include "Winsock2.h"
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

// Reference-counted completion fence shared between TransportCurl and active
// or cancelled transfers on CurlThread.
struct TransferWaitState {
  std::mutex mutex;
  std::condition_variable cv;
  int running_transfers = 0;

  void AddTransfer() {
    std::lock_guard<std::mutex> lock(mutex);
    ++running_transfers;
  }

  void SignalTransferComplete() {
    std::lock_guard<std::mutex> lock(mutex);
    if (running_transfers > 0) {
      --running_transfers;
      if (running_transfers == 0) {
        cv.notify_all();
      }
    }
  }

  void WaitForAll() {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [this] { return running_transfers == 0; });
  }
};

// An action requested to be performed in the background thread.
enum RequestedAction {
  // Perform the transfer.
  kRequestedActionPerform,
  // Complete a queued transfer that was cancelled before starting.
  kRequestedActionFailCancelled,
  // Cancel an in-progress transfer.
  kRequestedActionCancel,
  // Pause an in-progress transfer.
  kRequestedActionPause,
  // Resume an in-progress transfer.
  kRequestedActionResume,
  // Quit the background thread.
  kRequestedActionQuit,
};

// A structure representing a pending TransportCurl action.
struct TransportCurlActionData {
  TransportCurlActionData()
      : transport(nullptr),
        action(kRequestedActionPerform),
        curl(nullptr),
        request(nullptr),
        response(nullptr),
        controller(nullptr) {}
  // Transport that scheduled this request.
  TransportCurl* transport;
  // Shared completion wait state for Perform and FailCancelled actions.
  std::shared_ptr<TransferWaitState> wait_state;
  // Action to perform on the curl transfer thread.
  RequestedAction action;
  // Pointer to the curl object to operate on.
  CURL* curl;
  // Data to send to the server as the request.
  Request* request;
  // Data received from the server as the response.
  Response* response;
  // Pointer to the controller (cleared if ControllerCurl is destroyed).
  ControllerCurl* controller;

  // Create a quit action.
  static TransportCurlActionData Quit() {
    TransportCurlActionData transport_action;
    transport_action.action = kRequestedActionQuit;
    return transport_action;
  }

  // Create a perform action.
  static TransportCurlActionData Perform(
      TransportCurl* transport_curl,
      std::shared_ptr<TransferWaitState> wait_state, Request* request,
      Response* response, CURL* curl, ControllerCurl* controller = nullptr) {
    TransportCurlActionData transport_action;
    transport_action.transport = transport_curl;
    transport_action.wait_state = std::move(wait_state);
    transport_action.action = kRequestedActionPerform;
    transport_action.curl = curl;
    transport_action.request = request;
    transport_action.response = response;
    transport_action.controller = controller;
    return transport_action;
  }

  // Create a failure notification for a queued Perform cancelled before start.
  static TransportCurlActionData FailCancelled(
      std::shared_ptr<TransferWaitState> wait_state, Request* request,
      Response* response, ControllerCurl* controller) {
    TransportCurlActionData transport_action;
    transport_action.wait_state = std::move(wait_state);
    transport_action.action = kRequestedActionFailCancelled;
    transport_action.request = request;
    transport_action.response = response;
    transport_action.controller = controller;
    return transport_action;
  }

  // Create a cancellation action.
  static TransportCurlActionData Cancel(TransportCurl* transport_curl,
                                        Response* response, CURL* curl) {
    return ResponseAction(transport_curl, kRequestedActionCancel, response,
                          curl);
  }

  // Create a pause action.
  static TransportCurlActionData Pause(TransportCurl* transport_curl,
                                       Response* response, CURL* curl) {
    return ResponseAction(transport_curl, kRequestedActionPause, response,
                          curl);
  }

  // Create a resume action.
  static TransportCurlActionData Resume(TransportCurl* transport_curl,
                                        Response* response, CURL* curl) {
    return ResponseAction(transport_curl, kRequestedActionResume, response,
                          curl);
  }

 private:
  // Create an action associated with a response.
  static TransportCurlActionData ResponseAction(TransportCurl* transport_curl,
                                                RequestedAction action,
                                                Response* response,
                                                CURL* curl) {
    TransportCurlActionData transport_action;
    transport_action.transport = transport_curl;
    transport_action.action = action;
    transport_action.curl = curl;
    transport_action.response = response;
    return transport_action;
  }
};

// The data needed to run a curl request in the background. When this class
// receives a curl handle it takes ownership and is responsible for running the
// request and deallocating the resources when the request is complete.
class BackgroundTransportCurl {
  // Callback that removes this transport from the active map.
  typedef void (*CompleteFunction)(BackgroundTransportCurl* transport,
                                   void* data);

 public:
  // Caller must hold *controller_mutex when constructing so controller_
  // handle binding is atomic with transfer registration.
  BackgroundTransportCurl(CURLM* curl_multi, CURL* curl, Request* request,
                          Response* response, Mutex* controller_mutex,
                          ControllerCurl* controller,
                          TransportCurl* transport_curl,
                          std::shared_ptr<TransferWaitState> wait_state,
                          CompleteFunction complete, void* complete_data);
  ~BackgroundTransportCurl();
  bool PerformBackground(Request* request);

  CURL* curl() const { return curl_; }
  Response* response() const { return response_; }
  void set_canceled(bool canceled) { canceled_ = canceled; }
  void set_timed_out(bool timed_out) { timed_out_ = timed_out; }
  ControllerCurl* controller() const { return controller_; }
  TransportCurl* transport_curl() const { return transport_curl_; }

 private:
  void CheckOk(CURLcode code, const char* msg);
  void CompleteOperation();

 private:
  CURLM* curl_multi_;
  // The Curl handle.
  CURL* curl_;
  // Error buffer.
  char err_buf_[CURL_ERROR_SIZE];
  // Curl error code.
  CURLcode err_code_;
  // A linked list to set custom HTTP headers in the request.
  curl_slist* request_header_;
  // Request being performed.
  Request* request_;
  // The response that needs to be completed.
  Response* response_;
  // Guards controller_.
  Mutex* controller_mutex_;
  // Controller associated with the transfer.
  ControllerCurl* controller_;
  TransportCurl* transport_curl_;
  // Shared wait state signaled after CompleteOperation() finishes.
  std::shared_ptr<TransferWaitState> wait_state_;
  CompleteFunction complete_;
  void* complete_data_;
  // Whether the operation has been canceled.
  bool canceled_;
  // Whether the operation timed out.
  bool timed_out_;
};

// The data common to both threads. This is used to communicate when the
// background thread should shut down, and when new requests have come in.
class CurlThread {
 public:
  CurlThread();
  // Shut down the request processing thread.
  ~CurlThread();

  // Schedule an action on the ProcessRequests thread.
  void ScheduleAction(const TransportCurlActionData& action_data);

  // Cancel a running transfer or convert queued Perform actions to
  // FailCancelled actions so callers always receive a terminal MarkFailed().
  void CancelRequest(TransportCurl* transport_curl, Response* response,
                     CURL* curl);

  // Clear or replace queued controller pointers (caller holds *mutex_).
  void ClearQueuedController(ControllerCurl* controller);
  void ReplaceQueuedController(ControllerCurl* old_controller,
                               ControllerCurl* new_controller);

  std::shared_ptr<Mutex> shared_mutex() const { return mutex_; }
  bool IsCurrentThread() const;

 private:
  // Remove a response from the set of running responses.
  // Returns a transport if the response is found in the set of running
  // requests.
  BackgroundTransportCurl* RemoveTransfer(Response* response);

  // Cancel all outstanding requests.
  void CancelAllTransfers();

  // Wake curl_multi_poll() promptly when queue state changes.
  void WakeupCurlMulti();

  // Process requests from action_data_queue_.
  void ProcessRequests();

  // Thread entry point that calls ProcessRequests.
  static void ProcessRequests(void* thread);

 private:
  CURLM* curl_multi_;
  // Guards mutation of action_data_queue_, transport_by_response_,
  // thread_id_, and controller_ pointers in BackgroundTransportCurl instances.
  std::shared_ptr<Mutex> mutex_;
  std::thread::id thread_id_;
  std::atomic<bool> wakeup_failed_;
  // Signalled whenever an item is added to action_data_queue_.
  Semaphore action_data_signal_;
  std::deque<TransportCurlActionData> action_data_queue_;
  // Transports for in-progress requests for each response.
  std::map<Response*, BackgroundTransportCurl*> transport_by_response_;
  flatbuffers::unique_ptr<Thread> background_thread_;
  // Fallback polling interval while requests are in progress.
  static const int64_t kPollIntervalMilliseconds;
  // Maximum wait in curl_multi_poll() so progress updates stay bounded.
  static const int64_t kMaxPollIntervalMilliseconds;
};

namespace {

// Called when curl has received the header from the server.
size_t CurlHeaderCallback(char* buffer, size_t size, size_t nitems,
                          void* userdata) {
  FIREBASE_ASSERT_RETURN(0, userdata != nullptr);
  Response* response = static_cast<Response*>(userdata);
  // Size is always 1, see https://curl.haxx.se/mail/lib-2010-12/0123.html.
  if (response->ProcessHeader(buffer, size * nitems)) {
    return size * nitems;
  } else {
    return 0;
  }
}

// Called when curl has received more data from the server.
size_t CurlWriteCallback(char* buffer, size_t size, size_t nmemb,
                         void* userdata) {
  FIREBASE_ASSERT_RETURN(0, userdata != nullptr);
  Response* response = static_cast<Response*>(userdata);
  // Size is always 1, see https://curl.haxx.se/mail/lib-2010-12/0123.html.
  if (response->ProcessBody(buffer, size * nmemb)) {
    return size * nmemb;
  } else {
    return 0;
  }
}

// Called when curl is ready to send more data to the server.
size_t CurlReadCallback(char* buffer, size_t size, size_t nitems,
                        void* userdata) {
  FIREBASE_ASSERT_RETURN(0, userdata != nullptr);
  Request* request = reinterpret_cast<Request*>(userdata);
  bool abort = false;
  size_t data_read = request->ReadBody(buffer, size * nitems, &abort);
  return abort ? CURL_READFUNC_ABORT : data_read;
}

// Data accessible by both threads.
CurlThread* g_curl_thread = nullptr;

// Count initializations so multiple libraries can use this simultaneously.
int g_initialize_count = 0;

// Mutex for Curl initialization.
Mutex* g_initialize_mutex = new Mutex();

}  // namespace

void InitTransportCurl() {
  MutexLock lock(*g_initialize_mutex);
  if (g_initialize_count == 0) {
    // Initialize curl.
    curl::AcquireCurlGlobal();

    // Kick off background thread.
    assert(!g_curl_thread);
    g_curl_thread = new CurlThread();
  }
  g_initialize_count++;
}

void CleanupTransportCurl() {
  MutexLock lock(*g_initialize_mutex);
  assert(g_initialize_count > 0);
  g_initialize_count--;
  if (g_initialize_count == 0) {
    // Shut down background thread.
    delete g_curl_thread;
    g_curl_thread = nullptr;

    // Clean up curl.
    curl::ReleaseCurlGlobal();
  }
}

BackgroundTransportCurl::BackgroundTransportCurl(
    CURLM* curl_multi, CURL* curl, Request* request, Response* response,
    Mutex* controller_mutex, ControllerCurl* controller,
    TransportCurl* transport_curl,
    std::shared_ptr<TransferWaitState> wait_state, CompleteFunction complete,
    void* complete_data)
    : curl_multi_(curl_multi),
      curl_(curl),
      err_code_(CURLE_OK),
      request_header_(nullptr),
      request_(request),
      response_(response),
      controller_mutex_(controller_mutex),
      controller_(controller),
      transport_curl_(transport_curl),
      wait_state_(std::move(wait_state)),
      complete_(complete),
      complete_data_(complete_data),
      canceled_(false),
      timed_out_(false) {
  assert(curl_multi_);
  assert(curl_);
  assert(transport_curl);
  FIREBASE_ASSERT_MESSAGE(curl_ != nullptr,
                          "failed to start a curl easy session");
  // Set the error buffer before all other curl_easy_setopt since CheckOk()
  // depends on it.
  err_buf_[0] = '\0';  // Make sure it is empty at beginning.
  if (controller_) {
    controller_->SetControllerHandle(&controller_);
  }
}

BackgroundTransportCurl::~BackgroundTransportCurl() {
  // Detach from CurlThread's transfer map and ControllerCurl under the
  // controller mutex before removing the easy handle and completing.
  {
    MutexLock lock(*controller_mutex_);
    if (complete_) {
      complete_(this, complete_data_);
      complete_ = nullptr;
    }
    if (controller_) {
      controller_->DetachFromTransfer();
      controller_ = nullptr;
    }
  }
  curl_multi_remove_handle(curl_multi_, curl_);
  if (request_header_) {
    curl_slist_free_all(request_header_);
    request_header_ = nullptr;
  }

  // Always invoke CompleteOperation() before signaling wait_state_ so any
  // non-CurlThread destructor of TransportCurl observes that CurlThread has
  // completely finished touching request_, response_, and controller_.
  // Re-entrant destruction from CurlThread inside CompleteOperation() does not
  // block in WaitForAllTransfersToComplete() and wait_state_ stays alive via
  // shared_ptr.
  CompleteOperation();
  if (wait_state_) {
    wait_state_->SignalTransferComplete();
  }
}

void BackgroundTransportCurl::CompleteOperation() {
  if (canceled_) {
    response_->set_status(rest::util::HttpNoContent);
    request_->MarkFailed();
    response_->MarkFailed();
  } else if (timed_out_) {
    response_->set_status(rest::util::HttpRequestTimeout);
    request_->MarkFailed();
    response_->MarkFailed();
  } else {
    request_->MarkCompleted();
    response_->MarkCompleted();
  }
}

void BackgroundTransportCurl::CheckOk(CURLcode code, const char* msg) {
  if (code == CURLE_OK) {
    return;
  }

  LogError("failed to %s with error code (%d) %s", msg, code, err_buf_);
  if (err_code_ == CURLE_OK) {
    // We only keep the first error code. Subsequent error may be caused by
    // previous error and thus less helpful for debug.
    err_code_ = code;
  }
}

bool BackgroundTransportCurl::PerformBackground(Request* request) {
  RequestOptions& options = request->options();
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
  CheckOk(curl_easy_setopt(curl_, CURLOPT_READDATA, request),
          "set http body read callback data");
  CheckOk(curl_easy_setopt(curl_, CURLOPT_TIMEOUT_MS, options.timeout_ms),
          "set http timeout milliseconds");

  // Force HTTP/1.1 even when linked against a libcurl build that defaults to
  // HTTP/2 (e.g., system libcurl or internal builds with nghttp2 enabled):
  // Response::ProcessHeader() parses status lines with "HTTP/%*d.%*d %d", which
  // does not match HTTP/2's "HTTP/2 200" status line, and streaming POST
  // uploads rely on HTTP/1.1 "Transfer-Encoding: chunked".
  CheckOk(curl_easy_setopt(curl_, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1),
          "set http version to http1");

  // SDK error in initialization stage is not recoverable.
  FIREBASE_ASSERT(err_code_ == CURLE_OK);

  err_code_ = CURLE_OK;

  // Set VERBOSE for debug; does not affect the HTTP connection.
  if (options.verbose) {
    curl_easy_setopt(curl_, CURLOPT_VERBOSE, 1L);
  }

  if (request_header_) {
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
  if (method == util::kPost && request_->options().stream_post_fields) {
    size_t transfer_size = request_->GetPostFieldsSize();
    // If the upload size is unknown use chunked encoding.
    if (transfer_size == ~static_cast<size_t>(0)) {
      // To use POST to a HTTP 1.1 server we need to use chunked encoding.
      // This is not supported by HTTP 1.0 servers which need to know the size
      // of the request up front.
      request_header_ =
          curl_slist_append(request_header_, "Transfer-Encoding: chunked");
    } else {
      // Set the expected POST size, to be compatible with HTTP 1.0 servers.
      curl_easy_setopt(curl_, CURLOPT_POSTFIELDSIZE,
                       static_cast<long>(transfer_size));  // NOLINT
      MutexLock lock(*controller_mutex_);
      if (controller_) {
        controller_->set_transfer_size(static_cast<int64_t>(transfer_size));
      }
    }
  }

  if (request_header_ != nullptr) {
    CheckOk(curl_easy_setopt(curl_, CURLOPT_HTTPHEADER, request_header_),
            "set http header");
  }

  // Set PRIVATE pointer, so that we can get the response when the request
  // completes.
  CheckOk(curl_easy_setopt(curl_, CURLOPT_PRIVATE, this),
          "set private pointer");
  // Set URL.
  CheckOk(curl_easy_setopt(curl_, CURLOPT_URL, options.url.c_str()),
          "set http url");
  // Set the method.
  if (method == util::kGet) {
    CheckOk(curl_easy_setopt(curl_, CURLOPT_HTTPGET, 1L), "set http method");
  } else if (method == util::kPost) {
    CheckOk(curl_easy_setopt(curl_, CURLOPT_POST, 1L), "set http method");
  } else {
    // For all other methods. Note: If your code is depending on a documented
    // method e.g. PUT, try adding another else-if branch above instead of
    // relying on this generic mechanism.
    CheckOk(curl_easy_setopt(curl_, CURLOPT_CUSTOMREQUEST, method.c_str()),
            "set http method");
  }

  // If streaming is disabled, copy post fields into a string to upload in a
  // single chunk.
  std::string post_fields_temp;
  if (!options.stream_post_fields &&
      request_->ReadBodyIntoString(&post_fields_temp)) {
    // If the request's post_fields are passed to ReadBodyIntoString, it takes
    // an early out because it assumes the work is already done.
    // However we still need it to do the compression, so we have to write to a
    // temporary and then assign it to the request's post_fields.
    request_->options().post_fields = post_fields_temp;

    // Specify the size to make sure the whole post_fields is consumed.
    CheckOk(curl_easy_setopt(curl_, CURLOPT_POSTFIELDSIZE,
                             options.post_fields.size()),
            "set http post fields");
    CheckOk(curl_easy_setopt(curl_, CURLOPT_POSTFIELDS,
                             options.post_fields.c_str()),
            "set http post fields");
    MutexLock lock(*controller_mutex_);
    if (controller_) {
      controller_->set_transfer_size(
          static_cast<int64_t>(options.post_fields.size()));
    }
  }

  if (err_code_ == CURLE_OK) {
    // Add the easy handle to the multi handle to prepare operation.
    return curl_multi_add_handle(curl_multi_, curl_) == CURLM_OK;
  } else {
    // If any error happens during the setup, we do not perform http request and
    // return immediately instead.
    response_->set_sdk_error_code(err_code_);
    set_canceled(true);
    return false;
  }
}

TransportCurl::TransportCurl()
    : is_async_(false), wait_state_(std::make_shared<TransferWaitState>()) {
  curl_ = util::CreateCurlPtr();
  assert(curl_ != nullptr);  // Failed to get curl pointer. Something is wrong.
}

TransportCurl::~TransportCurl() {
  WaitForAllTransfersToComplete();
  util::DestroyCurlPtr(curl_);
}

// Default fallback polling interval while requests are in progress.
const int64_t CurlThread::kPollIntervalMilliseconds = 33;  // ~30Hz
// Maximum poll interval in curl_multi_poll() so progress updates stay fresh.
const int64_t CurlThread::kMaxPollIntervalMilliseconds = 1000;

CurlThread::CurlThread()
    : curl_multi_(curl_multi_init()),
      mutex_(std::make_shared<Mutex>()),
      wakeup_failed_(false),
      action_data_signal_(0) {
  FIREBASE_ASSERT_MESSAGE(curl_multi_ != nullptr,
                          "curl multi handle failed to initialize");
  // Normally we would use make_new() here, but this is not a std::unique_ptr
  // and make_new() isn't supported by all targets we build for.
  // NOLINTNEXTLINE
  background_thread_.reset(new Thread(ProcessRequests, this));  // NOLINT
}

CurlThread::~CurlThread() {
  CancelAllTransfers();
  ScheduleAction(TransportCurlActionData::Quit());
  background_thread_->Join();
  if (curl_multi_) {
    curl_multi_cleanup(curl_multi_);
    curl_multi_ = nullptr;
  }
}

bool CurlThread::IsCurrentThread() const {
  MutexLock lock(*mutex_);
  return thread_id_ == std::this_thread::get_id();
}

void CurlThread::WakeupCurlMulti() {
  if (curl_multi_) {
    if (curl_multi_wakeup(curl_multi_) != CURLM_OK) {
      wakeup_failed_.store(true, std::memory_order_relaxed);
    }
  }
}

void CurlThread::ScheduleAction(const TransportCurlActionData& action_data) {
  MutexLock lock(*mutex_);
  action_data_queue_.push_back(action_data);
  action_data_signal_.Post();
  WakeupCurlMulti();
}

void CurlThread::CancelRequest(TransportCurl* transport_curl,
                               Response* response, CURL* curl) {
  MutexLock lock(*mutex_);
  std::vector<TransportCurlActionData> flushed_performs;
  // Remove any actions that are queued for this transfer before scheduling
  // cancellation or FailCancelled notifications.
  auto it = action_data_queue_.begin();
  while (it != action_data_queue_.end()) {
    if (!(it->transport == transport_curl && it->response == response &&
          it->curl == curl)) {
      ++it;
      continue;
    }
    switch (it->action) {
      case kRequestedActionPerform:
        flushed_performs.push_back(std::move(*it));
        it = action_data_queue_.erase(it);
        break;
      case kRequestedActionPause:
        FIREBASE_CASE_FALLTHROUGH;
      case kRequestedActionCancel:
        FIREBASE_CASE_FALLTHROUGH;
      case kRequestedActionResume:
        it = action_data_queue_.erase(it);
        break;
      default:
        ++it;
        break;
    }
  }
  for (auto& flushed : flushed_performs) {
    action_data_queue_.push_back(TransportCurlActionData::FailCancelled(
        std::move(flushed.wait_state), flushed.request, flushed.response,
        flushed.controller));
    action_data_signal_.Post();
  }
  // Check whether the transfer is currently running.
  bool transferring = false;
  for (auto map_it = transport_by_response_.begin();
       map_it != transport_by_response_.end(); ++map_it) {
    BackgroundTransportCurl* transport = map_it->second;
    if (map_it->first == response &&
        transport->transport_curl() == transport_curl &&
        transport->curl() == curl) {
      transferring = true;
      break;
    }
  }
  if (transferring) {
    action_data_queue_.push_back(
        TransportCurlActionData::Cancel(transport_curl, response, curl));
    action_data_signal_.Post();
  }
  if (!flushed_performs.empty() || transferring) {
    WakeupCurlMulti();
  }
}

void CurlThread::ClearQueuedController(ControllerCurl* controller) {
  MutexLock lock(*mutex_);
  for (auto& action : action_data_queue_) {
    if (action.controller == controller) {
      action.controller = nullptr;
    }
  }
}

void CurlThread::ReplaceQueuedController(ControllerCurl* old_controller,
                                         ControllerCurl* new_controller) {
  MutexLock lock(*mutex_);
  for (auto& action : action_data_queue_) {
    if (action.controller == old_controller) {
      action.controller = new_controller;
    }
  }
}

BackgroundTransportCurl* CurlThread::RemoveTransfer(Response* response) {
  MutexLock lock(*mutex_);
  auto it = transport_by_response_.find(response);
  if (it == transport_by_response_.end()) return nullptr;
  BackgroundTransportCurl* transport = it->second;
  transport_by_response_.erase(it);
  return transport;
}

void CurlThread::CancelAllTransfers() {
  MutexLock lock(*mutex_);
  // Also convert any queued Perform actions to FailCancelled.
  std::vector<TransportCurlActionData> queued_targets;
  for (const auto& action : action_data_queue_) {
    if (action.action == kRequestedActionPerform) {
      queued_targets.push_back(action);
    }
  }
  for (const auto& target : queued_targets) {
    CancelRequest(target.transport, target.response, target.curl);
  }
  for (auto it = transport_by_response_.begin();
       it != transport_by_response_.end(); ++it) {
    BackgroundTransportCurl* transport = it->second;
    CancelRequest(transport->transport_curl(), transport->response(),
                  transport->curl());
  }
}

// The libcurl multi interface, which allows for multiple asynchronous
// transfers, requires polling to determine when transfers are complete so
// that the response may be marked completed. The polling and callbacks occur
// in this thread which is started when InitTransportCurl is called.
void CurlThread::ProcessRequests() {
  {
    MutexLock lock(*mutex_);
    thread_id_ = std::this_thread::get_id();
  }

  int previous_running_handles = 0;
  int expected_running_handles = 0;
  bool quit = false;
  // This will not quit until all transfers either complete or are canceled.
  while (!(quit && expected_running_handles == 0)) {
    bool queue_has_items = false;
    {
      MutexLock lock(*mutex_);
      queue_has_items = !action_data_queue_.empty();
    }

    int64_t polling_interval = kPollIntervalMilliseconds;
    if (queue_has_items || quit ||
        previous_running_handles != expected_running_handles) {
      // If actions are queued, we're quitting, or the number of transfers has
      // changed, don't wait.
      polling_interval = 0;
    } else if (expected_running_handles == 0) {
      // If no transfers are active wait indefinitely for the next action.
      polling_interval = -1;
    } else {
      // Curl defines the timeout argument as a long which can be a different
      // size per platform so we disable the lint warning about this.
      long timeout_ms = 0;  // NOLINT
      CURLMcode curl_code = curl_multi_timeout(curl_multi_, &timeout_ms);
      int poll_timeout_ms = static_cast<int>(kPollIntervalMilliseconds);
      if (curl_code == CURLM_OK && timeout_ms >= 0) {
        int64_t max_ms = wakeup_failed_.load(std::memory_order_relaxed)
                             ? kPollIntervalMilliseconds
                             : kMaxPollIntervalMilliseconds;
        poll_timeout_ms = static_cast<int>(
            std::min<int64_t>(static_cast<int64_t>(timeout_ms), max_ms));
      }
      curl_multi_poll(curl_multi_, nullptr, 0, poll_timeout_ms, nullptr);
      polling_interval = 0;
    }

    // Consume queued transfer actions.
    while (true) {
      if (polling_interval != 0) {
        if (polling_interval > 0) {
          action_data_signal_.TimedWait(polling_interval);
        } else {
          action_data_signal_.Wait();
        }
      } else {
        action_data_signal_.TryWait();
      }
      polling_interval = 0;

      TransportCurlActionData action_data;
      BackgroundTransportCurl* created_transport = nullptr;
      {
        MutexLock lock(*mutex_);
        if (action_data_queue_.empty()) {
          break;
        }
        action_data = std::move(action_data_queue_.front());
        action_data_queue_.pop_front();
        if (action_data.action == kRequestedActionPerform) {
          // Hold mutex_ across popping Perform, constructing
          // BackgroundTransportCurl, and registering it in
          // transport_by_response_ so CancelRequest() can never miss it.
          created_transport = new BackgroundTransportCurl(
              curl_multi_, action_data.curl, action_data.request,
              action_data.response, mutex_.get(), action_data.controller,
              action_data.transport, std::move(action_data.wait_state),
              [](BackgroundTransportCurl* background_transport, void* data) {
                reinterpret_cast<CurlThread*>(data)->RemoveTransfer(
                    background_transport->response());
              },
              this);
          assert(created_transport->response());
          transport_by_response_[created_transport->response()] =
              created_transport;
        } else if (action_data.action == kRequestedActionFailCancelled) {
          // Detach under mutex_ as soon as the action is popped so
          // ~ControllerCurl() or move assignment cannot destroy or relocate
          // action_data.controller in an unlocked gap.
          if (action_data.controller) {
            action_data.controller->DetachFromTransfer();
            action_data.controller = nullptr;
          }
        }
      }

      switch (action_data.action) {
        case kRequestedActionPerform: {
          if (created_transport->PerformBackground(action_data.request)) {
            expected_running_handles++;
          } else {
            delete created_transport;
          }
          break;
        }
        case kRequestedActionFailCancelled: {
          action_data.response->set_status(rest::util::HttpNoContent);
          action_data.request->MarkFailed();
          action_data.response->MarkFailed();
          if (action_data.wait_state) {
            action_data.wait_state->SignalTransferComplete();
          }
          break;
        }
        case kRequestedActionCancel: {
          BackgroundTransportCurl* transport =
              RemoveTransfer(action_data.response);
          if (transport) {
            transport->set_canceled(true);
            delete transport;
            expected_running_handles--;
          }
          break;
        }
        case kRequestedActionPause: {
          CURL* handle = nullptr;
          {
            MutexLock lock(*mutex_);
            auto it = transport_by_response_.find(action_data.response);
            if (it != transport_by_response_.end()) {
              handle = it->second->curl();
            }
          }
          if (handle) {
            curl_easy_pause(handle, CURLPAUSE_ALL);
          }
          break;
        }
        case kRequestedActionResume: {
          CURL* handle = nullptr;
          {
            MutexLock lock(*mutex_);
            auto it = transport_by_response_.find(action_data.response);
            if (it != transport_by_response_.end()) {
              handle = it->second->curl();
            }
          }
          if (handle) {
            curl_easy_pause(handle, CURLPAUSE_CONT);
          }
          break;
        }
        case kRequestedActionQuit: {
          quit = true;
          break;
        }
      }
    }

    // Update controllers with transfer status.
    {
      MutexLock lock(*mutex_);
      for (auto it = transport_by_response_.begin();
           it != transport_by_response_.end(); ++it) {
        BackgroundTransportCurl* transport = it->second;
        ControllerCurl* controller = transport->controller();
        if (!controller) continue;
        // Update transfer status.
        CURLINFO transferred_getter;
        CURLINFO size_getter;
        switch (controller->direction()) {
          case kTransferDirectionUpload:
            size_getter = CURLINFO_CONTENT_LENGTH_UPLOAD_T;
            transferred_getter = CURLINFO_SIZE_UPLOAD_T;
            static_assert((CURLINFO_CONTENT_LENGTH_UPLOAD_T &
                           CURLINFO_TYPEMASK) == CURLINFO_OFF_T,
                          "Unexpected transfer_size type");
            static_assert(
                (CURLINFO_SIZE_UPLOAD_T & CURLINFO_TYPEMASK) == CURLINFO_OFF_T,
                "Unexpected bytes_transferred type");
            break;
          case kTransferDirectionDownload:
            size_getter = CURLINFO_CONTENT_LENGTH_DOWNLOAD_T;
            transferred_getter = CURLINFO_SIZE_DOWNLOAD_T;
            static_assert((CURLINFO_CONTENT_LENGTH_DOWNLOAD_T &
                           CURLINFO_TYPEMASK) == CURLINFO_OFF_T,
                          "Unexpected transfer_size type");
            static_assert((CURLINFO_SIZE_DOWNLOAD_T & CURLINFO_TYPEMASK) ==
                              CURLINFO_OFF_T,
                          "Unexpected bytes_transferred type");
            break;
        }

        CURLcode code;
        curl_off_t value = 0;
        code = curl_easy_getinfo(transport->curl(), size_getter, &value);
        if (code == CURLE_OK) {
          controller->set_transfer_size(static_cast<int64_t>(value));
        }
        value = 0;
        code = curl_easy_getinfo(transport->curl(), transferred_getter, &value);
        if (code == CURLE_OK) {
          controller->set_bytes_transferred(static_cast<int64_t>(value));
        }
      }
    }

    int running_handles = 0;
    curl_multi_perform(curl_multi_, &running_handles);

    if (expected_running_handles != running_handles) {
      // Some transfers completed.
      int message_count = 0;
      CURLMsg* message = nullptr;
      while ((message = curl_multi_info_read(curl_multi_, &message_count))) {
        switch (message->msg) {
          case CURLMSG_DONE: {
            CURL* handle = message->easy_handle;

            // Get the response object and clean up the easy handle.
            char* char_pointer = nullptr;
            curl_easy_getinfo(handle, CURLINFO_PRIVATE, &char_pointer);
            curl_multi_remove_handle(curl_multi_, handle);
            BackgroundTransportCurl* transport =
                reinterpret_cast<BackgroundTransportCurl*>(char_pointer);

            // Determine if the request timed out.
            if (message->data.result == CURLE_OPERATION_TIMEDOUT) {
              transport->set_timed_out(true);
            }

            // Mark the response complete.
            delete transport;
            expected_running_handles--;
            break;
          }
          default: {
            // Should never happen.
            assert(0);
          }
        }
      }
    }
    previous_running_handles = expected_running_handles;
  }
}

void CurlThread::ProcessRequests(void* thread) {
  reinterpret_cast<CurlThread*>(thread)->ProcessRequests();
}

void TransportCurl::PerformInternal(
    Request* request, Response* response,
    flatbuffers::unique_ptr<Controller>* controller_out) {
  const bool is_async = is_async_;
  std::shared_ptr<TransferWaitState> wait_state = wait_state_;
  ControllerCurl* controller =
      controller_out
          ? new ControllerCurl(this,
                               (request->options().method == util::kGet)
                                   ? kTransferDirectionDownload
                                   : kTransferDirectionUpload,
                               response, g_curl_thread->shared_mutex())
          : nullptr;
  if (controller) controller->set_transferring(true);
  if (controller_out) {
    // Normally we would use make_new() here, but this is not a std::unique_ptr
    // and make_new() isn't supported by all targets we build for.
    controller_out->reset(controller);  // NOLINT
  }
  wait_state->AddTransfer();
  g_curl_thread->ScheduleAction(TransportCurlActionData::Perform(
      this, wait_state, request, response, reinterpret_cast<CURL*>(curl_),
      controller));

  // Do not dereference `this` after ScheduleAction when is_async is true:
  // a completion callback on CurlThread may destroy this TransportCurl before
  // PerformInternal returns.
  if (!is_async) {
    if (!g_curl_thread || !g_curl_thread->IsCurrentThread()) {
      wait_state->WaitForAll();
    }
  }
}

void TransportCurl::CancelRequest(Response* response) {
  g_curl_thread->CancelRequest(this, response, reinterpret_cast<CURL*>(curl_));
}

void TransportCurl::PauseRequest(Response* response) {
  g_curl_thread->ScheduleAction(TransportCurlActionData::Pause(
      this, response, reinterpret_cast<CURL*>(curl_)));
}

void TransportCurl::ResumeRequest(Response* response) {
  g_curl_thread->ScheduleAction(TransportCurlActionData::Resume(
      this, response, reinterpret_cast<CURL*>(curl_)));
}

void TransportCurl::ClearQueuedController(ControllerCurl* controller) {
  if (g_curl_thread) {
    g_curl_thread->ClearQueuedController(controller);
  }
}

void TransportCurl::ReplaceQueuedController(ControllerCurl* old_controller,
                                            ControllerCurl* new_controller) {
  if (g_curl_thread) {
    g_curl_thread->ReplaceQueuedController(old_controller, new_controller);
  }
}

void TransportCurl::WaitForAllTransfersToComplete() {
  if (g_curl_thread && g_curl_thread->IsCurrentThread()) {
    return;
  }
  wait_state_->WaitForAll();
}

}  // namespace rest
}  // namespace firebase
