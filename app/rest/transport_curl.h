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

#ifndef FIREBASE_APP_REST_TRANSPORT_CURL_H_
#define FIREBASE_APP_REST_TRANSPORT_CURL_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>

#include "app/rest/transport_interface.h"
#include "flatbuffers/stl_emulation.h"

namespace firebase {
namespace rest {

namespace internal {
class CurlRuntime;
class TransferTracker;
enum class PumpResult;

bool EnqueueCompletionTask(std::function<void()> task);
PumpResult PumpCompletionIfOnWorkerThread(std::chrono::milliseconds timeout);
}  // namespace internal

// This must be called before performing any curl operations. Calls to this
// function are reference counted, so it is safe to call multiple times.
void InitTransportCurl();
// This must be called when curl operations are complete to clean up remaining
// resources. This should be called once for every call to InitTransportCurl.
void CleanupTransportCurl();

// Implement the transport layer, based on curl library.
class TransportCurl : public Transport {
 public:
  TransportCurl();
  ~TransportCurl() override;

  TransportCurl(const TransportCurl&) = delete;
  TransportCurl& operator=(const TransportCurl&) = delete;

  // Sets whether this transport operation will be performed asynchronously.
  // This should only be modified when an operation on this transport is not
  // currently running.
  // NOTE: This should be set once before starting any transfers.
  void set_is_async(bool is_async) { is_async_ = is_async; }
  bool is_async() const { return is_async_; }

  // Perform an HTTP request and put the result in response.
  // If a controller pointer is provided, it will be populated with a controller
  // that can pause, resume, cancel, and query the status of the transfer. The
  // caller owns the returned controller.
  //
  // When the transfer completes, Request::MarkCompleted / MarkFailed and
  // Response::MarkCompleted / MarkFailed are called. In synchronous mode,
  // completion executes on the calling thread before PerformInternal returns.
  // In asynchronous mode, completion executes off CurlThread on a dedicated
  // FIFO worker thread. This call does not take ownership of request or
  // response; both must remain valid until completion runs or this
  // TransportCurl is destroyed.
  void PerformInternal(
      Request* request, Response* response,
      flatbuffers::unique_ptr<Controller>* controller_out) override;

 private:
  friend class ControllerCurl;

  // Used by ControllerCurl to cancel a running or queued transfer.
  void CancelRequest(uint64_t transfer_id);
  // Used by ControllerCurl to pause a running transfer.
  void PauseRequest(uint64_t transfer_id);
  // Used by ControllerCurl to resume a paused transfer.
  void ResumeRequest(uint64_t transfer_id);

  // Reverse destruction: body marks tracker_ destroyed, waits for CurlThread
  // I/O and any in-progress async completion on another thread, and destroys
  // curl_; then tracker_ drops; runtime_ drops last.
  std::shared_ptr<internal::CurlRuntime> runtime_;
  std::shared_ptr<internal::TransferTracker> tracker_;
  void* curl_;
  bool is_async_;
};

}  // namespace rest
}  // namespace firebase

#endif  // FIREBASE_APP_REST_TRANSPORT_CURL_H_
