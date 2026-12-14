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

#ifndef FIREBASE_APP_REST_CONTROLLER_CURL_H_
#define FIREBASE_APP_REST_CONTROLLER_CURL_H_

#include <atomic>
#include <cstdint>
#include <memory>

#include "app/rest/controller_interface.h"

namespace firebase {
namespace rest {

class TransportCurl;

// Enum used by ControllerCurl to determine whether the controller is operating
// on an upload or a download.
enum TransferDirection {
  kTransferDirectionUpload,
  kTransferDirectionDownload,
};

namespace internal {

// Shared lock-free state between ControllerCurl and CurlThread for a single
// transfer identified by monotonic `transfer_id`.
struct ControllerState {
  ControllerState(TransferDirection dir, uint64_t id)
      : direction(dir), transfer_id(id) {}

  const TransferDirection direction;
  const uint64_t transfer_id;
  std::atomic<bool> transferring{true};
  std::atomic<bool> is_paused{false};
  std::atomic<int64_t> bytes_transferred{0};
  std::atomic<int64_t> transfer_size{0};

  // Monotonically updates progress counters via atomic CAS max (ignoring -1).
  void UpdateBytesTransferred(int64_t value);
  void UpdateTransferSize(int64_t value);
};

}  // namespace internal

// An implementation of a Controller that controls a running curl
// operation. This can be used to monitor progress, pause, resume, or cancel a
// running operation.
class ControllerCurl : public Controller {
 public:
  // Transport is a non-owning pointer to the transport layer. The owner of
  // this class must ensure transport remains valid while controller methods
  // are invoked.
  ControllerCurl(TransportCurl* transport,
                 std::shared_ptr<internal::ControllerState> state);

  ~ControllerCurl() override = default;

  ControllerCurl(const ControllerCurl& other) = delete;
  ControllerCurl& operator=(const ControllerCurl& other) = delete;

  ControllerCurl(ControllerCurl&& other) noexcept;
  ControllerCurl& operator=(ControllerCurl&& other) noexcept;

  // Pauses whatever the handle is doing.
  bool Pause() override;

  // Resumes a paused operation.
  bool Resume() override;

  // Returns true if the operation is paused.
  bool IsPaused() override;

  // Cancels a request and disposes of any resources allocated as part of the
  // request.
  bool Cancel() override;

  // Returns a float in the range [0.0 - 1.0], representing the progress of the
  // operation so far, if known.
  float Progress() override;

  // Returns the number of bytes being transferred in this operation (either
  // upload or download).
  int64_t TransferSize() override;

  // Returns the number of bytes that have been transferred so far.
  int64_t BytesTransferred() override;

 private:
  TransportCurl* transport_ = nullptr;
  std::shared_ptr<internal::ControllerState> state_;
};

}  // namespace rest
}  // namespace firebase

#endif  // FIREBASE_APP_REST_CONTROLLER_CURL_H_
