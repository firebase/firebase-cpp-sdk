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
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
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

// An action requested to be performed in the background thread.
enum RequestedAction {
  // Perform the transfer.
  kRequestedActionPerform,
  // Cancel an in-progress transfer.
  kRequestedActionCancel,
  // Pause an in-progress transfer.
  kRequestedActionPause,
  // Pause an in-progress transfer.
  kRequestedActionResume,
  // Quit the background thread.
  kRequestedActionQuit,
};

// A structure representing a pending TranportCurl::Perform call.
struct TransportCurlActionData {
  explicit TransportCurlActionData()
      : transport(nullptr),
        action(kRequestedActionPerform),
        curl(nullptr),
        request(nullptr),
        response(nullptr),
        controller(nullptr) {}
  // Transport that scheduled this request.
  // Required by:
  // * kRequestedActionPerform
  // * kRequestedActionCancel
  // * kRequestedActionPause
  // * kRequestedActionResume
  TransportCurl* transport;
  // Action to perform on the curl transfer thread.
  RequestedAction action;
  // Pointer to the curl object to operate on.
  // Required by:
  // * kRequestedActionPerform
  // * kRequestedActionCancel
  // * kRequestedActionPause
  // * kRequestedActionResume
  CURL* curl;
  // Data to send to the server as the request.
  // Required by kRequestedActionPerform.
  Request* request;
  // Data received from the server as the response.
  // Required by:
  // * kRequestedActionPerform
  // * kRequestedActionCancel
  // * kRequestedActionPause
  // * kRequestedActionResume
  Response* response;
  // Pointer to the controller.
  // Optionally used by kRequestedActionPerform.
  ControllerCurl* controller;

  // Create a quit action.
  static TransportCurlActionData Quit() {
    TransportCurlActionData transport_action;
    transport_action.action = kRequestedActionQuit;
    return transport_action;
  }

  // Create a perform action.
  static TransportCurlActionData Perform(TransportCurl* transport_curl,
                                         Request* request, Response* response,
                                         CURL* curl,
                                         ControllerCurl* controller = nullptr) {
    TransportCurlActionData transport_action;
    transport_action.transport = transport_curl;
    transport_action.action = kRequestedActionPerform;
    transport_action.curl = curl;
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
  // Callback that completes a response.
  typedef void (*CompleteFunction)(BackgroundTransportCurl* transport,
                                   void* data);

 public:
  BackgroundTransportCurl(CURLM* curl_multi, CURL* curl, Request* request,
                          Response* response, Mutex* controller_mutex,
                          ControllerCurl* controller,
                          TransportCurl* transport_curl,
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
  // The Curl handler
  CURL* curl_;
  // Error buffer
  char err_buf_[CURL_ERROR_SIZE];
  // Curl error code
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
  // If the transport was synchronous, block using this semaphore.
  // TODO(b/67899466): Remove this once we transition to exclusively
  // asynchronous curl requests.
  Semaphore* semaphore_;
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

  // Enqueues a perform action atomically if the thread is not quitting and
  // `canceled` is false. Returns false without enqueuing otherwise.
  bool SchedulePerformIfNotCanceled(const TransportCurlActionData& action_data,
                                    const std::atomic<bool>* canceled);

  // Schedule an action on the ProcessRequests thread.
  void ScheduleAction(const TransportCurlActionData& action_data);

  // Marks `canceled` true under mutex_, enqueues cancellations for any active
  // transfers belonging to `transport_curl`, and wakes the curl thread.
  void CancelTransport(TransportCurl* transport_curl,
                       std::atomic<bool>* canceled);

  // Cancel a request or flush scheduled matching requests.
  void CancelRequest(TransportCurl* transport_curl, Response* response,
                     CURL* curl);

  // Marks an unstarted canceled Perform action as failed outside mutex_.
  static void FailCanceledPerform(const TransportCurlActionData& action);

 private:
  void Wakeup();
  bool TryPopAction(TransportCurlActionData* data);
  bool QueueIsEmpty();

  // Remove a response from the set of running responses.
  // Returns a transport if the response is found in the set of running
  // requests.
  BackgroundTransportCurl* RemoveTransfer(Response* response);

  Mutex* mutex() { return &mutex_; }

  // Process requests from action_data_ the see the function definition for the
  // complete documentation.
  void ProcessRequests();

  // Thread entry point that calls ProcessRequests.
  static void ProcessRequests(void* thread);

 private:
  // Multi handle declared before background_thread_ so it is initialized prior
  // to thread start and destroyed only after background_thread_ is joined.
  curl::UniqueMulti curl_multi_;
  // Guards mutation of action_data_queue_, quitting_, transport_by_response_,
  // controller_ pointers in BackgroundTransportCurl instances.
  Mutex mutex_;
  bool quitting_;
  std::atomic<bool> wakeup_failed_;
  std::deque<TransportCurlActionData> action_data_queue_;
  // Transports for in progress requests for each response.  This allows all
  // requests to be canceled when this object is cleaned up.
  std::map<Response*, BackgroundTransportCurl*> transport_by_response_;
  flatbuffers::unique_ptr<Thread> background_thread_;
};

namespace {

constexpr int kIdlePollTimeoutMs = 60000;
constexpr int kWakeupFallbackPollMs = 50;
constexpr int kPollFailureBackoffMs = 100;

long ClampToCurlLong(int64_t value) {  // NOLINT
  if (value <= 0) return 0L;
  constexpr int64_t kMaxLong =
      static_cast<int64_t>(std::numeric_limits<long>::max());  // NOLINT
  return static_cast<long>(std::min(value, kMaxLong));         // NOLINT
}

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
  bool abort;
  size_t data_read = request->ReadBody(buffer, size * nitems, &abort);
  return abort ? CURL_READFUNC_ABORT : data_read;
}

// Data accessible by both threads.
CurlThread* g_curl_thread = nullptr;

// Count initializations that multiple libraries can use this simultaneously.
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
    TransportCurl* transport_curl, CompleteFunction complete,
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
    controller_->InitializeControllerHandle(&controller_, controller_mutex);
  }
}

BackgroundTransportCurl::~BackgroundTransportCurl() {
  // SignalTransfer complete can tear down the TransportCurl referenced by this
  // object, we need to remove all references to objects that could be destroyed
  // by TransportCurl.
  {
    MutexLock lock(*controller_mutex_);
    if (controller_) {
      controller_->InitializeControllerHandle(nullptr, nullptr);
      controller_->set_transferring(false);
    }
  }
  curl_multi_remove_handle(curl_multi_, curl_);
  if (request_header_) {
    curl_slist_free_all(request_header_);
    request_header_ = nullptr;
  }

  // If this is an asynchronous operation, MarkFailed() or MarkCompleted()
  // could end up attempting to tear down TransportCurl so we signal
  // completion here.
  if (transport_curl_->is_async()) {
    transport_curl_->SignalTransferComplete();
    CompleteOperation();
  } else {
    // Synchronous operations need all data present in the response before
    // Perform() returns so signal complete after MarkFailed() or
    // MarkCompleted().
    CompleteOperation();
    transport_curl_->SignalTransferComplete();
  }
}

void BackgroundTransportCurl::CompleteOperation() {
  if (complete_) complete_(this, complete_data_);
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
  // TODO(73540740): Remove support for HTTP.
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
  CheckOk(curl_easy_setopt(curl_, CURLOPT_NOSIGNAL, 1L), "set http nosignal");
  CheckOk(curl_easy_setopt(curl_, CURLOPT_TIMEOUT_MS,
                           ClampToCurlLong(options.timeout_ms)),
          "set http timeout milliseconds");
  CheckOk(curl_easy_setopt(curl_, CURLOPT_CONNECTTIMEOUT_MS,
                           ClampToCurlLong(options.connect_timeout_ms)),
          "set http connect timeout milliseconds");
  CheckOk(
      curl_easy_setopt(curl_, CURLOPT_LOW_SPEED_LIMIT,
                       ClampToCurlLong(options.low_speed_limit_bytes_per_sec)),
      "set http low speed limit");
  CheckOk(curl_easy_setopt(curl_, CURLOPT_LOW_SPEED_TIME,
                           ClampToCurlLong(options.low_speed_time_seconds)),
          "set http low speed time");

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
      // To use POST to a HTTP 1.1 sever we need to use chunked encoding.
      // This is not supported by HTTP 1.0 servers which need to know the size
      // of the request up front.
      request_header_ =
          curl_slist_append(request_header_, "Transfer-Encoding: chunked");
    } else {
      // Set the expected POST size, to be compatible with HTTP 1.0 servers.
      curl_easy_setopt(curl_, CURLOPT_POSTFIELDSIZE,
                       static_cast<long>(transfer_size));  // NOLINT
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
  // Set URL
  CheckOk(curl_easy_setopt(curl_, CURLOPT_URL, options.url.c_str()),
          "set http url");
  // Set the method.
  if (method == util::kGet) {
    CheckOk(curl_easy_setopt(curl_, CURLOPT_HTTPGET, 1L), "set http method");
  } else if (method == util::kPost) {
    CheckOk(curl_easy_setopt(curl_, CURLOPT_POST, 1L), "set http method");
  } else {
    // For all other method. Note: If your code is depending on a documented
    // method e.g. PUT, try add another else-if branch above instead of relying
    // on this generic mechanism.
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
    // However we still need it to do the compression, so, we have to write to a
    // temporary and then assign it to the request's post_fields.
    request_->options().post_fields = post_fields_temp;

    // Specify the size to make sure the whole post_fields is consumed.
    CheckOk(curl_easy_setopt(curl_, CURLOPT_POSTFIELDSIZE,
                             options.post_fields.size()),
            "set http post fields");
    CheckOk(curl_easy_setopt(curl_, CURLOPT_POSTFIELDS,
                             options.post_fields.c_str()),
            "set http post fields");
    if (controller_) {
      controller_->set_transfer_size(
          static_cast<int64_t>(options.post_fields.size()));
    }
  }

  if (err_code_ == CURLE_OK) {
    // Add the easy handle to the multi handle to prepare operation.
    if (curl_multi_add_handle(curl_multi_, curl_) == CURLM_OK) {
      return true;
    }
    response_->set_sdk_error_code(CURLE_FAILED_INIT);
    set_canceled(true);
    return false;
  } else {
    // If any error happens during the setup, we do not perform http request and
    // return immediately instead.
    response_->set_sdk_error_code(err_code_);
    set_canceled(true);
    return false;
  }
}

TransportCurl::TransportCurl()
    : is_async_(false), running_transfers_(0), running_transfers_semaphore_(0) {
  curl_ = util::CreateCurlPtr();
  assert(curl_ != nullptr);  // Failed to get curl pointer.  Something is wrong.
}

TransportCurl::~TransportCurl() {
  WaitForAllTransfersToComplete();
  util::DestroyCurlPtr(curl_);
}

// static
void CurlThread::FailCanceledPerform(const TransportCurlActionData& action) {
  if (action.controller) {
    action.controller->set_transferring(false);
  }
  action.response->set_status(rest::util::HttpNoContent);
  if (action.transport->is_async()) {
    action.transport->SignalTransferComplete();
    action.request->MarkFailed();
    action.response->MarkFailed();
  } else {
    action.request->MarkFailed();
    action.response->MarkFailed();
    action.transport->SignalTransferComplete();
  }
}

CurlThread::CurlThread()
    : curl_multi_(curl_multi_init()), quitting_(false), wakeup_failed_(false) {
  FIREBASE_ASSERT_MESSAGE(curl_multi_ != nullptr,
                          "curl multi handle failed to initialize");
  // Normally we would use make_new() here, but this is not a std::unique_ptr
  // and make_new() isn't supported by all targets we build for
  // NOLINTNEXTLINE
  background_thread_.reset(new Thread(ProcessRequests, this));  // NOLINT
}

CurlThread::~CurlThread() {
  {
    MutexLock lock(mutex_);
    quitting_ = true;
    action_data_queue_.push_back(TransportCurlActionData::Quit());
  }
  Wakeup();
  background_thread_->Join();
}

void CurlThread::Wakeup() {
  CURLMcode code = curl_multi_wakeup(curl_multi_.get());
  if (code != CURLM_OK) {
    wakeup_failed_.store(true, std::memory_order_release);
    LogWarning("curl_multi_wakeup failed with error code (%d)", code);
  }
}

bool CurlThread::SchedulePerformIfNotCanceled(
    const TransportCurlActionData& action_data,
    const std::atomic<bool>* canceled) {
  {
    MutexLock lock(mutex_);
    if (quitting_ || canceled->load(std::memory_order_acquire)) {
      return false;
    }
    action_data_queue_.push_back(action_data);
  }
  Wakeup();
  return true;
}

void CurlThread::ScheduleAction(const TransportCurlActionData& action_data) {
  {
    MutexLock lock(mutex_);
    action_data_queue_.push_back(action_data);
  }
  Wakeup();
}

void CurlThread::CancelTransport(TransportCurl* transport_curl,
                                 std::atomic<bool>* canceled) {
  {
    MutexLock lock(mutex_);
    canceled->store(true, std::memory_order_release);
    for (auto it = transport_by_response_.begin();
         it != transport_by_response_.end(); ++it) {
      BackgroundTransportCurl* transport = it->second;
      if (transport->transport_curl() == transport_curl) {
        action_data_queue_.push_back(TransportCurlActionData::Cancel(
            transport_curl, it->first, transport->curl()));
      }
    }
  }
  Wakeup();
}

void CurlThread::CancelRequest(TransportCurl* transport_curl,
                               Response* response, CURL* curl) {
  std::vector<TransportCurlActionData> removed_performs;
  bool should_wakeup = false;
  {
    MutexLock lock(mutex_);
    // Remove any actions that are queued for this transfer before scheduling
    // the cancellation.
    auto it = action_data_queue_.begin();
    while (it != action_data_queue_.end()) {
      if (!(it->transport == transport_curl && it->response == response &&
            it->curl == curl)) {
        ++it;
        continue;
      }
      switch (it->action) {
        case kRequestedActionPerform:
          removed_performs.push_back(*it);
          FIREBASE_CASE_FALLTHROUGH;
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
    // Make sure the transfer is currently running.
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
      should_wakeup = true;
    }
  }
  if (should_wakeup) {
    Wakeup();
  }
  for (const TransportCurlActionData& action : removed_performs) {
    FailCanceledPerform(action);
  }
}

bool CurlThread::TryPopAction(TransportCurlActionData* data) {
  MutexLock lock(mutex_);
  if (action_data_queue_.empty()) {
    return false;
  }
  assert(data);
  *data = action_data_queue_.front();
  action_data_queue_.pop_front();
  return true;
}

bool CurlThread::QueueIsEmpty() {
  MutexLock lock(mutex_);
  return action_data_queue_.empty();
}

BackgroundTransportCurl* CurlThread::RemoveTransfer(Response* response) {
  MutexLock lock(mutex_);
  auto it = transport_by_response_.find(response);
  if (it == transport_by_response_.end()) return nullptr;
  BackgroundTransportCurl* transport = it->second;
  transport_by_response_.erase(it);
  return transport;
}

// The libcurl multi interface, which allows for multiple asynchronous
// transfers, requires polling to determine when transfers are complete so
// that the response may be marked completed. The polling and callbacks occur
// in this thread which is started when InitTransportCurl is called.
void CurlThread::ProcessRequests() {
  int expected_running_handles = 0;
  bool quit = false;
  // This will not quit until all transfers complete or are canceled and the
  // queue has been drained.
  while (!(quit && expected_running_handles == 0 && QueueIsEmpty())) {
    // Consume queued transfer requests without blocking.
    TransportCurlActionData action_data;
    while (TryPopAction(&action_data)) {
      // Act on the data.
      switch (action_data.action) {
        case kRequestedActionPerform: {
          BackgroundTransportCurl* transport = nullptr;
          {
            MutexLock lock(mutex_);
            if (!quit && !quitting_ && !action_data.transport->is_canceled()) {
              transport = new BackgroundTransportCurl(
                  curl_multi_.get(), action_data.curl, action_data.request,
                  action_data.response, &mutex_, action_data.controller,
                  action_data.transport,
                  [](BackgroundTransportCurl* background_transport,
                     void* data) {
                    reinterpret_cast<CurlThread*>(data)->RemoveTransfer(
                        background_transport->response());
                  },
                  this);
              assert(transport->response());
              transport_by_response_[transport->response()] = transport;
            }
          }
          if (!transport) {
            FailCanceledPerform(action_data);
            break;
          }
          if (transport->PerformBackground(action_data.request)) {
            expected_running_handles++;
          } else {
            delete transport;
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
          MutexLock lock(mutex_);
          auto it = transport_by_response_.find(action_data.response);
          if (it != transport_by_response_.end()) {
            curl_easy_pause(it->second->curl(), CURLPAUSE_ALL);
          }
          break;
        }
        case kRequestedActionResume: {
          MutexLock lock(mutex_);
          auto it = transport_by_response_.find(action_data.response);
          if (it != transport_by_response_.end()) {
            curl_easy_pause(it->second->curl(), CURLPAUSE_CONT);
          }
          break;
        }
        case kRequestedActionQuit: {
          quit = true;
          std::vector<BackgroundTransportCurl*> to_cancel;
          {
            MutexLock lock(mutex_);
            quitting_ = true;
            to_cancel.reserve(transport_by_response_.size());
            for (auto& entry : transport_by_response_) {
              to_cancel.push_back(entry.second);
            }
            transport_by_response_.clear();
          }
          for (BackgroundTransportCurl* transport : to_cancel) {
            transport->set_canceled(true);
            delete transport;
            expected_running_handles--;
          }
          break;
        }
      }
    }

    // Update controllers with transfer status.
    {
      MutexLock lock(mutex_);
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

    if (expected_running_handles > 0) {
      int running_handles = 0;
      curl_multi_perform(curl_multi_.get(), &running_handles);

      if (expected_running_handles != running_handles) {
        // Some transfers completed.
        int message_count = 0;
        CURLMsg* message = nullptr;
        while ((message =
                    curl_multi_info_read(curl_multi_.get(), &message_count))) {
          switch (message->msg) {
            case CURLMSG_DONE: {
              CURL* handle = message->easy_handle;

              // Get the response object and clean up the easy handle.
              char* char_pointer = nullptr;
              curl_easy_getinfo(handle, CURLINFO_PRIVATE, &char_pointer);
              curl_multi_remove_handle(curl_multi_.get(), handle);
              BackgroundTransportCurl* transport =
                  reinterpret_cast<BackgroundTransportCurl*>(char_pointer);

              if (message->data.result != CURLE_OK) {
                transport->response()->set_sdk_error_code(message->data.result);
              }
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
    }

    if (quit && expected_running_handles == 0) {
      continue;
    }
    if (!QueueIsEmpty()) {
      continue;
    }

    int poll_timeout_ms = kIdlePollTimeoutMs;
    if (wakeup_failed_.load(std::memory_order_acquire)) {
      poll_timeout_ms = kWakeupFallbackPollMs;
    } else if (expected_running_handles > 0) {
      long curl_timeout_ms = -1;  // NOLINT
      if (curl_multi_timeout(curl_multi_.get(), &curl_timeout_ms) == CURLM_OK &&
          curl_timeout_ms >= 0) {
        poll_timeout_ms = static_cast<int>(
            std::min<long>(curl_timeout_ms, kIdlePollTimeoutMs));  // NOLINT
      }
    }
    CURLMcode poll_code = curl_multi_poll(curl_multi_.get(), nullptr, 0,
                                          poll_timeout_ms, nullptr);
    if (poll_code != CURLM_OK) {
      LogWarning("curl_multi_poll failed with error code (%d)", poll_code);
      internal::Sleep(kPollFailureBackoffMs);
    }
  }
}

void CurlThread::ProcessRequests(void* thread) {
  reinterpret_cast<CurlThread*>(thread)->ProcessRequests();
}

void TransportCurl::PerformInternal(
    Request* request, Response* response,
    flatbuffers::unique_ptr<Controller>* controller_out) {
  ControllerCurl* controller =
      controller_out
          ? new ControllerCurl(this,
                               (request->options().method == util::kGet)
                                   ? kTransferDirectionDownload
                                   : kTransferDirectionUpload,
                               response)
          : nullptr;
  if (controller) controller->set_transferring(true);
  if (controller_out) {
    // Normally we would use make_new() here, but this is not a std::unique_ptr
    // and make_new() isn't supported by all targets we build for
    controller_out->reset(controller);  // NOLINT
  }
  {
    MutexLock lock(running_transfers_mutex_);
    running_transfers_++;
  }
  TransportCurlActionData action_data = TransportCurlActionData::Perform(
      this, request, response, reinterpret_cast<CURL*>(curl_), controller);
  if (!g_curl_thread->SchedulePerformIfNotCanceled(action_data, &canceled_)) {
    CurlThread::FailCanceledPerform(action_data);
    return;
  }

  // TODO(b/67899466): Remove this once we transition to exclusively
  // asynchronous curl requests.
  if (!is_async_) WaitForAllTransfersToComplete();
}

void TransportCurl::Cancel() {
  if (g_curl_thread) {
    g_curl_thread->CancelTransport(this, &canceled_);
  } else {
    canceled_.store(true, std::memory_order_release);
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

void TransportCurl::SignalTransferComplete() {
  MutexLock lock(running_transfers_mutex_);
  if (running_transfers_) {
    running_transfers_--;
    running_transfers_semaphore_.Post();
  }
}

void TransportCurl::WaitForAllTransfersToComplete() {
  for (;;) {
    bool transfers_complete = false;
    {
      MutexLock lock(running_transfers_mutex_);
      transfers_complete = running_transfers_ == 0;
    }
    if (transfers_complete) break;
    running_transfers_semaphore_.Wait();
  }
}

}  // namespace rest
}  // namespace firebase
