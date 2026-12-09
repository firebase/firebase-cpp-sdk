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

// Cross-platform streaming HTTP transport:
//   - Desktop (Linux / macOS / Windows) and Android: libcurl multi-handle
//     (sharing `firebase_rest_lib`'s TLS policy and ref-counted curl
//     initialization).
//   - Apple mobile (iOS / tvOS): NSURLSession with bound-stream uploads.
//
// Behavior shared by both backends:
//   - Bounded buffering in both directions (`kMaxRequestBufferBytes` upload
//     pipe, `kMaxResponseBufferBytes` download buffer), with response bytes
//     delivered as they arrive (for example Server-Sent Events).
//   - The request body upload and the response download are streamed at the
//     same time.
//   - Redirects are not followed. A 3xx response is delivered like any other
//     response, with its status, its headers (including `Location`), and its
//     body; the caller decides whether to send another request.
//   - When a backend stops sending the request body because the server
//     responded early, the response is still delivered and
//     `HttpTryWriteRequestBodyInternal` returns `kHttpWriteClosed`.
//   - An operation fails with `kHttpErrorTimeout` after
//     `kHttpIdleTimeoutSeconds` without a byte moving in either direction.
//
// Differences between the backends:
//   - Connect timeout: libcurl enforces a 60-second connect timeout.
//     `NSURLSession` does not expose a connect-only timeout, so on Apple
//     connecting is bounded by the idle timeout
//     (`timeoutIntervalForRequest`).
//   - Response headers and reason phrases: libcurl returns the server-sent
//     reason phrase and preserves duplicate response headers as separate
//     entries. Apple's `NSHTTPURLResponse` does not expose raw HTTP/1.1 reason
//     phrases or unmerged header lists, so the Apple backend reports an empty
//     reason phrase and coalesces duplicate response headers per
//     `NSHTTPURLResponse.allHeaderFields`.

#ifndef FIREBASE_APP_HTTP_HTTP_TRANSPORT_H_
#define FIREBASE_APP_HTTP_HTTP_TRANSPORT_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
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

#include "app/http/http_bridge.h"

namespace firebase {
namespace http {

// Event kinds delivered through `HttpWaitNextEventInternal` in the low 8 bits
// of the packed `(handle << 8) | kind` return value.
enum HttpEventKind : int32_t {
  kHttpEventNone = 0,
  kHttpEventRequestSpaceAvailable = 1,
  kHttpEventResponseHeadersReady = 2,
  kHttpEventResponseBodyAvailable = 3,
  // WebSocket events, see `websocket.h`.
  kHttpEventWebSocketOpen = 4,
  kHttpEventWebSocketReceive = 5,
  kHttpEventWebSocketSendSpace = 6,
};

// Structured terminal failure categories returned by
// `HttpGetErrorClassInternal`.
enum HttpErrorClass : int32_t {
  kHttpErrorNone = 0,
  kHttpErrorCanceled = 1,
  // DNS, refused, reset, unreachable, TLS handshake or record failure, or a
  // connection dropped mid-transfer.
  kHttpErrorConnect = 2,
  // The peer certificate or host name verification failed.
  kHttpErrorCertificate = 3,
  kHttpErrorTimeout = 4,
  kHttpErrorOther = 5,
  // Rejected before any network I/O: bad header, method, URL scheme, content
  // length, or proxy URL.
  kHttpErrorInvalidRequest = 6,
};

// Bounded buffer limits per in-flight operation to preserve socket-level
// backpressure in both upload and download directions. Keeping 128 KiB of
// hysteresis below the 1 MiB request cap keeps high-speed uploads saturated
// without stalling slow links long enough to trip upload watchdogs.
inline constexpr size_t kMaxRequestBufferBytes = 1 * 1024 * 1024;
inline constexpr size_t kLowWaterRequestBytes = 896 * 1024;
inline constexpr size_t kMaxResponseBufferBytes = 2 * 1024 * 1024;
inline constexpr size_t kLowWaterResponseBytes = 1 * 1024 * 1024;

// Request body bytes already handed to the backend are kept, on top of the
// upload pipe, while no more than this many were handed over, so that the
// request can be sent again on a new connection. See
// `HttpOperation::TryRewindRequestBody`.
inline constexpr size_t kMaxRequestReplayBytes = 1 * 1024 * 1024;

// An operation fails with `kHttpErrorTimeout` after this long without a byte
// moving in either direction. Time during which the transport itself holds
// the transfer back does not count: the download is paused because the
// response buffer is full, or the upload waits for the caller to write.
inline constexpr int kHttpIdleTimeoutSeconds = 300;

// Special content_length sentinel indicating no request body is attached.
inline constexpr int64_t kNoRequestContent = -2;
// Special content_length sentinel indicating unknown-length chunked content.
inline constexpr int64_t kChunkedRequestContent = -1;

// Return codes from `HttpTryReadResponseBodyInternal`.
inline constexpr int32_t kHttpReadWouldBlock = -2;
inline constexpr int32_t kHttpReadErrorOrCanceled = -1;

// Return code from `HttpTryWriteRequestBodyInternal` when the transport
// stopped consuming the request body (early response, or the response already
// completed). Not an error.
inline constexpr int32_t kHttpWriteClosed = -2;

struct ByteChunk {
  std::vector<uint8_t> data;
  size_t offset = 0;

  size_t remaining() const { return data.size() - offset; }
};

// Request parameters for `CreateOperation`.
struct HttpRequestOptions {
  std::string method = "GET";
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string proxy_url;
  int64_t content_length = kNoRequestContent;
};

// Shared state for a single HTTP request/response lifecycle, held via
// `std::shared_ptr` by both the handle table and the active platform backend so
// cancellation or handle destruction never races with native worker threads.
struct HttpOperation {
  int64_t id = 0;
  std::string method;
  std::string url;
  std::vector<std::pair<std::string, std::string>> request_headers;
  std::string proxy_url;
  int64_t content_length = kNoRequestContent;

  mutable std::mutex mutex;
  std::condition_variable req_cv;
  std::condition_variable resp_cv;

  // Request body streaming pipe (caller -> native backend).
  std::deque<ByteChunk> req_chunks;
  size_t req_buffered_bytes = 0;
  bool req_eof = false;
  bool req_write_closed = false;
  bool req_space_armed = false;
  // Request body chunks that were popped whole, kept for
  // `TryRewindRequestBody` until `req_replay_lost` is set.
  // `req_popped_bytes` counts the bytes popped since the last rewind.
  std::deque<ByteChunk> req_replay_chunks;
  size_t req_popped_bytes = 0;
  bool req_replay_lost = false;

  // Optional direct file-backed request body (set before `StartOperation`).
  std::string request_body_file_path;
  int64_t request_body_file_offset = 0;
  int64_t request_body_file_length = 0;
  std::atomic<int64_t> upload_bytes_sent{0};

  // Response header state (native backend -> caller).
  bool headers_ready = false;
  int32_t status_code = 0;
  std::string reason_phrase;
  std::vector<std::pair<std::string, std::string>> response_headers;
  bool resp_headers_armed = false;

  // Response body streaming pipe (native backend -> caller).
  std::deque<ByteChunk> resp_chunks;
  size_t resp_buffered_bytes = 0;
  bool resp_eof = false;
  bool resp_read_armed = false;
  std::vector<size_t> resp_wait_targets;
  size_t resp_wait_min_target = 0;

  // Terminal failure / cancellation / single-start state.
  std::atomic<bool> started{false};
  std::atomic<bool> canceled{false};
  bool failed = false;
  HttpErrorClass error_class = kHttpErrorNone;
  std::string error_message;

  // Platform backend hooks invoked outside `mutex` when state changes.
  std::function<void()> on_request_data_changed;
  std::function<void()> on_response_space_available;
  std::function<void()> on_cancel;

  bool IsCanceled() const { return canceled.load(std::memory_order_acquire); }

  // Called by the platform backend once final response status & headers arrive.
  void CommitResponseHeaders(
      int32_t status, std::string_view reason,
      std::vector<std::pair<std::string, std::string>> headers);

  // Called by the platform backend when it stops consuming request body bytes
  // before the caller finished writing them (for example after an early error
  // response). Wakes a caller waiting for pipe space; later writes return
  // `kHttpWriteClosed` without failing the response. The backend must still
  // call `CommitResponseHeaders`, `MarkResponseComplete`, or `MarkFailed`
  // afterwards.
  void MarkRequestWriteClosed();

  // Called by the platform backend as response body bytes arrive.
  // Returns true if buffered bytes are now >= `kMaxResponseBufferBytes`,
  // telling the backend to pause socket reads until
  // `on_response_space_available` fires.
  bool PushResponseBytes(const uint8_t* bytes, size_t length);

  // Called by the platform backend when the response body finishes cleanly.
  void MarkResponseComplete();

  // Called by the platform backend when a transport error aborts the transfer.
  void MarkFailed(std::string_view message,
                  HttpErrorClass err_class = kHttpErrorOther);

  // Monotonically records request body bytes transmitted by the backend.
  void RecordUploadBytesSent(int64_t total_bytes_sent) {
    int64_t prev = upload_bytes_sent.load(std::memory_order_relaxed);
    while (total_bytes_sent > prev &&
           !upload_bytes_sent.compare_exchange_weak(
               prev, total_bytes_sent, std::memory_order_release,
               std::memory_order_relaxed)) {
    }
  }

  // Non-blocking drain of up to `max_bytes` from the request body queue.
  // Sets `out_eof` to true when the queue is empty and the caller finished
  // writing.
  size_t PopRequestBytes(uint8_t* dest, size_t max_bytes, bool* out_eof);

  // Makes `PopRequestBytes` start again at byte 0 of the request body, for a
  // backend that has to send the request again on a new connection. Returns
  // false and changes nothing when the bytes popped so far are no longer
  // kept: more than `kMaxRequestReplayBytes` were popped, response headers
  // were committed, the backend stopped consuming the body, or the operation
  // failed or was canceled.
  bool TryRewindRequestBody();
};

// Registry entry points behind the flat bridge in `http_bridge.h`.
// `CreateOperation` always returns a handle; an operation whose method,
// headers, or content length are invalid is created already failed with
// `kHttpErrorInvalidRequest`.
int64_t CreateOperation(HttpRequestOptions options);
std::shared_ptr<HttpOperation> FindOperation(int64_t handle);
void StartOperation(int64_t handle);
void CancelOperation(int64_t handle);
void DestroyOperation(int64_t handle);
void CancelAllOperations();

// The idle timeout a backend applies: `kHttpIdleTimeoutSeconds` unless a test
// changed it. Backends read it whenever they check a transfer.
std::chrono::milliseconds HttpIdleTimeout();
void SetHttpIdleTimeoutForTesting(std::chrono::milliseconds timeout);

// Enqueues an event onto the global completion queue consumed by
// `HttpWaitNextEventInternal`.
void PostCompletionEvent(int64_t handle, HttpEventKind kind);

// Platform-specific entry points implemented in `http_transport_{curl,apple}`.
void StartPlatformHttpOperation(const std::shared_ptr<HttpOperation>& op);
bool PlatformSupportsRequestBodyFile(int64_t offset, int64_t length,
                                     int64_t file_size);

// Case-insensitive ASCII equality helper shared by platform backends.
bool AsciiEqualsIgnoreCase(std::string_view a, std::string_view b);

// Trims leading and trailing ASCII whitespace.
std::string_view TrimAsciiWhitespace(std::string_view s);

// Returns `bytes` unchanged when they are valid UTF-8. Otherwise every byte is
// read as a Latin-1 character and encoded as UTF-8. The bridge functions that
// return text supplied by the peer apply this, so a string that crosses the
// bridge is always valid UTF-8.
std::string ToValidUtf8(std::string_view bytes);

// Validates an RFC 9110 HTTP method (non-empty `tchar` token).
bool IsValidHttpMethod(std::string_view method);

// Validates an RFC 9110 HTTP header field-name (non-empty `tchar` token).
bool IsValidHeaderName(std::string_view name);

// Validates an HTTP header field-value (rejects CR, LF, NUL, and non-HTAB
// control characters).
bool IsValidHeaderValue(std::string_view value);

// Parses `Name\tValue\n` header lines into ordered pairs, preserving duplicate
// header names. Returns false if any line lacks the tab separator or contains
// CR, LF, NUL, an invalid header token name, or an invalid header value.
bool TryParsePackedHeaders(
    std::string_view packed,
    std::vector<std::pair<std::string, std::string>>* out);

// Returns true if `url` starts with `http://` or `https://` (ASCII
// case-insensitive), has at least one character after the scheme, and contains
// no control characters or whitespace. Does not otherwise parse the URL.
bool IsHttpOrHttpsUrl(std::string_view url);

}  // namespace http
}  // namespace firebase

#endif  // FIREBASE_APP_HTTP_HTTP_TRANSPORT_H_
