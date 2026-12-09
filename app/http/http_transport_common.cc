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
#include <cctype>
#include <chrono>
#include <cstring>
#include <optional>
#include <unordered_map>

#if defined(_WIN32)
#include <windows.h>
#include <cstdio>
#include <sys/stat.h>
#include <sys/types.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "app/http/http_transport.h"
#include "app/http/websocket.h"

namespace firebase {
namespace http {
namespace {

struct CompletionQueue {
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<int64_t> events;
  bool wake_requested = false;
};

CompletionQueue& GetCompletionQueue() {
  static auto* queue = new CompletionQueue();
  return *queue;
}

struct OperationRegistry {
  std::mutex mutex;
  int64_t next_id = 1;
  std::unordered_map<int64_t, std::shared_ptr<HttpOperation>> operations;
};

OperationRegistry& GetRegistry() {
  static auto* registry = new OperationRegistry();
  return *registry;
}

std::atomic<int64_t>& IdleTimeoutMs() {
  static std::atomic<int64_t> timeout_ms{
      static_cast<int64_t>(kHttpIdleTimeoutSeconds) * 1000};
  return timeout_ms;
}

bool HasControlOrWhitespace(std::string_view s) {
  for (unsigned char ch : s) {
    if (ch <= 0x20 || ch == 0x7F) {
      return true;
    }
  }
  return false;
}

// Trims only HTTP OWS (SP and HTAB) so control characters like CR/LF/VT/FF
// remain visible to header validation instead of being silently stripped.
std::string_view TrimHttpOws(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
    s.remove_suffix(1);
  }
  return s;
}

bool IsHttpTchar(unsigned char ch) {
  if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
      (ch >= '0' && ch <= '9')) {
    return true;
  }
  switch (ch) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
      return true;
    default:
      return false;
  }
}

// Strict UTF-8: no overlong forms, no surrogates, nothing above U+10FFFF.
bool IsValidUtf8(std::string_view s) {
  size_t i = 0;
  while (i < s.size()) {
    const auto lead = static_cast<unsigned char>(s[i]);
    if (lead < 0x80) {
      ++i;
      continue;
    }
    size_t length = 0;
    uint32_t code_point = 0;
    uint32_t smallest = 0;
    if ((lead & 0xE0) == 0xC0) {
      length = 2;
      code_point = lead & 0x1F;
      smallest = 0x80;
    } else if ((lead & 0xF0) == 0xE0) {
      length = 3;
      code_point = lead & 0x0F;
      smallest = 0x800;
    } else if ((lead & 0xF8) == 0xF0) {
      length = 4;
      code_point = lead & 0x07;
      smallest = 0x10000;
    } else {
      return false;
    }
    if (s.size() - i < length) {
      return false;
    }
    for (size_t k = 1; k < length; ++k) {
      const auto next = static_cast<unsigned char>(s[i + k]);
      if ((next & 0xC0) != 0x80) {
        return false;
      }
      code_point = (code_point << 6) | (next & 0x3F);
    }
    if (code_point < smallest || code_point > 0x10FFFF ||
        (code_point >= 0xD800 && code_point <= 0xDFFF)) {
      return false;
    }
    i += length;
  }
  return true;
}

// Frees the request body bytes kept for `TryRewindRequestBody` and stops
// keeping more. Requires `op->mutex`.
void DropRequestReplayLocked(HttpOperation* op) {
  op->req_replay_chunks.clear();
  op->req_replay_lost = true;
}

void CancelOperationObject(const std::shared_ptr<HttpOperation>& op) {
  if (!op) {
    return;
  }
  bool expected = false;
  if (!op->canceled.compare_exchange_strong(expected, true,
                                            std::memory_order_acq_rel)) {
    return;
  }

  int64_t handle = op->id;
  std::function<void()> cancel_hook;
  bool notify_req = false;
  bool notify_headers = false;
  bool notify_body = false;
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    if (!op->failed && op->error_class == kHttpErrorNone) {
      op->error_class = kHttpErrorCanceled;
    }
    cancel_hook = std::move(op->on_cancel);
    op->on_cancel = nullptr;
    op->on_request_data_changed = nullptr;
    op->on_response_space_available = nullptr;
    DropRequestReplayLocked(op.get());
    if (op->req_space_armed) {
      op->req_space_armed = false;
      notify_req = true;
    }
    if (op->resp_headers_armed) {
      op->resp_headers_armed = false;
      notify_headers = true;
    }
    if (op->resp_read_armed) {
      op->resp_read_armed = false;
      notify_body = true;
    }
  }
  op->req_cv.notify_all();
  op->resp_cv.notify_all();
  if (cancel_hook) {
    cancel_hook();
  }
  if (notify_req) {
    PostCompletionEvent(handle, kHttpEventRequestSpaceAvailable);
  }
  if (notify_headers) {
    PostCompletionEvent(handle, kHttpEventResponseHeadersReady);
  }
  if (notify_body) {
    PostCompletionEvent(handle, kHttpEventResponseBodyAvailable);
  }
}

}  // namespace

bool IsValidHeaderName(std::string_view name) {
  if (name.empty()) {
    return false;
  }
  for (unsigned char ch : name) {
    if (!IsHttpTchar(ch)) {
      return false;
    }
  }
  return true;
}

bool IsValidHttpMethod(std::string_view method) {
  // A method is a token, the same grammar as a header field-name.
  return IsValidHeaderName(method);
}

bool IsValidHeaderValue(std::string_view value) {
  for (unsigned char ch : value) {
    if (ch == '\0' || ch == '\r' || ch == '\n' ||
        (ch < 0x20 && ch != '\t') || ch == 0x7F) {
      return false;
    }
  }
  return true;
}

bool TryParsePackedHeaders(
    std::string_view packed,
    std::vector<std::pair<std::string, std::string>>* out) {
  if (out == nullptr) {
    return false;
  }
  out->clear();
  if (packed.find('\0') != std::string_view::npos) {
    return false;
  }

  size_t pos = 0;
  while (pos < packed.size()) {
    size_t nl = packed.find('\n', pos);
    std::string_view line = nl == std::string_view::npos
                                ? packed.substr(pos)
                                : packed.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? packed.size() : nl + 1;
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (line.empty()) {
      continue;
    }
    // Reject any interior CR (header injection).
    if (line.find('\r') != std::string_view::npos) {
      out->clear();
      return false;
    }
    size_t sep = line.find('\t');
    if (sep == std::string_view::npos || sep == 0) {
      out->clear();
      return false;
    }
    std::string_view name = line.substr(0, sep);
    std::string_view value = TrimHttpOws(line.substr(sep + 1));
    if (!IsValidHeaderName(name) || !IsValidHeaderValue(value)) {
      out->clear();
      return false;
    }
    out->emplace_back(std::string(name), std::string(value));
  }
  return true;
}

bool AsciiEqualsIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

std::string_view TrimAsciiWhitespace(std::string_view s) {
  while (!s.empty() &&
         std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() &&
         std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

std::string ToValidUtf8(std::string_view bytes) {
  if (IsValidUtf8(bytes)) {
    return std::string(bytes);
  }
  std::string out;
  out.reserve(bytes.size() * 2);
  for (unsigned char ch : bytes) {
    if (ch < 0x80) {
      out.push_back(static_cast<char>(ch));
    } else {
      out.push_back(static_cast<char>(0xC0 | (ch >> 6)));
      out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
    }
  }
  return out;
}

bool IsHttpOrHttpsUrl(std::string_view url) {
  for (std::string_view scheme :
       {std::string_view("http://"), std::string_view("https://")}) {
    if (url.size() > scheme.size() &&
        AsciiEqualsIgnoreCase(url.substr(0, scheme.size()), scheme)) {
      return !HasControlOrWhitespace(url);
    }
  }
  return false;
}

std::chrono::milliseconds HttpIdleTimeout() {
  return std::chrono::milliseconds(
      IdleTimeoutMs().load(std::memory_order_relaxed));
}

void SetHttpIdleTimeoutForTesting(std::chrono::milliseconds timeout) {
  IdleTimeoutMs().store(timeout.count(), std::memory_order_relaxed);
}

void PostCompletionEvent(int64_t handle, HttpEventKind kind) {
  if (handle <= 0 || kind == kHttpEventNone) {
    return;
  }
  int64_t packed = (handle << 8) | (static_cast<int64_t>(kind) & 0xFF);
  auto& q = GetCompletionQueue();
  {
    std::lock_guard<std::mutex> lock(q.mutex);
    q.events.push_back(packed);
  }
  q.cv.notify_one();
}

int64_t AllocateTransportHandle() {
  auto& reg = GetRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  return reg.next_id++;
}

int64_t CreateOperation(HttpRequestOptions options) {
  auto op = std::make_shared<HttpOperation>();
  op->method = options.method.empty() ? "GET" : std::move(options.method);
  op->url = std::move(options.url);
  op->request_headers = std::move(options.headers);
  op->proxy_url = std::move(options.proxy_url);
  op->content_length = options.content_length;
  if (op->content_length == kNoRequestContent || op->content_length == 0) {
    op->req_eof = true;
  }

  std::string validation_error;
  if (!IsValidHttpMethod(op->method)) {
    validation_error = "Invalid HTTP request method.";
  } else if (op->content_length < kNoRequestContent) {
    validation_error = "Invalid request content_length.";
  } else {
    for (const auto& kv : op->request_headers) {
      if (!IsValidHeaderName(kv.first) || !IsValidHeaderValue(kv.second)) {
        validation_error = "Invalid HTTP request header.";
        break;
      }
    }
  }

  auto& reg = GetRegistry();
  int64_t id = 0;
  {
    std::lock_guard<std::mutex> lock(reg.mutex);
    id = reg.next_id++;
    op->id = id;
    reg.operations.emplace(id, op);
  }
  if (!validation_error.empty()) {
    op->MarkFailed(validation_error, kHttpErrorInvalidRequest);
  }
  return id;
}

std::shared_ptr<HttpOperation> FindOperation(int64_t handle) {
  auto& reg = GetRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  auto it = reg.operations.find(handle);
  return it != reg.operations.end() ? it->second : nullptr;
}

void StartOperation(int64_t handle) {
  auto op = FindOperation(handle);
  if (!op) {
    return;
  }
  if (op->started.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    if (op->failed || op->IsCanceled()) {
      return;
    }
  }
  StartPlatformHttpOperation(op);
}

void CancelOperation(int64_t handle) {
  CancelOperationObject(FindOperation(handle));
}

void DestroyOperation(int64_t handle) {
  CancelOperation(handle);
  auto& reg = GetRegistry();
  std::lock_guard<std::mutex> lock(reg.mutex);
  reg.operations.erase(handle);
}

void CancelAllOperations() {
  std::vector<std::shared_ptr<HttpOperation>> snapshot;
  {
    auto& reg = GetRegistry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    snapshot.reserve(reg.operations.size());
    for (auto& kv : reg.operations) {
      snapshot.push_back(std::move(kv.second));
    }
    reg.operations.clear();
  }
  for (const auto& op : snapshot) {
    CancelOperationObject(op);
  }
  CancelAllWebSockets();
  HttpWakeEventPumpInternal();
}

void HttpOperation::CommitResponseHeaders(
    int32_t status, std::string_view reason,
    std::vector<std::pair<std::string, std::string>> headers) {
  bool notify = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (headers_ready || failed || IsCanceled()) {
      return;
    }
    status_code = status;
    reason_phrase.assign(reason.data(), reason.size());
    response_headers = std::move(headers);
    headers_ready = true;
    DropRequestReplayLocked(this);
    if (resp_headers_armed) {
      resp_headers_armed = false;
      notify = true;
    }
  }
  if (notify) {
    PostCompletionEvent(id, kHttpEventResponseHeadersReady);
  }
}

void HttpOperation::MarkRequestWriteClosed() {
  bool notify_req = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    req_write_closed = true;
    req_chunks.clear();
    req_buffered_bytes = 0;
    DropRequestReplayLocked(this);
    on_request_data_changed = nullptr;
    if (req_space_armed) {
      req_space_armed = false;
      notify_req = true;
    }
  }
  req_cv.notify_all();
  if (notify_req) {
    PostCompletionEvent(id, kHttpEventRequestSpaceAvailable);
  }
}

bool HttpOperation::PushResponseBytes(const uint8_t* bytes, size_t length) {
  if (length == 0) {
    std::lock_guard<std::mutex> lock(mutex);
    return resp_buffered_bytes >= kMaxResponseBufferBytes;
  }
  ByteChunk chunk;
  chunk.data.assign(bytes, bytes + length);

  bool notify = false;
  bool wake_waiter = false;
  bool over_high_water = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (failed || IsCanceled()) {
      return false;
    }
    resp_buffered_bytes += length;
    resp_chunks.push_back(std::move(chunk));
    over_high_water = resp_buffered_bytes >= kMaxResponseBufferBytes;
    if (resp_read_armed) {
      resp_read_armed = false;
      notify = true;
    }
    if (!resp_wait_targets.empty() &&
        resp_buffered_bytes >= resp_wait_min_target) {
      wake_waiter = true;
    }
  }
  if (wake_waiter) {
    resp_cv.notify_all();
  }
  if (notify) {
    PostCompletionEvent(id, kHttpEventResponseBodyAvailable);
  }
  return over_high_water;
}

void HttpOperation::MarkResponseComplete() {
  bool notify_req = false;
  bool notify_headers = false;
  bool notify_body = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    resp_eof = true;
    req_write_closed = true;
    req_chunks.clear();
    req_buffered_bytes = 0;
    DropRequestReplayLocked(this);
    on_request_data_changed = nullptr;
    on_response_space_available = nullptr;
    on_cancel = nullptr;
    if (req_space_armed) {
      req_space_armed = false;
      notify_req = true;
    }
    if (resp_headers_armed) {
      resp_headers_armed = false;
      notify_headers = true;
    }
    if (resp_read_armed) {
      resp_read_armed = false;
      notify_body = true;
    }
  }
  req_cv.notify_all();
  resp_cv.notify_all();
  if (notify_req) {
    PostCompletionEvent(id, kHttpEventRequestSpaceAvailable);
  }
  if (notify_headers) {
    PostCompletionEvent(id, kHttpEventResponseHeadersReady);
  }
  if (notify_body) {
    PostCompletionEvent(id, kHttpEventResponseBodyAvailable);
  }
}

void HttpOperation::MarkFailed(std::string_view message,
                               HttpErrorClass err_class) {
  bool notify_req = false;
  bool notify_headers = false;
  bool notify_body = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!failed) {
      failed = true;
      error_class = err_class == kHttpErrorNone ? kHttpErrorOther : err_class;
      error_message.assign(message.data(), message.size());
    }
    req_write_closed = true;
    DropRequestReplayLocked(this);
    on_request_data_changed = nullptr;
    on_response_space_available = nullptr;
    on_cancel = nullptr;
    if (req_space_armed) {
      req_space_armed = false;
      notify_req = true;
    }
    if (resp_headers_armed) {
      resp_headers_armed = false;
      notify_headers = true;
    }
    if (resp_read_armed) {
      resp_read_armed = false;
      notify_body = true;
    }
  }
  req_cv.notify_all();
  resp_cv.notify_all();
  if (notify_req) {
    PostCompletionEvent(id, kHttpEventRequestSpaceAvailable);
  }
  if (notify_headers) {
    PostCompletionEvent(id, kHttpEventResponseHeadersReady);
  }
  if (notify_body) {
    PostCompletionEvent(id, kHttpEventResponseBodyAvailable);
  }
}

size_t HttpOperation::PopRequestBytes(uint8_t* dest, size_t max_bytes,
                                      bool* out_eof) {
  size_t copied = 0;
  bool notify_space = false;
  {
    std::lock_guard<std::mutex> lock(mutex);
    while (copied < max_bytes && !req_chunks.empty()) {
      ByteChunk& front = req_chunks.front();
      size_t take = (std::min)(max_bytes - copied, front.remaining());
      std::memcpy(dest + copied, front.data.data() + front.offset, take);
      front.offset += take;
      copied += take;
      req_buffered_bytes -= take;
      if (front.remaining() == 0) {
        if (!req_replay_lost) {
          req_replay_chunks.push_back(std::move(front));
        }
        req_chunks.pop_front();
      }
    }
    req_popped_bytes += copied;
    if (!req_replay_lost && req_popped_bytes > kMaxRequestReplayBytes) {
      DropRequestReplayLocked(this);
    }
    if (out_eof != nullptr) {
      *out_eof = req_chunks.empty() && req_eof;
    }
    if (req_space_armed && req_buffered_bytes <= kLowWaterRequestBytes) {
      req_space_armed = false;
      notify_space = true;
    }
  }
  if (notify_space) {
    PostCompletionEvent(id, kHttpEventRequestSpaceAvailable);
  }
  return copied;
}

bool HttpOperation::TryRewindRequestBody() {
  std::lock_guard<std::mutex> lock(mutex);
  if (req_replay_lost || IsCanceled()) {
    return false;
  }
  // Only the front chunk can be partly popped. The chunks popped whole go
  // back in front of it in their original order.
  if (!req_chunks.empty()) {
    req_chunks.front().offset = 0;
  }
  for (auto it = req_replay_chunks.rbegin(); it != req_replay_chunks.rend();
       ++it) {
    it->offset = 0;
    req_chunks.push_front(std::move(*it));
  }
  req_replay_chunks.clear();
  req_buffered_bytes += req_popped_bytes;
  req_popped_bytes = 0;
  return true;
}

std::optional<int64_t> TryStatReadableRegularFile(const char* path) {
  if (path == nullptr || path[0] == '\0') {
    return std::nullopt;
  }
#if defined(_WIN32)
  int wide_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1,
                                     nullptr, 0);
  if (wide_len <= 0) {
    return std::nullopt;
  }
  std::wstring wide(static_cast<size_t>(wide_len), L'\0');
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide.data(),
                          wide_len) <= 0) {
    return std::nullopt;
  }
  struct _stat64 st = {};
  if (_wstat64(wide.c_str(), &st) != 0 || (st.st_mode & _S_IFREG) == 0 ||
      st.st_size < 0) {
    return std::nullopt;
  }
  FILE* probe = nullptr;
  if (_wfopen_s(&probe, wide.c_str(), L"rb") != 0 || probe == nullptr) {
    return std::nullopt;
  }
  std::fclose(probe);
  return static_cast<int64_t>(st.st_size);
#else
  int open_flags = O_RDONLY | O_NONBLOCK;
#ifdef O_CLOEXEC
  open_flags |= O_CLOEXEC;
#endif
  int fd = ::open(path, open_flags);
  if (fd < 0) {
    return std::nullopt;
  }
  struct stat st = {};
  int rc = ::fstat(fd, &st);
  ::close(fd);
  if (rc != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
    return std::nullopt;
  }
  return static_cast<int64_t>(st.st_size);
#endif
}

}  // namespace http

int64_t HttpCreateRequestInternal(const char* method, const char* url,
                                  const char* headers_packed,
                                  const char* proxy_url,
                                  int64_t content_length) {
  http::HttpRequestOptions options;
  options.method = method != nullptr ? method : "GET";
  options.url = url != nullptr ? url : "";
  bool invalid_headers = false;
  if (headers_packed != nullptr && headers_packed[0] != '\0') {
    if (!http::TryParsePackedHeaders(headers_packed, &options.headers)) {
      invalid_headers = true;
    }
  }
  if (proxy_url != nullptr && proxy_url[0] != '\0') {
    options.proxy_url = proxy_url;
  }
  options.content_length = content_length;
  int64_t handle = http::CreateOperation(std::move(options));
  if (invalid_headers) {
    if (auto op = http::FindOperation(handle)) {
      op->MarkFailed("Invalid HTTP request header.",
                     http::kHttpErrorInvalidRequest);
    }
  }
  return handle;
}

int32_t HttpSetRequestBodyFileInternal(int64_t handle, const char* file_path,
                                       int64_t offset, int64_t length) {
  if (file_path == nullptr || file_path[0] == '\0' || offset < 0 ||
      length <= 0) {
    return 0;
  }
  auto op = http::FindOperation(handle);
  if (!op) {
    return 0;
  }
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    if (op->started.load(std::memory_order_acquire) || op->failed ||
        op->IsCanceled() || op->content_length != length ||
        !op->req_chunks.empty() ||
        http::AsciiEqualsIgnoreCase(op->method, "GET") ||
        http::AsciiEqualsIgnoreCase(op->method, "HEAD")) {
      return 0;
    }
  }

  std::optional<int64_t> file_size =
      http::TryStatReadableRegularFile(file_path);
  if (!file_size.has_value() ||
      !http::PlatformSupportsRequestBodyFile(offset, length, *file_size)) {
    return 0;
  }

  std::lock_guard<std::mutex> lock(op->mutex);
  if (op->started.load(std::memory_order_acquire) || op->failed ||
      op->IsCanceled() || op->content_length != length ||
      !op->req_chunks.empty()) {
    return 0;
  }
  op->request_body_file_path = file_path;
  op->request_body_file_offset = offset;
  op->request_body_file_length = length;
  op->req_eof = true;
  return 1;
}

int64_t HttpGetUploadBytesSentInternal(int64_t handle) {
  auto op = http::FindOperation(handle);
  if (!op) {
    return -1;
  }
  return op->upload_bytes_sent.load(std::memory_order_acquire);
}

void HttpStartRequestInternal(int64_t handle) { http::StartOperation(handle); }

int32_t HttpTryWriteRequestBodyInternal(int64_t handle, void* data,
                                        int32_t length) {
  if (length < 0 || data == nullptr) {
    return -1;
  }
  auto op = http::FindOperation(handle);
  if (!op) {
    return -1;
  }
  if (length == 0) {
    std::lock_guard<std::mutex> lock(op->mutex);
    if (op->failed || op->IsCanceled()) {
      return -1;
    }
    if (op->req_write_closed || op->resp_eof) {
      return http::kHttpWriteClosed;
    }
    return 0;
  }

  std::function<void()> notify_backend;
  int32_t to_write = 0;
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    if (op->failed || op->IsCanceled()) {
      return -1;
    }
    if (op->req_write_closed || op->resp_eof) {
      return http::kHttpWriteClosed;
    }
    size_t available =
        op->req_buffered_bytes < http::kMaxRequestBufferBytes
            ? http::kMaxRequestBufferBytes - op->req_buffered_bytes
            : 0;
    size_t accepted = (std::min)(static_cast<size_t>(length), available);
    if (accepted > 0) {
      http::ByteChunk chunk;
      const auto* src = static_cast<const uint8_t*>(data);
      chunk.data.assign(src, src + accepted);
      op->req_chunks.push_back(std::move(chunk));
      op->req_buffered_bytes += accepted;
      to_write = static_cast<int32_t>(accepted);
      notify_backend = op->on_request_data_changed;
    }
    if (accepted < static_cast<size_t>(length)) {
      op->req_space_armed = true;
    }
  }
  if (to_write > 0) {
    op->req_cv.notify_all();
    if (notify_backend) {
      notify_backend();
    }
  }
  return to_write;
}

void HttpFinishRequestBodyInternal(int64_t handle) {
  auto op = http::FindOperation(handle);
  if (!op) {
    return;
  }
  std::function<void()> notify_backend;
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    if (op->req_write_closed) {
      return;
    }
    op->req_eof = true;
    notify_backend = op->on_request_data_changed;
  }
  op->req_cv.notify_all();
  if (notify_backend) {
    notify_backend();
  }
}

int32_t HttpPollResponseHeadersInternal(int64_t handle) {
  auto op = http::FindOperation(handle);
  if (!op) {
    return -1;
  }
  std::lock_guard<std::mutex> lock(op->mutex);
  if (op->IsCanceled() || (op->failed && !op->headers_ready)) {
    return -1;
  }
  if (op->headers_ready) {
    return op->status_code;
  }
  if (op->resp_eof) {
    return -1;
  }
  op->resp_headers_armed = true;
  return 0;
}

std::string HttpGetResponseHeadersInternal(int64_t handle) {
  auto op = http::FindOperation(handle);
  if (!op) {
    return std::string();
  }
  std::lock_guard<std::mutex> lock(op->mutex);
  std::string out;
  out.append(http::ToValidUtf8(op->reason_phrase));
  out.push_back('\n');
  for (const auto& kv : op->response_headers) {
    out.append(http::ToValidUtf8(kv.first));
    out.push_back('\t');
    out.append(http::ToValidUtf8(kv.second));
    out.push_back('\n');
  }
  return out;
}

namespace {

struct DrainResult {
  size_t copied = 0;
  std::function<void()> resume_backend;
};

// Registers a waiting reader's byte threshold on `op->resp_wait_targets` while
// `op->mutex` is held and keeps `op->resp_wait_min_target` exact even when
// concurrent waiters exit out of order (non-LIFO).
class ScopedResponseWaiter {
 public:
  ScopedResponseWaiter(http::HttpOperation* op, size_t target)
      : op_(op), target_(target) {
    op_->resp_wait_targets.push_back(target_);
    RecomputeMin();
  }

  ~ScopedResponseWaiter() {
    auto it = std::find(op_->resp_wait_targets.begin(),
                        op_->resp_wait_targets.end(), target_);
    if (it != op_->resp_wait_targets.end()) {
      op_->resp_wait_targets.erase(it);
    }
    RecomputeMin();
  }

 private:
  void RecomputeMin() {
    op_->resp_wait_min_target =
        op_->resp_wait_targets.empty()
            ? 0
            : *std::min_element(op_->resp_wait_targets.begin(),
                                op_->resp_wait_targets.end());
  }

  http::HttpOperation* op_;
  size_t target_;
};

DrainResult DrainResponseBytesLocked(http::HttpOperation* op, uint8_t* out,
                                     size_t want) {
  DrainResult result;
  size_t before = op->resp_buffered_bytes;
  while (result.copied < want && !op->resp_chunks.empty()) {
    http::ByteChunk& front = op->resp_chunks.front();
    size_t take = (std::min)(want - result.copied, front.remaining());
    std::memcpy(out + result.copied, front.data.data() + front.offset, take);
    front.offset += take;
    result.copied += take;
    op->resp_buffered_bytes -= take;
    if (front.remaining() == 0) {
      op->resp_chunks.pop_front();
    }
  }
  if (result.copied > 0 && before >= http::kLowWaterResponseBytes &&
      op->resp_buffered_bytes <= http::kLowWaterResponseBytes) {
    result.resume_backend = op->on_response_space_available;
  }
  return result;
}

}  // namespace

int32_t HttpTryReadResponseBodyInternal(int64_t handle, void* dest,
                                        int32_t max_length) {
  if (max_length <= 0 || dest == nullptr) {
    return http::kHttpReadErrorOrCanceled;
  }
  auto op = http::FindOperation(handle);
  if (!op) {
    return http::kHttpReadErrorOrCanceled;
  }

  DrainResult drain;
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    if (op->IsCanceled()) {
      return http::kHttpReadErrorOrCanceled;
    }
    drain = DrainResponseBytesLocked(op.get(), static_cast<uint8_t*>(dest),
                                     static_cast<size_t>(max_length));
    if (drain.copied == 0) {
      if (op->failed) {
        return http::kHttpReadErrorOrCanceled;
      }
      if (op->resp_eof) {
        return 0;
      }
      op->resp_read_armed = true;
      return http::kHttpReadWouldBlock;
    }
  }

  op->resp_cv.notify_all();
  if (drain.resume_backend) {
    drain.resume_backend();
  }
  return static_cast<int32_t>(drain.copied);
}

int32_t HttpReadResponseBodyWaitInternal(int64_t handle, void* dest,
                                         int32_t max_length,
                                         int32_t timeout_ms) {
  if (max_length <= 0 || dest == nullptr || timeout_ms < 0) {
    return http::kHttpReadErrorOrCanceled;
  }
  auto op = http::FindOperation(handle);
  if (!op) {
    return http::kHttpReadErrorOrCanceled;
  }

  const size_t want = static_cast<size_t>(max_length);
  // Clamp the coalescing target strictly below kMaxResponseBufferBytes so the
  // backend never pauses on high-water backpressure while we are waiting.
  const size_t target = (std::min)(want, http::kLowWaterResponseBytes);

  DrainResult drain;
  {
    std::unique_lock<std::mutex> lock(op->mutex);
    if (!op->IsCanceled() && !op->failed && !op->resp_eof &&
        op->resp_buffered_bytes < target && timeout_ms > 0) {
      ScopedResponseWaiter waiter(op.get(), target);
      op->resp_cv.wait_for(
          lock, std::chrono::milliseconds(timeout_ms), [&op, target]() {
            return op->resp_buffered_bytes >= target || op->resp_eof ||
                   op->failed || op->IsCanceled();
          });
    }

    if (op->IsCanceled()) {
      return http::kHttpReadErrorOrCanceled;
    }
    drain = DrainResponseBytesLocked(op.get(), static_cast<uint8_t*>(dest),
                                     want);
    if (drain.copied == 0) {
      if (op->failed) {
        return http::kHttpReadErrorOrCanceled;
      }
      if (op->resp_eof) {
        return 0;
      }
      return http::kHttpReadWouldBlock;
    }
  }

  op->resp_cv.notify_all();
  if (drain.resume_backend) {
    drain.resume_backend();
  }
  return static_cast<int32_t>(drain.copied);
}

std::string HttpGetErrorInternal(int64_t handle) {
  auto op = http::FindOperation(handle);
  if (!op) {
    return std::string();
  }
  std::lock_guard<std::mutex> lock(op->mutex);
  return http::ToValidUtf8(op->error_message);
}

int32_t HttpGetErrorClassInternal(int64_t handle) {
  auto op = http::FindOperation(handle);
  if (!op) {
    return http::kHttpErrorOther;
  }
  std::lock_guard<std::mutex> lock(op->mutex);
  if (op->IsCanceled() && !op->failed) {
    return http::kHttpErrorCanceled;
  }
  return static_cast<int32_t>(op->error_class);
}

void HttpCancelRequestInternal(int64_t handle) {
  http::CancelOperation(handle);
}

void HttpDestroyRequestInternal(int64_t handle) {
  http::DestroyOperation(handle);
}

void HttpCancelAllRequestsInternal() { http::CancelAllOperations(); }

int64_t HttpWaitNextEventInternal(int32_t timeout_ms) {
  auto& q = http::GetCompletionQueue();
  std::unique_lock<std::mutex> lock(q.mutex);
  if (q.events.empty() && !q.wake_requested && timeout_ms != 0) {
    if (timeout_ms < 0) {
      q.cv.wait(lock, [&q] { return !q.events.empty() || q.wake_requested; });
    } else {
      q.cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                    [&q] { return !q.events.empty() || q.wake_requested; });
    }
  }
  if (q.wake_requested) {
    q.wake_requested = false;
    if (q.events.empty()) {
      return 0;
    }
  }
  if (q.events.empty()) {
    return 0;
  }
  int64_t ev = q.events.front();
  q.events.pop_front();
  return ev;
}

void HttpWakeEventPumpInternal() {
  auto& q = http::GetCompletionQueue();
  {
    std::lock_guard<std::mutex> lock(q.mutex);
    q.wake_requested = true;
  }
  q.cv.notify_all();
}

}  // namespace firebase
