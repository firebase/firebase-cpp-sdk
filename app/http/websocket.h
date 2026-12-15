/*
 * Copyright 2026 Google LLC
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

// Internal interface between the WebSocket bridge (`WebSocket*Internal` in
// `http_bridge.h`), the shared queueing code in `websocket_common.cc`, and the
// platform backends (`websocket_curl.cc`, `websocket_apple.mm`).
//
// The shared code owns every queue. A backend takes whole messages to send
// from `WebSocketOperation::PopOutgoing`. It hands received message data to
// `WebSocketOperation::PushReceivedData` as it arrives, or a whole message to
// `WebSocketOperation::PushReceivedMessage`. Fragmentation on the wire,
// answering pings, and keepalive pings are the backend's job.

#ifndef FIREBASE_APP_HTTP_WEBSOCKET_H_
#define FIREBASE_APP_HTTP_WEBSOCKET_H_

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/http/http_transport.h"

namespace firebase {
namespace http {

// Values returned by `WebSocketGetStateInternal`.
enum WebSocketState : int32_t {
  kWebSocketConnecting = 0,
  kWebSocketOpen = 1,
  // The caller asked to close; the peer's Close frame or the end of the
  // transport is still outstanding.
  kWebSocketCloseSent = 2,
  // The peer sent a Close frame and the caller has not asked to close yet.
  kWebSocketCloseReceived = 3,
  // The closing handshake finished and the transport is gone.
  kWebSocketClosed = 4,
  // Failed or canceled.
  kWebSocketAborted = 5,
};

enum WebSocketMessageType : int32_t {
  kWebSocketText = 1,
  kWebSocketBinary = 2,
};

// Whole messages queued for sending. A send is refused while the queue holds
// this much or more.
inline constexpr size_t kMaxWebSocketSendQueueBytes = 1024 * 1024;
// Received message data not yet handed to the caller. The backend stops
// reading from the network at or above the first value and resumes at or below
// the second.
inline constexpr size_t kMaxWebSocketReceiveQueueBytes = 4 * 1024 * 1024;
inline constexpr size_t kLowWaterWebSocketReceiveBytes = 2 * 1024 * 1024;
// Largest message that may be received, on every backend. Outgoing messages
// are not capped. NSURLSessionWebSocketTask only delivers whole messages and
// fails a receive above its `maximumMessageSize` (1 MiB unless raised), so
// that backend needs a bound. The curl backend enforces the same one so that
// behaviour does not depend on the platform.
inline constexpr size_t kMaxWebSocketMessageBytes = 16 * 1024 * 1024;
// The error every backend reports, with `kHttpErrorOther`, when a larger
// message arrives.
inline constexpr char kWebSocketMessageTooBigError[] =
    "Received a WebSocket message larger than 16 MiB.";
// A backend sends a ping after this long without traffic in either direction.
inline constexpr int kWebSocketKeepaliveSeconds = 45;
// How long a backend waits for a pong (or any other frame) after sending a
// keepalive ping before failing the socket with Timeout.
inline constexpr int kWebSocketPongTimeoutSeconds = 20;
// How long a backend waits for the peer's Close frame after sending our Close
// before ending the connection.
inline constexpr int kWebSocketCloseReplyTimeoutSeconds = 5;
// How long a backend lingers for the peer's Close after the handle was
// destroyed while a Close or whole messages were still queued.
inline constexpr int kWebSocketDestroyLingerSeconds = 2;

// RFC 6455 section 7.4.1 status codes the transport produces itself.
inline constexpr int32_t kWebSocketCloseNoStatus = 1005;
inline constexpr int32_t kWebSocketCloseMessageTooBig = 1009;
// Longest Close reason that fits a control frame next to the status code.
inline constexpr size_t kMaxWebSocketCloseReasonBytes = 123;

// Negative results of `WebSocketTryReceiveInternal`.
inline constexpr int64_t kWebSocketReceiveError = -1;
inline constexpr int64_t kWebSocketReceiveWouldBlock = -2;
inline constexpr int64_t kWebSocketReceiveClosed = -3;
// Flag bits in the low byte of a non-negative `WebSocketTryReceiveInternal`
// result.
inline constexpr int64_t kWebSocketReceiveEndOfMessage = 1;
inline constexpr int64_t kWebSocketReceiveBinary = 2;

struct WebSocketMessage {
  WebSocketMessageType type = kWebSocketText;
  std::vector<uint8_t> data;
  // Receive queue only: false when more data of the same message follows in
  // later entries.
  bool end_of_message = true;
};

// Shared state of one WebSocket, held by `std::shared_ptr` in the registry and
// by the backend so that canceling or destroying the handle never races with
// backend threads. Every method may be called from any thread.
struct WebSocketOperation {
  // What the backend has to put on the wire next.
  struct Outgoing {
    enum Kind { kNone, kMessage, kClose };
    Kind kind = kNone;
    // Set for `kMessage`.
    WebSocketMessage message;
    // Set for `kClose`. A `close_code` of 0 means a Close frame without a
    // status code.
    int32_t close_code = 0;
    std::string close_reason;
  };

  // Request, fixed at creation.
  int64_t id = 0;
  std::string url;
  std::vector<std::pair<std::string, std::string>> request_headers;
  std::vector<std::string> subprotocols;
  std::string proxy_url;

  // ---- Called by the backend ----------------------------------------------

  // The opening handshake succeeded. `negotiated_subprotocol` is empty when
  // the server selected none.
  void MarkOpen(std::string_view negotiated_subprotocol);

  // Queues received data of one message, in order. `end_of_message` marks the
  // last piece; a piece may be empty. `type` is the type of the message and is
  // the same for all of its pieces. Returns true when the receive queue is now
  // at or above `kMaxWebSocketReceiveQueueBytes`: the backend must stop
  // reading from the network until `on_receive_space_available` runs. Data
  // pushed after a failure, cancellation, or close is dropped.
  bool PushReceivedData(WebSocketMessageType type, const uint8_t* data,
                        size_t size, bool end_of_message);

  // Queues one whole received message. Same result as `PushReceivedData`.
  bool PushReceivedMessage(WebSocketMessageType type,
                           std::vector<uint8_t> data);

  // The peer's Close frame arrived. Pass `kWebSocketCloseNoStatus` when the
  // frame carried no status code. Messages queued before it are still
  // delivered. The shared code does not answer the frame: the reply is the
  // `kClose` that `PopOutgoing` returns once the caller asks to close.
  void MarkPeerClosed(int32_t code, std::string_view reason);

  // The peer's Close frame was received and the transport is gone. This is
  // the only transition to `kWebSocketClosed`. Use `MarkFailed` when the
  // transport ends without a Close frame from the peer.
  void MarkClosed();

  // The connection failed. Moves to `kWebSocketAborted`, drops queued outgoing
  // messages, keeps already-received messages readable, and wakes every waiter.
  // Ignored once the socket is closed, failed, or canceled.
  void MarkFailed(std::string_view message, HttpErrorClass error_class);

  // Takes the next thing to send: queued messages in order, then the Close
  // requested by the caller (returned once), otherwise `kNone`. Taking a
  // message frees send-queue space.
  Outgoing PopOutgoing();

  // Hooks set by the backend when it starts, run outside `mutex`, possibly on
  // the caller's thread. They are cleared when the socket closes, fails, or is
  // canceled.
  //   `on_outgoing_available`: `PopOutgoing` has something new.
  //   `on_receive_space_available`: the receive queue drained to the low-water
  //       mark after a push returned true.
  //   `on_cancel`: the socket was canceled; drop the transport at once without
  //       a closing handshake.
  //   `on_destroy_linger`: the handle was destroyed while whole messages or a
  //       Close were still queued; flush them, wait up to
  //       `kWebSocketDestroyLingerSeconds` for the peer's Close, then drop.
  std::function<void()> on_outgoing_available;
  std::function<void()> on_receive_space_available;
  std::function<void()> on_cancel;
  std::function<void()> on_destroy_linger;

  // ---- State, guarded by `mutex` -------------------------------------------

  mutable std::mutex mutex;
  WebSocketState state = kWebSocketConnecting;
  std::atomic<bool> started{false};
  std::string negotiated_subprotocol;

  // Send side. `send_partial` collects the fragments of the message the caller
  // is writing; only whole messages enter `send_queue`.
  std::deque<WebSocketMessage> send_queue;
  size_t send_queue_bytes = 0;
  WebSocketMessage send_partial;
  bool send_partial_active = false;
  bool close_requested = false;
  bool close_popped = false;
  int32_t local_close_code = 0;
  std::string local_close_reason;

  // Receive side. `receive_offset` counts the bytes of the front entry that
  // were already handed to the caller.
  std::deque<WebSocketMessage> receive_queue;
  size_t receive_offset = 0;
  size_t receive_queue_bytes = 0;
  bool receive_backend_paused = false;
  bool peer_closed = false;
  bool destroyed = false;
  int32_t close_code = 0;
  std::string close_reason;

  // Terminal failure.
  HttpErrorClass error_class = kHttpErrorNone;
  std::string error_message;

  // Events the caller asked for by polling.
  bool open_armed = false;
  bool receive_armed = false;
  bool send_space_armed = false;
};

// Returns the socket for `handle`, or null.
std::shared_ptr<WebSocketOperation> FindWebSocket(int64_t handle);

// Aborts and forgets every WebSocket. Called by `CancelAllOperations`.
void CancelAllWebSockets();

// Returns the next handle from the id space shared with HTTP operations.
// Defined in `http_transport_common.cc`.
int64_t AllocateTransportHandle();

// Starts the connection. Implemented once per backend. The backend sets the
// hooks, then reports through the `Mark*` methods.
void StartPlatformWebSocket(const std::shared_ptr<WebSocketOperation>& ws);

// The silence after which a backend sends a keepalive ping:
// `kWebSocketKeepaliveSeconds` unless a test changed it. Backends read it
// whenever they schedule the next ping.
std::chrono::milliseconds WebSocketKeepaliveInterval();
void SetWebSocketKeepaliveIntervalForTesting(
    std::chrono::milliseconds interval);

std::chrono::milliseconds WebSocketPongTimeout();
void SetWebSocketPongTimeoutForTesting(std::chrono::milliseconds timeout);

std::chrono::milliseconds WebSocketCloseReplyTimeout();
void SetWebSocketCloseReplyTimeoutForTesting(std::chrono::milliseconds timeout);

std::chrono::milliseconds WebSocketDestroyLingerTimeout();
void SetWebSocketDestroyLingerTimeoutForTesting(
    std::chrono::milliseconds timeout);

}  // namespace http
}  // namespace firebase

#endif  // FIREBASE_APP_HTTP_WEBSOCKET_H_
