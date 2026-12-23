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

#include <algorithm>
#include <cstring>
#include <optional>
#include <unordered_map>

#include "app/http/websocket.h"

namespace firebase {
namespace http {
namespace {

struct WebSocketRegistry {
  std::mutex mutex;
  std::unordered_map<int64_t, std::shared_ptr<WebSocketOperation>> sockets;
};

WebSocketRegistry& GetWebSocketRegistry() {
  static auto* registry = new WebSocketRegistry();
  return *registry;
}

std::atomic<int64_t>& KeepaliveIntervalMs() {
  static std::atomic<int64_t> interval_ms{
      static_cast<int64_t>(kWebSocketKeepaliveSeconds) * 1000};
  return interval_ms;
}

std::atomic<int64_t>& PongTimeoutMs() {
  static std::atomic<int64_t> timeout_ms{
      static_cast<int64_t>(kWebSocketPongTimeoutSeconds) * 1000};
  return timeout_ms;
}

std::atomic<int64_t>& CloseReplyTimeoutMs() {
  static std::atomic<int64_t> timeout_ms{
      static_cast<int64_t>(kWebSocketCloseReplyTimeoutSeconds) * 1000};
  return timeout_ms;
}

std::atomic<int64_t>& DestroyLingerTimeoutMs() {
  static std::atomic<int64_t> timeout_ms{
      static_cast<int64_t>(kWebSocketDestroyLingerSeconds) * 1000};
  return timeout_ms;
}

// Ensures `text` is valid UTF-8 and truncates it to at most `max_bytes` without
// splitting a multi-byte UTF-8 sequence.
std::string TruncateUtf8Reason(std::string_view text, size_t max_bytes) {
  std::string valid = ToValidUtf8(text);
  if (valid.size() <= max_bytes) {
    return valid;
  }
  size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(valid[cut]) & 0xC0) == 0x80) {
    --cut;
  }
  valid.resize(cut);
  return valid;
}

bool IsWsOrWssUrl(std::string_view url) {
  for (unsigned char ch : url) {
    if (ch <= 0x20 || ch == 0x7F) {
      return false;
    }
  }
  for (std::string_view scheme :
       {std::string_view("ws://"), std::string_view("wss://")}) {
    if (url.size() > scheme.size() &&
        AsciiEqualsIgnoreCase(url.substr(0, scheme.size()), scheme)) {
      return true;
    }
  }
  return false;
}

// Splits a comma separated subprotocol list. Returns nullopt if an entry is
// not a token.
std::optional<std::vector<std::string>> ParseSubprotocols(
    std::string_view list) {
  std::vector<std::string> subprotocols;
  if (TrimAsciiWhitespace(list).empty()) {
    return subprotocols;
  }
  while (true) {
    size_t comma = list.find(',');
    std::string_view entry = TrimAsciiWhitespace(list.substr(0, comma));
    if (!IsValidHeaderName(entry)) {
      return std::nullopt;
    }
    subprotocols.emplace_back(entry);
    if (comma == std::string_view::npos) {
      return subprotocols;
    }
    list.remove_prefix(comma + 1);
  }
}

// The armed events to post once `mutex` is released.
struct PendingEvents {
  bool open = false;
  bool receive = false;
  bool send_space = false;

  void Post(int64_t handle) const {
    if (open) {
      PostCompletionEvent(handle, kHttpEventWebSocketOpen);
    }
    if (receive) {
      PostCompletionEvent(handle, kHttpEventWebSocketReceive);
    }
    if (send_space) {
      PostCompletionEvent(handle, kHttpEventWebSocketSendSpace);
    }
  }
};

// Disarms every armed event of `ws`. Requires `ws->mutex`.
PendingEvents TakeAllArmedEvents(WebSocketOperation* ws) {
  PendingEvents events;
  events.open = ws->open_armed;
  events.receive = ws->receive_armed;
  events.send_space = ws->send_space_armed;
  ws->open_armed = false;
  ws->receive_armed = false;
  ws->send_space_armed = false;
  return events;
}

bool IsFinished(const WebSocketOperation& ws) {
  return ws.state == kWebSocketClosed || ws.state == kWebSocketAborted;
}

// Drops everything queued and detaches the backend. Requires `ws->mutex`.
void ReleaseQueuesAndHooks(WebSocketOperation* ws) {
  ws->send_queue.clear();
  ws->send_queue_bytes = 0;
  ws->send_partial = WebSocketMessage();
  ws->send_partial_active = false;
  ws->on_outgoing_available = nullptr;
  ws->on_receive_space_available = nullptr;
  ws->on_cancel = nullptr;
  ws->on_destroy_linger = nullptr;
}

void CancelWebSocket(const std::shared_ptr<WebSocketOperation>& ws) {
  if (!ws) {
    return;
  }
  std::function<void()> cancel_hook;
  PendingEvents events;
  {
    std::lock_guard<std::mutex> lock(ws->mutex);
    if (IsFinished(*ws)) {
      return;
    }
    ws->state = kWebSocketAborted;
    ws->error_class = kHttpErrorCanceled;
    cancel_hook = std::move(ws->on_cancel);
    ws->receive_queue.clear();
    ws->receive_queue_bytes = 0;
    ws->receive_offset = 0;
    ReleaseQueuesAndHooks(ws.get());
    events = TakeAllArmedEvents(ws.get());
  }
  if (cancel_hook) {
    cancel_hook();
  }
  events.Post(ws->id);
}

}  // namespace

void WebSocketOperation::MarkOpen(std::string_view subprotocol) {
  PendingEvents events;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (state != kWebSocketConnecting) {
      return;
    }
    state = kWebSocketOpen;
    negotiated_subprotocol.assign(subprotocol.data(), subprotocol.size());
    events.open = open_armed;
    open_armed = false;
  }
  events.Post(id);
}

namespace {

// Appends `piece` to the receive queue of `ws`. Returns true when the queue is
// now at or above its bound.
bool QueueReceived(WebSocketOperation* ws, WebSocketMessage piece) {
  PendingEvents events;
  bool full = false;
  {
    std::lock_guard<std::mutex> lock(ws->mutex);
    if (IsFinished(*ws) || ws->peer_closed || ws->destroyed) {
      return false;
    }
    ws->receive_queue_bytes += piece.data.size();
    ws->receive_queue.push_back(std::move(piece));
    full = ws->receive_queue_bytes >= kMaxWebSocketReceiveQueueBytes;
    if (full) {
      ws->receive_backend_paused = true;
    }
    events.receive = ws->receive_armed;
    ws->receive_armed = false;
  }
  events.Post(ws->id);
  return full;
}

}  // namespace

bool WebSocketOperation::PushReceivedData(WebSocketMessageType type,
                                          const uint8_t* data, size_t size,
                                          bool end_of_message) {
  // An empty piece that does not end the message carries nothing.
  if (size == 0 && !end_of_message) {
    return false;
  }
  WebSocketMessage piece;
  piece.type = type;
  if (size > 0) {
    piece.data.assign(data, data + size);
  }
  piece.end_of_message = end_of_message;
  return QueueReceived(this, std::move(piece));
}

bool WebSocketOperation::PushReceivedMessage(WebSocketMessageType type,
                                             std::vector<uint8_t> data) {
  WebSocketMessage message;
  message.type = type;
  message.data = std::move(data);
  return QueueReceived(this, std::move(message));
}

void WebSocketOperation::MarkPeerClosed(int32_t code, std::string_view reason) {
  PendingEvents events;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (IsFinished(*this) || peer_closed) {
      return;
    }
    peer_closed = true;
    close_code = code > 0 ? code : kWebSocketCloseNoStatus;
    close_reason.assign(reason.data(), reason.size());
    if (state == kWebSocketOpen) {
      state = kWebSocketCloseReceived;
    }
    events.receive = receive_armed;
    receive_armed = false;
  }
  events.Post(id);
}

void WebSocketOperation::MarkClosed() {
  PendingEvents events;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (IsFinished(*this)) {
      return;
    }
    state = kWebSocketClosed;
    ReleaseQueuesAndHooks(this);
    events = TakeAllArmedEvents(this);
  }
  events.Post(id);
}

void WebSocketOperation::MarkFailed(std::string_view message,
                                    HttpErrorClass failure_class) {
  PendingEvents events;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (IsFinished(*this)) {
      return;
    }
    state = kWebSocketAborted;
    error_class =
        failure_class == kHttpErrorNone ? kHttpErrorOther : failure_class;
    error_message.assign(message.data(), message.size());
    ReleaseQueuesAndHooks(this);
    events = TakeAllArmedEvents(this);
  }
  events.Post(id);
}

WebSocketOperation::Outgoing WebSocketOperation::PopOutgoing() {
  Outgoing out;
  PendingEvents events;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (IsFinished(*this)) {
      return out;
    }
    if (!send_queue.empty()) {
      out.kind = Outgoing::kMessage;
      out.message = std::move(send_queue.front());
      send_queue.pop_front();
      send_queue_bytes -= out.message.data.size();
      if (send_space_armed && send_queue_bytes < kMaxWebSocketSendQueueBytes) {
        send_space_armed = false;
        events.send_space = true;
      }
    } else if (close_requested && !close_popped) {
      close_popped = true;
      out.kind = Outgoing::kClose;
      out.close_code = local_close_code;
      out.close_reason = local_close_reason;
    }
  }
  events.Post(id);
  return out;
}

std::shared_ptr<WebSocketOperation> FindWebSocket(int64_t handle) {
  auto& reg = GetWebSocketRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  auto it = reg.sockets.find(handle);
  return it != reg.sockets.end() ? it->second : nullptr;
}

void CancelAllWebSockets() {
  std::vector<std::shared_ptr<WebSocketOperation>> snapshot;
  {
    auto& reg = GetWebSocketRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    snapshot.reserve(reg.sockets.size());
    for (auto& kv : reg.sockets) {
      snapshot.push_back(std::move(kv.second));
    }
    reg.sockets.clear();
  }
  for (const auto& ws : snapshot) {
    CancelWebSocket(ws);
  }
}

std::chrono::milliseconds WebSocketKeepaliveInterval() {
  return std::chrono::milliseconds(
      KeepaliveIntervalMs().load(std::memory_order_relaxed));
}

void SetWebSocketKeepaliveIntervalForTesting(
    std::chrono::milliseconds interval) {
  KeepaliveIntervalMs().store(interval.count(), std::memory_order_relaxed);
}

std::chrono::milliseconds WebSocketPongTimeout() {
  return std::chrono::milliseconds(
      PongTimeoutMs().load(std::memory_order_relaxed));
}

void SetWebSocketPongTimeoutForTesting(std::chrono::milliseconds timeout) {
  PongTimeoutMs().store(timeout.count(), std::memory_order_relaxed);
}

std::chrono::milliseconds WebSocketCloseReplyTimeout() {
  return std::chrono::milliseconds(
      CloseReplyTimeoutMs().load(std::memory_order_relaxed));
}

void SetWebSocketCloseReplyTimeoutForTesting(
    std::chrono::milliseconds timeout) {
  CloseReplyTimeoutMs().store(timeout.count(), std::memory_order_relaxed);
}

std::chrono::milliseconds WebSocketDestroyLingerTimeout() {
  return std::chrono::milliseconds(
      DestroyLingerTimeoutMs().load(std::memory_order_relaxed));
}

void SetWebSocketDestroyLingerTimeoutForTesting(
    std::chrono::milliseconds timeout) {
  DestroyLingerTimeoutMs().store(timeout.count(), std::memory_order_relaxed);
}

}  // namespace http

int64_t WebSocketCreateInternal(const char* url, const char* headers_packed,
                                const char* subprotocols,
                                const char* proxy_url) {
  auto ws = std::make_shared<http::WebSocketOperation>();
  ws->url = url != nullptr ? url : "";
  if (proxy_url != nullptr) {
    ws->proxy_url = proxy_url;
  }

  std::string validation_error;
  if (!http::IsWsOrWssUrl(ws->url)) {
    validation_error = "Unsupported URI scheme; only ws and wss are allowed.";
  } else if (headers_packed != nullptr && headers_packed[0] != '\0' &&
             !http::TryParsePackedHeaders(headers_packed,
                                          &ws->request_headers)) {
    validation_error = "Invalid WebSocket request header.";
  } else if (subprotocols != nullptr) {
    auto parsed = http::ParseSubprotocols(subprotocols);
    if (parsed) {
      ws->subprotocols = std::move(*parsed);
    } else {
      validation_error = "Invalid WebSocket subprotocol.";
    }
  }

  ws->id = http::AllocateTransportHandle();
  {
    auto& reg = http::GetWebSocketRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    reg.sockets.emplace(ws->id, ws);
  }
  if (!validation_error.empty()) {
    ws->MarkFailed(validation_error, http::kHttpErrorInvalidRequest);
  }
  return ws->id;
}

void WebSocketConnectInternal(int64_t handle) {
  auto ws = http::FindWebSocket(handle);
  if (!ws) {
    return;
  }
  if (ws->started.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(ws->mutex);
    if (ws->state != http::kWebSocketConnecting) {
      return;
    }
  }
  http::StartPlatformWebSocket(ws);
}

int32_t WebSocketPollOpenInternal(int64_t handle) {
  auto ws = http::FindWebSocket(handle);
  if (!ws) {
    return -1;
  }
  std::lock_guard<std::mutex> lock(ws->mutex);
  switch (ws->state) {
    case http::kWebSocketConnecting:
      ws->open_armed = true;
      return 0;
    case http::kWebSocketOpen:
    case http::kWebSocketCloseSent:
    case http::kWebSocketCloseReceived:
      return 1;
    case http::kWebSocketClosed:
    case http::kWebSocketAborted:
      return -1;
  }
  return -1;
}

std::string WebSocketGetSubprotocolInternal(int64_t handle) {
  auto ws = http::FindWebSocket(handle);
  if (!ws) {
    return std::string();
  }
  std::lock_guard<std::mutex> lock(ws->mutex);
  return http::ToValidUtf8(ws->negotiated_subprotocol);
}

int32_t WebSocketTrySendInternal(int64_t handle, int32_t message_type,
                                 void* data, int32_t length,
                                 bool end_of_message) {
  if (length < 0 || (length > 0 && data == nullptr) ||
      (message_type != http::kWebSocketText &&
       message_type != http::kWebSocketBinary)) {
    return -1;
  }
  auto ws = http::FindWebSocket(handle);
  if (!ws) {
    return -1;
  }

  std::function<void()> notify_backend;
  {
    std::lock_guard<std::mutex> lock(ws->mutex);
    bool can_send = ws->state == http::kWebSocketOpen ||
                    ws->state == http::kWebSocketCloseReceived;
    if (!can_send || ws->close_requested) {
      return -1;
    }
    if (ws->send_queue_bytes >= http::kMaxWebSocketSendQueueBytes) {
      ws->send_space_armed = true;
      return 0;
    }
    http::WebSocketMessage& partial = ws->send_partial;
    if (!ws->send_partial_active) {
      partial.type = static_cast<http::WebSocketMessageType>(message_type);
      partial.data.clear();
      ws->send_partial_active = true;
    }
    const auto* bytes = static_cast<const uint8_t*>(data);
    partial.data.insert(partial.data.end(), bytes, bytes + length);
    if (end_of_message) {
      ws->send_queue_bytes += partial.data.size();
      ws->send_queue.push_back(std::move(partial));
      partial = http::WebSocketMessage();
      ws->send_partial_active = false;
      notify_backend = ws->on_outgoing_available;
    }
  }
  if (notify_backend) {
    notify_backend();
  }
  return 1;
}

int64_t WebSocketTryReceiveInternal(int64_t handle, void* dest,
                                    int32_t max_length) {
  if (max_length < 0 || (max_length > 0 && dest == nullptr)) {
    return http::kWebSocketReceiveError;
  }
  auto ws = http::FindWebSocket(handle);
  if (!ws) {
    return http::kWebSocketReceiveError;
  }

  int64_t result = 0;
  std::function<void()> resume_backend;
  {
    std::lock_guard<std::mutex> lock(ws->mutex);
    if (ws->receive_queue.empty()) {
      if (ws->state == http::kWebSocketAborted) {
        return http::kWebSocketReceiveError;
      }
      // After the caller asked to close, "closed" is reported only once the
      // transport is gone, so the caller can rely on the final state.
      if (ws->state == http::kWebSocketClosed ||
          (ws->peer_closed && !ws->close_requested)) {
        return http::kWebSocketReceiveClosed;
      }
      ws->receive_armed = true;
      return http::kWebSocketReceiveWouldBlock;
    }

    // Copy from consecutive entries of the front message until `dest` is
    // full, the message ends, or nothing more of it has arrived.
    const size_t capacity = static_cast<size_t>(max_length);
    const http::WebSocketMessageType type = ws->receive_queue.front().type;
    size_t copied = 0;
    bool end_of_message = false;
    while (!ws->receive_queue.empty()) {
      http::WebSocketMessage& front = ws->receive_queue.front();
      size_t count =
          (std::min)(capacity - copied, front.data.size() - ws->receive_offset);
      if (count > 0) {
        std::memcpy(static_cast<uint8_t*>(dest) + copied,
                    front.data.data() + ws->receive_offset, count);
      }
      ws->receive_offset += count;
      copied += count;
      if (ws->receive_offset < front.data.size()) {
        break;
      }
      end_of_message = front.end_of_message;
      ws->receive_queue.pop_front();
      ws->receive_offset = 0;
      if (end_of_message || copied == capacity) {
        break;
      }
    }
    ws->receive_queue_bytes -= copied;
    result = static_cast<int64_t>(copied) << 8;
    if (type == http::kWebSocketBinary) {
      result |= http::kWebSocketReceiveBinary;
    }
    if (end_of_message) {
      result |= http::kWebSocketReceiveEndOfMessage;
    }
    if (ws->receive_backend_paused &&
        ws->receive_queue_bytes <= http::kLowWaterWebSocketReceiveBytes) {
      ws->receive_backend_paused = false;
      resume_backend = ws->on_receive_space_available;
    }
  }
  if (resume_backend) {
    resume_backend();
  }
  return result;
}

void WebSocketCloseInternal(int64_t handle, int32_t code, const char* reason) {
  auto ws = http::FindWebSocket(handle);
  if (!ws) {
    return;
  }
  std::function<void()> notify_backend;
  bool cancel = false;
  {
    std::lock_guard<std::mutex> lock(ws->mutex);
    if (ws->state == http::kWebSocketConnecting) {
      cancel = true;
    } else if ((ws->state == http::kWebSocketOpen ||
                ws->state == http::kWebSocketCloseReceived) &&
               !ws->close_requested) {
      ws->close_requested = true;
      ws->local_close_code = code > 0 ? code : 0;
      ws->local_close_reason = http::TruncateUtf8Reason(
          reason != nullptr ? std::string_view(reason) : std::string_view(),
          http::kMaxWebSocketCloseReasonBytes);
      // A message the caller never finished cannot be sent.
      ws->send_partial = http::WebSocketMessage();
      ws->send_partial_active = false;
      if (ws->state == http::kWebSocketOpen) {
        ws->state = http::kWebSocketCloseSent;
      }
      notify_backend = ws->on_outgoing_available;
    }
  }
  if (cancel) {
    http::CancelWebSocket(ws);
  } else if (notify_backend) {
    notify_backend();
  }
}

int32_t WebSocketGetStateInternal(int64_t handle) {
  auto ws = http::FindWebSocket(handle);
  if (!ws) {
    return http::kWebSocketAborted;
  }
  std::lock_guard<std::mutex> lock(ws->mutex);
  return static_cast<int32_t>(ws->state);
}

int32_t WebSocketGetCloseCodeInternal(int64_t handle) {
  auto ws = http::FindWebSocket(handle);
  if (!ws) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(ws->mutex);
  return ws->close_code;
}

std::string WebSocketGetCloseReasonInternal(int64_t handle) {
  auto ws = http::FindWebSocket(handle);
  if (!ws) {
    return std::string();
  }
  std::lock_guard<std::mutex> lock(ws->mutex);
  return http::ToValidUtf8(ws->close_reason);
}

std::string WebSocketGetErrorInternal(int64_t handle) {
  auto ws = http::FindWebSocket(handle);
  if (!ws) {
    return std::string();
  }
  std::lock_guard<std::mutex> lock(ws->mutex);
  return http::ToValidUtf8(ws->error_message);
}

int32_t WebSocketGetErrorClassInternal(int64_t handle) {
  auto ws = http::FindWebSocket(handle);
  if (!ws) {
    return http::kHttpErrorOther;
  }
  std::lock_guard<std::mutex> lock(ws->mutex);
  return static_cast<int32_t>(ws->error_class);
}

void WebSocketCancelInternal(int64_t handle) {
  http::CancelWebSocket(http::FindWebSocket(handle));
}

void WebSocketDestroyInternal(int64_t handle) {
  std::shared_ptr<http::WebSocketOperation> ws;
  {
    auto& reg = http::GetWebSocketRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    auto it = reg.sockets.find(handle);
    if (it != reg.sockets.end()) {
      ws = std::move(it->second);
      reg.sockets.erase(it);
    }
  }
  if (!ws) {
    return;
  }

  bool should_linger = false;
  std::function<void()> linger_hook;
  {
    std::lock_guard<std::mutex> lock(ws->mutex);
    if (http::IsFinished(*ws)) {
      return;
    }
    ws->destroyed = true;
    ws->receive_queue.clear();
    ws->receive_queue_bytes = 0;
    ws->receive_offset = 0;
    ws->receive_backend_paused = false;
    ws->send_partial = http::WebSocketMessage();
    ws->send_partial_active = false;
    http::TakeAllArmedEvents(ws.get());

    should_linger = ws->state != http::kWebSocketConnecting &&
                    (ws->close_requested || !ws->send_queue.empty());
    if (should_linger) {
      if (!ws->close_requested) {
        ws->close_requested = true;
        ws->local_close_code = 1001;
        ws->local_close_reason.clear();
        if (ws->state == http::kWebSocketOpen) {
          ws->state = http::kWebSocketCloseSent;
        }
      }
      linger_hook = std::move(ws->on_destroy_linger);
    }
  }
  if (!should_linger) {
    http::CancelWebSocket(ws);
    return;
  }
  if (linger_hook) {
    linger_hook();
  }
}

}  // namespace firebase
