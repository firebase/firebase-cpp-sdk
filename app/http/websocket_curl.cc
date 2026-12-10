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

// libcurl WebSocket backend.
//
// Every socket is an easy handle on one multi handle driven by one worker
// thread, so connecting, sending, and receiving never block each other.
// libcurl's callback model is used:
//   - Receiving: `CURLOPT_WRITEFUNCTION` gets pieces of frames and
//     `curl_ws_meta` describes them. Frames are reassembled into messages here.
//     Returning `CURL_WRITEFUNC_PAUSE` stops reading from the socket while the
//     shared receive queue is full.
//   - Sending: `CURLOPT_READFUNCTION` (with `CURLOPT_UPLOAD`) announces each
//     frame with `curl_ws_start_frame` and then supplies its payload.
//     Returning `CURL_READFUNC_PAUSE` parks the sender until there is
//     something to send.
//   - Pings: in this model libcurl only queues its automatic pong behind the
//     next outgoing frame, so `CURLWS_NOAUTOPONG` is set and the pong is sent
//     from here. A ping is sent after a period without traffic.

#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "app/http/http_transport_curl_internal.h"
#include "app/http/websocket.h"
#include "app/rest/curl/curl_handles.h"
#include "app/src/base64.h"
#include "curl/curl.h"

static_assert(LIBCURL_VERSION_NUM >= 0x081000,
              "firebase_http_transport requires libcurl 8.16.0 or newer for "
              "curl_ws_start_frame.");

namespace firebase {
namespace http {
namespace {

using ::firebase::rest::curl::ApplyOpt;
using Clock = std::chrono::steady_clock;

// Once both Close frames were exchanged the server is expected to close the
// connection (RFC 6455 section 7.1.1). The client closes it after this long.
constexpr std::chrono::seconds kCloseGrace{1};

constexpr std::string_view kWebSocketAcceptGuid =
    "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

// SHA-1 (RFC 3174) for RFC 6455 section 4.1 Sec-WebSocket-Accept verification.
std::string ComputeSha1(std::string_view input) {
  uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u,
                   0xC3D2E1F0u};
  std::string message(input);
  const uint64_t bit_length = static_cast<uint64_t>(message.size()) * 8;
  message.push_back(static_cast<char>(0x80));
  while (message.size() % 64 != 56) {
    message.push_back('\0');
  }
  for (int shift = 56; shift >= 0; shift -= 8) {
    message.push_back(static_cast<char>((bit_length >> shift) & 0xFF));
  }
  auto rotl = [](uint32_t value, int bits) {
    return (value << bits) | (value >> (32 - bits));
  };
  for (size_t block = 0; block < message.size(); block += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
      const auto* p =
          reinterpret_cast<const uint8_t*>(message.data()) + block + i * 4;
      w[i] = (static_cast<uint32_t>(p[0]) << 24) |
             (static_cast<uint32_t>(p[1]) << 16) |
             (static_cast<uint32_t>(p[2]) << 8) | p[3];
    }
    for (int i = 16; i < 80; ++i) {
      w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      uint32_t f = 0;
      uint32_t k = 0;
      if (i < 20) {
        f = (b & c) | (~b & d);
        k = 0x5A827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCu;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6u;
      }
      uint32_t next = rotl(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rotl(b, 30);
      b = a;
      a = next;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }
  std::string digest;
  digest.reserve(20);
  for (uint32_t word : h) {
    for (int shift = 24; shift >= 0; shift -= 8) {
      digest.push_back(static_cast<char>((word >> shift) & 0xFF));
    }
  }
  return digest;
}

std::string ComputeWebSocketAccept(std::string_view key) {
  std::string combined;
  combined.reserve(key.size() + kWebSocketAcceptGuid.size());
  combined.append(key);
  combined.append(kWebSocketAcceptGuid);
  std::string accept;
  firebase::internal::Base64EncodeWithPadding(ComputeSha1(combined), &accept);
  return accept;
}

std::string GenerateWebSocketKey() {
  std::random_device rd;
  char nonce[16];
  for (size_t i = 0; i < sizeof(nonce); i += 4) {
    uint32_t v = rd();
    nonce[i + 0] = static_cast<char>((v >> 24) & 0xFF);
    nonce[i + 1] = static_cast<char>((v >> 16) & 0xFF);
    nonce[i + 2] = static_cast<char>((v >> 8) & 0xFF);
    nonce[i + 3] = static_cast<char>(v & 0xFF);
  }
  std::string encoded;
  firebase::internal::Base64EncodeWithPadding(std::string(nonce, sizeof(nonce)),
                                              &encoded);
  return encoded;
}

// A frame on its way out. `flags` is one of CURLWS_TEXT, CURLWS_BINARY,
// CURLWS_PING, CURLWS_PONG, or CURLWS_CLOSE.
struct OutgoingFrame {
  unsigned int flags = 0;
  std::vector<uint8_t> payload;
};

// Builds a Close frame payload. Without a status code, or with the "no status"
// code that must not appear on the wire, the payload is empty.
std::vector<uint8_t> EncodeClosePayload(int32_t code, std::string_view reason) {
  std::vector<uint8_t> payload;
  if (code <= 0 || code == kWebSocketCloseNoStatus) {
    return payload;
  }
  payload.reserve(2 + reason.size());
  payload.push_back(static_cast<uint8_t>((code >> 8) & 0xFF));
  payload.push_back(static_cast<uint8_t>(code & 0xFF));
  payload.insert(payload.end(), reason.begin(), reason.end());
  return payload;
}

// One socket. Only the worker thread touches it.
struct CurlWebSocket {
  std::shared_ptr<WebSocketOperation> ws;
  ::firebase::rest::curl::UniqueEasy easy;
  ::firebase::rest::curl::UniqueSList headers;
  char error_buf[CURL_ERROR_SIZE] = {};

  // Opening handshake.
  int32_t status = 0;
  std::string expected_accept;
  std::string accept_header;
  int accept_header_count = 0;
  std::string subprotocol;
  std::string handshake_error;
  bool open = false;

  // Receiving. `frame_received` counts the payload bytes seen of the frame
  // that is arriving. Message data goes to the receive queue as it arrives;
  // `message_active` and `message_type` describe the message it belongs to
  // and `message_bytes` counts the length of its frames so far. `control`
  // collects the payload of one control frame.
  bool receive_paused = false;
  bool receive_blocked = false;
  bool wants_receive = false;
  curl_off_t frame_received = 0;
  bool message_active = false;
  WebSocketMessageType message_type = kWebSocketText;
  uint64_t message_bytes = 0;
  std::vector<uint8_t> control;
  bool peer_closed = false;
  bool discard_input = false;

  // Sending. `control_out` holds pongs, keepalive pings, and a Close sent
  // after a protocol failure; `out` is the frame being handed to libcurl.
  bool send_paused = false;
  bool wants_send = false;
  std::deque<OutgoingFrame> control_out;
  OutgoingFrame out;
  size_t out_offset = 0;
  bool out_active = false;
  bool close_sent = false;

  // Set after a protocol failure was reported: the socket only lingers to
  // deliver its Close frame.
  bool failing = false;
  // Set when the handle was destroyed while outgoing messages or a Close were
  // still queued; the backend flushes them and waits briefly for peer Close.
  bool lingering = false;

  Clock::time_point last_activity;
  bool awaiting_pong = false;
  Clock::time_point ping_sent_at;
  std::optional<Clock::time_point> close_deadline;
  std::optional<Clock::time_point> linger_deadline;
};

void TightenCloseDeadline(CurlWebSocket* t, Clock::duration wait) {
  Clock::time_point candidate = Clock::now() + wait;
  if (!t->close_deadline || candidate < *t->close_deadline) {
    t->close_deadline = candidate;
  }
}

void StartCloseGrace(CurlWebSocket* t) { TightenCloseDeadline(t, kCloseGrace); }

size_t OnWebSocketHeader(char* buffer, size_t size, size_t nitems,
                         void* userdata) {
  auto* t = static_cast<CurlWebSocket*>(userdata);
  size_t total = size * nitems;

  std::string_view line(buffer, total);
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
    line.remove_suffix(1);
  }

  if (line.empty()) {
    if (t->status == 101 && !t->open) {
      if (t->accept_header_count != 1 ||
          t->accept_header != t->expected_accept) {
        t->handshake_error =
            "The server returned a missing or invalid Sec-WebSocket-Accept "
            "header.";
        return 0;
      }
      const auto& requested = t->ws->subprotocols;
      if (!t->subprotocol.empty() &&
          std::find(requested.begin(), requested.end(), t->subprotocol) ==
              requested.end()) {
        t->handshake_error =
            "The server selected a WebSocket subprotocol that was not "
            "requested.";
        return 0;
      }
      t->open = true;
      t->last_activity = Clock::now();
      t->ws->MarkOpen(t->subprotocol);
    }
    return total;
  }

  if (line.size() >= 5 && line.substr(0, 5) == "HTTP/") {
    t->status = 0;
    t->accept_header.clear();
    t->accept_header_count = 0;
    t->subprotocol.clear();
    size_t space = line.find(' ');
    if (space != std::string_view::npos) {
      std::string_view rest = TrimAsciiWhitespace(line.substr(space + 1));
      std::string_view code = rest.substr(0, rest.find(' '));
      int32_t parsed = 0;
      auto [end, ec] =
          std::from_chars(code.data(), code.data() + code.size(), parsed);
      if (ec == std::errc() && parsed > 0) {
        t->status = parsed;
      }
    }
    return total;
  }

  size_t colon = line.find(':');
  if (colon != std::string_view::npos) {
    std::string_view name = TrimAsciiWhitespace(line.substr(0, colon));
    std::string_view value = TrimAsciiWhitespace(line.substr(colon + 1));
    if (AsciiEqualsIgnoreCase(name, "Sec-WebSocket-Protocol")) {
      t->subprotocol.assign(value.data(), value.size());
    } else if (AsciiEqualsIgnoreCase(name, "Sec-WebSocket-Accept")) {
      ++t->accept_header_count;
      t->accept_header.assign(value.data(), value.size());
    }
  }
  return total;
}

// A message larger than the limit is arriving: report the failure now and
// linger only to tell the peer why.
void FailMessageTooBig(CurlWebSocket* t) {
  t->discard_input = true;
  t->message_active = false;
  t->control_out.clear();
  t->control_out.push_back(
      {CURLWS_CLOSE,
       EncodeClosePayload(kWebSocketCloseMessageTooBig, "Message too big")});
  t->failing = true;
  t->wants_send = true;
  StartCloseGrace(t);
  t->ws->MarkFailed("Received a WebSocket message larger than 16 MiB.",
                    kHttpErrorOther);
}

void HandlePeerClose(CurlWebSocket* t) {
  int32_t code = kWebSocketCloseNoStatus;
  std::string_view reason;
  if (t->control.size() >= 2) {
    code = (static_cast<int32_t>(t->control[0]) << 8) | t->control[1];
    reason =
        std::string_view(reinterpret_cast<const char*>(t->control.data()) + 2,
                         t->control.size() - 2);
  }
  t->peer_closed = true;
  t->discard_input = true;
  t->ws->MarkPeerClosed(code, reason);
  if (t->close_sent) {
    StartCloseGrace(t);
  }
}

size_t OnWebSocketWrite(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* t = static_cast<CurlWebSocket*>(userdata);
  size_t total = size * nmemb;
  const curl_ws_frame* meta = curl_ws_meta(t->easy.get());
  if (meta == nullptr || t->discard_input) {
    return total;
  }
  // A paused write is delivered again later. An empty frame has nothing to
  // deliver again, so it is never refused.
  if (t->receive_blocked && total > 0) {
    t->receive_paused = true;
    return CURL_WRITEFUNC_PAUSE;
  }
  t->last_activity = Clock::now();
  t->awaiting_pong = false;

  // libcurl may split one frame over several calls, and one piece it
  // describes over several more, so progress is counted here.
  const curl_off_t frame_length =
      meta->offset + static_cast<curl_off_t>(meta->len) + meta->bytesleft;
  const bool frame_start = t->frame_received == 0;
  const bool is_data = (meta->flags & (CURLWS_TEXT | CURLWS_BINARY)) != 0;

  if (is_data && frame_start) {
    if (!t->message_active) {
      t->message_active = true;
      t->message_type =
          (meta->flags & CURLWS_BINARY) ? kWebSocketBinary : kWebSocketText;
      t->message_bytes = 0;
    }
    // The frame header gives the length, so a message over the limit is
    // refused before any of the frame that crosses it is handed over.
    if (static_cast<uint64_t>(frame_length) >
        kMaxWebSocketMessageBytes - t->message_bytes) {
      FailMessageTooBig(t);
      return total;
    }
    t->message_bytes += static_cast<uint64_t>(frame_length);
  }

  t->frame_received += static_cast<curl_off_t>(total);
  const bool frame_done = t->frame_received >= frame_length;

  if (is_data) {
    // Hand the data over as it arrives, so that a large message only ever
    // holds the receive queue's bound in memory.
    const bool end_of_message = frame_done && (meta->flags & CURLWS_CONT) == 0;
    if (end_of_message) {
      t->message_active = false;
    }
    if (t->ws->PushReceivedData(t->message_type,
                                reinterpret_cast<const uint8_t*>(ptr), total,
                                end_of_message)) {
      t->receive_blocked = true;
    }
  } else {
    if (frame_start) {
      t->control.clear();
    }
    t->control.insert(t->control.end(), ptr, ptr + total);
  }

  if (!frame_done) {
    return total;
  }
  t->frame_received = 0;

  if (is_data) {
    return total;
  }
  if (meta->flags & CURLWS_PING) {
    t->control_out.push_back({CURLWS_PONG, std::move(t->control)});
    t->control = std::vector<uint8_t>();
    t->wants_send = true;
  } else if (meta->flags & CURLWS_CLOSE) {
    HandlePeerClose(t);
  }
  return total;
}

// Picks the next frame to send into `t->out`. Returns false if there is none.
bool NextOutgoingFrame(CurlWebSocket* t) {
  if (t->close_sent) {
    return false;  // Nothing may follow a Close frame.
  }
  if (!t->control_out.empty()) {
    t->out = std::move(t->control_out.front());
    t->control_out.pop_front();
    return true;
  }
  if (t->failing || !t->open) {
    return false;
  }
  WebSocketOperation::Outgoing next = t->ws->PopOutgoing();
  switch (next.kind) {
    case WebSocketOperation::Outgoing::kMessage:
      t->out.flags =
          next.message.type == kWebSocketBinary ? CURLWS_BINARY : CURLWS_TEXT;
      t->out.payload = std::move(next.message.data);
      return true;
    case WebSocketOperation::Outgoing::kClose:
      t->out.flags = CURLWS_CLOSE;
      t->out.payload = EncodeClosePayload(next.close_code, next.close_reason);
      return true;
    case WebSocketOperation::Outgoing::kNone:
      return false;
  }
  return false;
}

size_t OnWebSocketRead(char* buffer, size_t size, size_t nitems,
                       void* userdata) {
  auto* t = static_cast<CurlWebSocket*>(userdata);
  size_t capacity = size * nitems;

  if (!t->out_active) {
    if (!NextOutgoingFrame(t)) {
      t->send_paused = true;
      return CURL_READFUNC_PAUSE;
    }
    if (curl_ws_start_frame(t->easy.get(), t->out.flags,
                            static_cast<curl_off_t>(t->out.payload.size())) !=
        CURLE_OK) {
      return CURL_READFUNC_ABORT;
    }
    t->out_active = true;
    t->out_offset = 0;
  }

  // After `curl_ws_start_frame`, returning 0 for an empty frame is not taken
  // as the end of the upload.
  size_t n = (std::min)(capacity, t->out.payload.size() - t->out_offset);
  if (n > 0) {
    std::memcpy(buffer, t->out.payload.data() + t->out_offset, n);
  }
  t->out_offset += n;
  if (t->out_offset == t->out.payload.size()) {
    t->out_active = false;
    t->out.payload = std::vector<uint8_t>();
    if (t->out.flags == CURLWS_CLOSE) {
      t->close_sent = true;
      t->awaiting_pong = false;
      t->control_out.clear();
      if (t->peer_closed || t->failing) {
        StartCloseGrace(t);
      } else {
        TightenCloseDeadline(t, t->lingering ? WebSocketDestroyLingerTimeout()
                                             : WebSocketCloseReplyTimeout());
      }
    }
  }
  t->last_activity = Clock::now();
  return n;
}

class CurlWebSocketEngine {
 public:
  static CurlWebSocketEngine& Instance() {
    static auto* engine = new CurlWebSocketEngine();
    return *engine;
  }

  void Start(const std::shared_ptr<WebSocketOperation>& ws) {
    int64_t id = ws->id;
    {
      std::lock_guard<std::mutex> lock(ws->mutex);
      if (ws->state != kWebSocketConnecting) {
        return;
      }
      ws->on_outgoing_available = [this, id]() {
        Enqueue(&pending_send_resumes_, id);
      };
      ws->on_receive_space_available = [this, id]() {
        Enqueue(&pending_receive_resumes_, id);
      };
      ws->on_cancel = [this, id]() { Enqueue(&pending_cancels_, id); };
      ws->on_destroy_linger = [this, id]() { Enqueue(&pending_lingers_, id); };
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pending_starts_.push_back(ws);
    }
    WakeLoop();
  }

 private:
  CurlWebSocketEngine() {
    // Hold a reference on libcurl's global state for the life of the process,
    // like the HTTP engine, so App::Dispose() never tears it down underneath
    // an open socket.
    ::firebase::rest::curl::AcquireCurlGlobal();
    multi_.reset(curl_multi_init());
    worker_ = std::thread([this]() { RunLoop(); });
    worker_.detach();
  }

  void Enqueue(std::vector<int64_t>* queue, int64_t id) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      queue->push_back(id);
    }
    WakeLoop();
  }

  void WakeLoop() {
    if (multi_ != nullptr) {
      curl_multi_wakeup(multi_.get());
    }
    cv_.notify_one();
  }

  CurlWebSocket* Find(int64_t id) {
    auto it = active_.find(id);
    return it != active_.end() ? it->second.get() : nullptr;
  }

  // Drops the connection of `id` at once.
  void Remove(int64_t id) {
    auto it = active_.find(id);
    if (it != active_.end()) {
      curl_multi_remove_handle(multi_.get(), it->second->easy.get());
      active_.erase(it);
    }
  }

  std::unique_ptr<CurlWebSocket> BuildSocket(
      const std::shared_ptr<WebSocketOperation>& ws) {
    ::firebase::rest::curl::UniqueEasy easy(curl_easy_init());
    if (easy == nullptr) {
      ws->MarkFailed("Failed to initialize native libcurl handle.",
                     kHttpErrorOther);
      return nullptr;
    }
    if (auto setup_error = ApplyCurlConnectionOptions(easy.get(), "ws,wss",
                                                      ws->url, ws->proxy_url)) {
      ws->MarkFailed(setup_error->message, setup_error->error_class);
      return nullptr;
    }

    auto t = std::make_unique<CurlWebSocket>();
    t->ws = ws;

    curl_slist* header_list = nullptr;
    auto append_header = [&header_list](const std::string& line) {
      curl_slist* next = curl_slist_append(header_list, line.c_str());
      if (next != nullptr) {
        header_list = next;
      }
      return next != nullptr;
    };
    std::string ws_key = GenerateWebSocketKey();
    t->expected_accept = ComputeWebSocketAccept(ws_key);

    bool headers_ok = true;
    for (const auto& kv : ws->request_headers) {
      if (AsciiEqualsIgnoreCase(kv.first, "Sec-WebSocket-Key")) {
        continue;
      }
      headers_ok =
          headers_ok && append_header(CurlHeaderLine(kv.first, kv.second));
    }
    headers_ok = headers_ok &&
                 append_header(CurlHeaderLine("Sec-WebSocket-Key", ws_key));
    if (!ws->subprotocols.empty()) {
      std::string line = "Sec-WebSocket-Protocol: ";
      for (size_t i = 0; i < ws->subprotocols.size(); ++i) {
        if (i > 0) {
          line.append(", ");
        }
        line.append(ws->subprotocols[i]);
      }
      headers_ok = headers_ok && append_header(line);
    }
    t->headers.reset(header_list);
    if (!headers_ok) {
      ws->MarkFailed("Out of memory building request headers.",
                     kHttpErrorOther);
      return nullptr;
    }

    CURL* raw_easy = easy.get();
    CURLcode opt_err = CURLE_OK;
    ApplyOpt(raw_easy, CURLOPT_ERRORBUFFER, t->error_buf, &opt_err);
    ApplyOpt(raw_easy, CURLOPT_URL, ws->url.c_str(), &opt_err);
    ApplyOpt(raw_easy, CURLOPT_PRIVATE, t.get(), &opt_err);
    ApplyOpt(raw_easy, CURLOPT_HEADERFUNCTION, OnWebSocketHeader, &opt_err);
    ApplyOpt(raw_easy, CURLOPT_HEADERDATA, t.get(), &opt_err);
    ApplyOpt(raw_easy, CURLOPT_WRITEFUNCTION, OnWebSocketWrite, &opt_err);
    ApplyOpt(raw_easy, CURLOPT_WRITEDATA, t.get(), &opt_err);
    // Sending through the read callback needs CURLOPT_UPLOAD; the opening
    // request is still a GET.
    ApplyOpt(raw_easy, CURLOPT_READFUNCTION, OnWebSocketRead, &opt_err);
    ApplyOpt(raw_easy, CURLOPT_READDATA, t.get(), &opt_err);
    ApplyOpt(raw_easy, CURLOPT_UPLOAD, 1L, &opt_err);
    ApplyOpt(raw_easy, CURLOPT_WS_OPTIONS,
             static_cast<long>(CURLWS_NOAUTOPONG),  // NOLINT
             &opt_err);
    if (t->headers != nullptr) {
      ApplyOpt(raw_easy, CURLOPT_HTTPHEADER, t->headers.get(), &opt_err);
    }
    if (opt_err != CURLE_OK) {
      ws->MarkFailed(curl_easy_strerror(opt_err),
                     ClassifyCurlError(opt_err, /*canceled=*/false));
      return nullptr;
    }

    t->easy = std::move(easy);
    return t;
  }

  void StartSocket(const std::shared_ptr<WebSocketOperation>& ws) {
    {
      std::lock_guard<std::mutex> lock(ws->mutex);
      if (ws->state != kWebSocketConnecting) {
        return;  // Canceled before the worker got to it.
      }
    }
    if (active_.find(ws->id) != active_.end()) {
      return;
    }
    if (multi_ == nullptr) {
      ws->MarkFailed("Native libcurl multi engine failed to initialize.",
                     kHttpErrorOther);
      return;
    }
    auto t = BuildSocket(ws);
    if (!t) {
      return;
    }
    CURLMcode mc = curl_multi_add_handle(multi_.get(), t->easy.get());
    if (mc != CURLM_OK) {
      ws->MarkFailed(curl_multi_strerror(mc), kHttpErrorOther);
      return;
    }
    active_.emplace(ws->id, std::move(t));
  }

  // Reports how a finished transfer ended.
  static void Complete(const CurlWebSocket& t, CURLcode result) {
    if (t.failing) {
      return;  // Already reported.
    }
    if (t.peer_closed) {
      t.ws->MarkClosed();
      return;
    }
    if (!t.handshake_error.empty()) {
      t.ws->MarkFailed(t.handshake_error, kHttpErrorOther);
    } else if (result != CURLE_OK) {
      t.ws->MarkFailed(
          t.error_buf[0] != '\0' ? t.error_buf : curl_easy_strerror(result),
          ClassifyCurlError(result, /*canceled=*/false));
    } else if (t.open) {
      t.ws->MarkFailed("The WebSocket connection ended without a Close frame.",
                       kHttpErrorConnect);
    } else {
      t.ws->MarkFailed("The WebSocket handshake did not complete.",
                       kHttpErrorOther);
    }
  }

  void FailAllActive(CURLMcode mc) {
    std::string err = curl_multi_strerror(mc);
    std::unordered_map<int64_t, std::unique_ptr<CurlWebSocket>> failed;
    failed.swap(active_);
    for (auto& kv : failed) {
      curl_multi_remove_handle(multi_.get(), kv.second->easy.get());
      kv.second->ws->MarkFailed(err, kHttpErrorOther);
    }
  }

  // Sends keepalive pings that are due, fails sockets whose keepalive ping was
  // not answered in time, and closes connections whose close or linger window
  // ran out.
  void RunTimers() {
    const Clock::time_point now = Clock::now();
    const auto keepalive = WebSocketKeepaliveInterval();
    const auto pong_timeout = WebSocketPongTimeout();
    std::vector<int64_t> expired;
    std::vector<int64_t> pong_timed_out;
    for (auto& kv : active_) {
      CurlWebSocket& t = *kv.second;
      if (t.close_deadline && now >= *t.close_deadline) {
        expired.push_back(kv.first);
        continue;
      }
      if (t.linger_deadline && now >= *t.linger_deadline) {
        expired.push_back(kv.first);
        continue;
      }
      if (t.awaiting_pong && !t.peer_closed && !t.close_sent && !t.lingering) {
        if (!t.receive_blocked && now - t.ping_sent_at >= pong_timeout) {
          pong_timed_out.push_back(kv.first);
        }
      } else if (IsKeepaliveCandidate(t) &&
                 now - t.last_activity >= keepalive) {
        t.control_out.push_back({CURLWS_PING, {}});
        t.wants_send = true;
        t.awaiting_pong = true;
        t.ping_sent_at = now;
      }
    }
    for (int64_t id : pong_timed_out) {
      auto it = active_.find(id);
      std::unique_ptr<CurlWebSocket> t = std::move(it->second);
      curl_multi_remove_handle(multi_.get(), t->easy.get());
      active_.erase(it);
      t->ws->MarkFailed("WebSocket keepalive ping was not answered in time.",
                        kHttpErrorTimeout);
    }
    for (int64_t id : expired) {
      auto it = active_.find(id);
      if (it == active_.end()) {
        continue;
      }
      std::unique_ptr<CurlWebSocket> t = std::move(it->second);
      curl_multi_remove_handle(multi_.get(), t->easy.get());
      active_.erase(it);
      Complete(*t, CURLE_OK);
    }
  }

  static bool IsKeepaliveCandidate(const CurlWebSocket& t) {
    bool closing = t.peer_closed || t.close_sent || t.lingering ||
                   (t.out_active && t.out.flags == CURLWS_CLOSE);
    return t.open && !closing && !t.awaiting_pong && !t.receive_blocked &&
           t.control_out.empty();
  }

  // How long the loop may wait in poll before a timer needs it.
  int NextTimeoutMs() const {
    const Clock::time_point now = Clock::now();
    const auto keepalive = WebSocketKeepaliveInterval();
    const auto pong_timeout = WebSocketPongTimeout();
    Clock::duration wait = std::chrono::seconds(1);
    for (const auto& kv : active_) {
      const CurlWebSocket& t = *kv.second;
      if (t.close_deadline) {
        wait = (std::min)(wait, *t.close_deadline - now);
      }
      if (t.linger_deadline) {
        wait = (std::min)(wait, *t.linger_deadline - now);
      }
      if (t.awaiting_pong && !t.receive_blocked && !t.peer_closed &&
          !t.close_sent && !t.lingering) {
        wait = (std::min)(wait, t.ping_sent_at + pong_timeout - now);
      } else if (IsKeepaliveCandidate(t)) {
        wait = (std::min)(wait, t.last_activity + keepalive - now);
      }
    }
    auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(wait).count();
    // Round up so the loop does not spin just before a deadline.
    return ms < 0 ? 0 : static_cast<int>(ms) + 1;
  }

  // Resumes the directions that asked for it. Returns true if any transfer
  // was resumed.
  bool ApplyResumes() {
    bool any = false;
    for (auto& kv : active_) {
      CurlWebSocket& t = *kv.second;
      bool changed = false;
      if (t.wants_send) {
        t.wants_send = false;
        changed = changed || t.send_paused;
        t.send_paused = false;
      }
      if (t.wants_receive) {
        t.wants_receive = false;
        changed = changed || t.receive_paused;
        t.receive_paused = false;
      }
      if (changed) {
        any = true;
        // libcurl may call the write callback from inside this call; the
        // flags above are already in their new state.
        curl_easy_pause(
            t.easy.get(),
            (t.send_paused ? CURLPAUSE_SEND : CURLPAUSE_SEND_CONT) |
                (t.receive_paused ? CURLPAUSE_RECV : CURLPAUSE_RECV_CONT));
      }
    }
    return any;
  }

  void ReadCompletions() {
    int msgs_left = 0;
    while (CURLMsg* msg = curl_multi_info_read(multi_.get(), &msgs_left)) {
      if (msg->msg != CURLMSG_DONE) {
        continue;
      }
      // Copy what is needed before curl_multi_remove_handle() invalidates
      // `msg`.
      CURL* easy_handle = msg->easy_handle;
      CURLcode result = msg->data.result;
      CurlWebSocket* raw = nullptr;
      curl_easy_getinfo(easy_handle, CURLINFO_PRIVATE, &raw);
      curl_multi_remove_handle(multi_.get(), easy_handle);
      if (raw == nullptr) {
        continue;
      }
      auto it = active_.find(raw->ws->id);
      if (it == active_.end()) {
        continue;
      }
      std::unique_ptr<CurlWebSocket> t = std::move(it->second);
      active_.erase(it);
      Complete(*t, result);
    }
  }

  void RunLoop() {
    while (true) {
      std::deque<std::shared_ptr<WebSocketOperation>> starts;
      std::vector<int64_t> send_resumes;
      std::vector<int64_t> receive_resumes;
      std::vector<int64_t> cancels;
      std::vector<int64_t> lingers;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        if (active_.empty() && pending_starts_.empty()) {
          // Resumes, cancels, and lingers only matter for sockets the worker
          // drives.
          cv_.wait(lock, [this]() { return !pending_starts_.empty(); });
        }
        starts.swap(pending_starts_);
        send_resumes.swap(pending_send_resumes_);
        receive_resumes.swap(pending_receive_resumes_);
        cancels.swap(pending_cancels_);
        lingers.swap(pending_lingers_);
      }

      for (int64_t id : cancels) {
        Remove(id);
      }
      for (const auto& ws : starts) {
        StartSocket(ws);
      }
      for (int64_t id : lingers) {
        if (CurlWebSocket* t = Find(id)) {
          if (!t->open) {
            Remove(id);
            continue;
          }
          t->lingering = true;
          t->receive_blocked = false;
          t->wants_receive = true;
          t->wants_send = true;
          // Bound total linger time even if outgoing data stalls on a dead
          // socket; once Close goes out, `close_deadline` applies the shorter
          // peer-Close wait.
          t->linger_deadline = Clock::now() + WebSocketDestroyLingerTimeout() +
                               WebSocketCloseReplyTimeout();
          if (t->close_sent) {
            TightenCloseDeadline(t, WebSocketDestroyLingerTimeout());
          }
        }
      }
      for (int64_t id : send_resumes) {
        if (CurlWebSocket* t = Find(id)) {
          t->wants_send = true;
        }
      }
      for (int64_t id : receive_resumes) {
        if (CurlWebSocket* t = Find(id)) {
          t->receive_blocked = false;
          t->wants_receive = true;
          t->last_activity = Clock::now();
          t->ping_sent_at = t->last_activity;
        }
      }
      RunTimers();
      ApplyResumes();
      if (active_.empty()) {
        continue;
      }

      int still_running = 0;
      CURLMcode perform_rc = curl_multi_perform(multi_.get(), &still_running);
      if (perform_rc != CURLM_OK) {
        FailAllActive(perform_rc);
        continue;
      }
      ReadCompletions();

      // A callback may have queued a pong or a Close; send it before waiting.
      if (ApplyResumes() || active_.empty()) {
        continue;
      }
      int numfds = 0;
      CURLMcode poll_rc =
          curl_multi_poll(multi_.get(), nullptr, 0, NextTimeoutMs(), &numfds);
      if (poll_rc != CURLM_OK) {
        FailAllActive(poll_rc);
      }
    }
  }

  ::firebase::rest::curl::UniqueMulti multi_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::shared_ptr<WebSocketOperation>> pending_starts_;
  std::vector<int64_t> pending_send_resumes_;
  std::vector<int64_t> pending_receive_resumes_;
  std::vector<int64_t> pending_cancels_;
  std::vector<int64_t> pending_lingers_;
  std::unordered_map<int64_t, std::unique_ptr<CurlWebSocket>> active_;
  std::thread worker_;
};

}  // namespace

void StartPlatformWebSocket(const std::shared_ptr<WebSocketOperation>& ws) {
  CurlWebSocketEngine::Instance().Start(ws);
}

}  // namespace http
}  // namespace firebase
