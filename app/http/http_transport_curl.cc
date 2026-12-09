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
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/types.h>
#endif

#include "app/http/http_transport.h"
#include "app/http/http_transport_curl_internal.h"
#if defined(__ANDROID__)
#include "app/http/http_transport_curl_platform.h"
#endif  // defined(__ANDROID__)
#include "app/rest/curl/curl_handles.h"
#include "app/rest/curl/tls_policy.h"
#include "curl/curl.h"

namespace firebase {
namespace http {
namespace {

using ::firebase::rest::curl::ApplyOpt;
using Clock = std::chrono::steady_clock;

bool HasHeaderIgnoreCase(
    const std::vector<std::pair<std::string, std::string>>& headers,
    std::string_view target) {
  for (const auto& kv : headers) {
    if (AsciiEqualsIgnoreCase(kv.first, target)) {
      return true;
    }
  }
  return false;
}

bool AppendSList(::firebase::rest::curl::UniqueSList* list, const char* line) {
  curl_slist* next = curl_slist_append(list->get(), line);
  if (next == nullptr) {
    return false;
  }
  list->release();
  list->reset(next);
  return true;
}

}  // namespace

HttpErrorClass ClassifyCurlError(CURLcode code, bool canceled) {
  if (canceled) {
    return kHttpErrorCanceled;
  }
  switch (code) {
    case CURLE_OPERATION_TIMEDOUT:
      return kHttpErrorTimeout;
    // The peer certificate or host name was rejected, or the local trust or
    // client certificate configuration is unusable.
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CACERT_BADFILE:
    case CURLE_SSL_CRL_BADFILE:
    case CURLE_SSL_ISSUER_ERROR:
    case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
    case CURLE_SSL_INVALIDCERTSTATUS:
    case CURLE_SSL_CERTPROBLEM:
    case CURLE_SSL_CLIENTCERT:
      return kHttpErrorCertificate;
    // Name resolution, TCP, and TLS handshake or record failures.
    case CURLE_COULDNT_RESOLVE_PROXY:
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT:
    case CURLE_GOT_NOTHING:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
    case CURLE_PARTIAL_FILE:
    // A kept-alive connection was dead and the request body could not be sent
    // again on a new one.
    case CURLE_SEND_FAIL_REWIND:
    case CURLE_INTERFACE_FAILED:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_SSL_CIPHER:
    case CURLE_USE_SSL_FAILED:
    case CURLE_SSL_SHUTDOWN_FAILED:
    case CURLE_SSL_ENGINE_NOTFOUND:
    case CURLE_SSL_ENGINE_SETFAILED:
    case CURLE_SSL_ENGINE_INITFAILED:
      return kHttpErrorConnect;
    // libcurl rejected the URL before opening a connection (malformed, or
    // carrying userinfo, which CURLOPT_DISALLOW_USERNAME_IN_URL refuses).
    case CURLE_URL_MALFORMAT:
    case CURLE_LOGIN_DENIED:
      return kHttpErrorInvalidRequest;
    default:
      return kHttpErrorOther;
  }
}

std::string CurlHeaderLine(std::string_view name, std::string_view value) {
  std::string line(name);
  if (TrimAsciiWhitespace(value).empty()) {
    line.push_back(';');
  } else {
    line.append(": ");
    line.append(value);
  }
  return line;
}

std::optional<CurlSetupError> ApplyCurlConnectionOptions(
    CURL* easy, const char* protocols, [[maybe_unused]] const std::string& url,
    const std::string& proxy_url) {
  // A TLS policy that cannot be applied is a local setup failure, not a
  // rejected peer certificate.
  CURLcode tls_rc = ::firebase::rest::curl::ApplyTlsPolicy(easy);
  if (tls_rc != CURLE_OK) {
    return CurlSetupError{kHttpErrorOther, curl_easy_strerror(tls_rc)};
  }
#if defined(__ANDROID__)
  // Android decides whether `url` may be sent in cleartext, which proxy to use
  // when `proxy_url` names none, and whether a TLS peer is trusted. When it
  // refuses, or cannot be asked, the connection is not attempted.
  if (auto android_error =
          ApplyAndroidConnectionSettings(easy, url, proxy_url)) {
    return android_error;
  }
#endif  // defined(__ANDROID__)

  CURLcode opt_err = CURLE_OK;
  ApplyOpt(easy, CURLOPT_NOSIGNAL, 1L, &opt_err);
  ApplyOpt(easy, CURLOPT_PROTOCOLS_STR, protocols, &opt_err);
  ApplyOpt(easy, CURLOPT_UNRESTRICTED_AUTH, 0L, &opt_err);
  // Never turn `user:password@` in a URL into Basic credentials.
  ApplyOpt(easy, CURLOPT_DISALLOW_USERNAME_IN_URL, 1L, &opt_err);
  // Redirects are not followed: a 3xx is delivered as an ordinary response.
  ApplyOpt(easy, CURLOPT_FOLLOWLOCATION, 0L, &opt_err);
  ApplyOpt(easy, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L, &opt_err);
  ApplyOpt(easy, CURLOPT_TCP_NODELAY, 1L, &opt_err);
  // TCP keepalive notices a peer that went away without closing the
  // connection: the first probe after 60 s of silence, one every 15 s after
  // that, and a reset after 4 unanswered probes.
  ApplyOpt(easy, CURLOPT_TCP_KEEPALIVE, 1L, &opt_err);
  ApplyOpt(easy, CURLOPT_TCP_KEEPIDLE, 60L, &opt_err);
  ApplyOpt(easy, CURLOPT_TCP_KEEPINTVL, 15L, &opt_err);
  ApplyOpt(easy, CURLOPT_TCP_KEEPCNT, 4L, &opt_err);
  ApplyOpt(easy, CURLOPT_CONNECTTIMEOUT_MS, 60000L, &opt_err);
  ApplyOpt(easy, CURLOPT_TIMEOUT_MS, 0L, &opt_err);
#if defined(__ANDROID__)
  if (!proxy_url.empty()) {
    ApplyOpt(easy, CURLOPT_PROXY, proxy_url.c_str(), &opt_err);
  }
#else
  // An empty proxy URL means a direct connection. Setting the empty string
  // also keeps libcurl from taking a proxy from the environment.
  ApplyOpt(easy, CURLOPT_PROXY, proxy_url.c_str(), &opt_err);
#endif  // defined(__ANDROID__)
  if (opt_err != CURLE_OK) {
    return CurlSetupError{ClassifyCurlError(opt_err, /*canceled=*/false),
                          curl_easy_strerror(opt_err)};
  }
  return std::nullopt;
}

namespace {

struct FileCloser {
  void operator()(std::FILE* f) const {
    if (f != nullptr) {
      std::fclose(f);
    }
  }
};

using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

UniqueFile OpenReadOnlyBinaryFile(const std::string& path) {
#if defined(_WIN32)
  int wide_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                     path.c_str(), -1, nullptr, 0);
  if (wide_len <= 0) {
    return nullptr;
  }
  std::wstring wide(static_cast<size_t>(wide_len), L'\0');
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1,
                          wide.data(), wide_len) <= 0) {
    return nullptr;
  }
  FILE* raw_file = nullptr;
  if (_wfopen_s(&raw_file, wide.c_str(), L"rb") != 0) {
    return nullptr;
  }
  return UniqueFile(raw_file);
#else
  return UniqueFile(std::fopen(path.c_str(), "rb"));
#endif
}

bool SeekFile(std::FILE* f, int64_t offset) {
  if (offset == 0) {
    return true;
  }
#if defined(_WIN32)
  return _fseeki64(f, offset, SEEK_SET) == 0;
#else
  off_t pos = static_cast<off_t>(offset);
  if (static_cast<int64_t>(pos) != offset) {
    return false;
  }
  return fseeko(f, pos, SEEK_SET) == 0;
#endif
}

struct CurlTransfer {
  std::shared_ptr<HttpOperation> op;
  ::firebase::rest::curl::UniqueEasy easy;
  ::firebase::rest::curl::UniqueSList headers;
  UniqueFile upload_file;
  int64_t upload_file_remaining = 0;
  std::string file_read_error;
  char error_buf[CURL_ERROR_SIZE] = {};
  bool upload_paused = false;
  bool download_paused = false;
  bool headers_committed = false;
  // True while the request body pipe or file still feeds this transfer.
  bool request_body_open = false;
  // Request body bytes returned to libcurl from `OnCurlRead` since the body
  // was last rewound.
  uint64_t bytes_fed_to_curl = 0;
  // libcurl's upload counter (CURLINFO_SIZE_UPLOAD_T) when the body was last
  // rewound. libcurl keeps counting when it sends a request again.
  curl_off_t upload_counter_base = 0;
  // Idle watchdog, see `kHttpIdleTimeoutSeconds`: when a byte last moved in
  // either direction or the transport last held the transfer back itself, and
  // libcurl's upload counter at that time.
  Clock::time_point last_activity;
  curl_off_t idle_upload_counter = 0;

  int32_t staged_status = 0;
  std::string staged_reason;
  std::vector<std::pair<std::string, std::string>> staged_headers;

  void CommitStagedHeadersIfNeeded() {
    if (headers_committed || staged_status <= 0) {
      return;
    }
    headers_committed = true;
    op->CommitResponseHeaders(staged_status, staged_reason,
                              std::move(staged_headers));
    staged_headers.clear();
  }
};

size_t OnCurlHeader(char* buffer, size_t size, size_t nitems, void* userdata) {
  auto* transfer = static_cast<CurlTransfer*>(userdata);
  size_t total = size * nitems;
  if (transfer == nullptr || transfer->op->IsCanceled()) {
    return 0;
  }
  transfer->last_activity = Clock::now();

  std::string_view line(buffer, total);
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
    line.remove_suffix(1);
  }

  if (line.empty()) {
    if (transfer->staged_status >= 200) {
      transfer->CommitStagedHeadersIfNeeded();
      if (transfer->staged_status >= 300 && transfer->request_body_open) {
        // libcurl stops sending the request body once a final status >= 300
        // arrives (CURLOPT_KEEP_SENDING_ON_ERROR is off), so wake a writer
        // waiting for pipe space. The headers are already committed.
        transfer->request_body_open = false;
        transfer->upload_file.reset();
        transfer->op->MarkRequestWriteClosed();
      }
    }
    return total;
  }

  if (line.size() >= 5 && line.substr(0, 5) == "HTTP/") {
    transfer->staged_headers.clear();
    transfer->staged_reason.clear();
    transfer->staged_status = 0;

    size_t sp1 = line.find(' ');
    if (sp1 != std::string_view::npos) {
      std::string_view rest = TrimAsciiWhitespace(line.substr(sp1 + 1));
      size_t sp2 = rest.find(' ');
      std::string_view code_str =
          sp2 == std::string_view::npos ? rest : rest.substr(0, sp2);
      int32_t parsed = 0;
      auto [ptr, ec] = std::from_chars(
          code_str.data(), code_str.data() + code_str.size(), parsed);
      if (ec == std::errc() && parsed > 0) {
        transfer->staged_status = parsed;
      }
      if (sp2 != std::string_view::npos) {
        std::string_view reason = TrimAsciiWhitespace(rest.substr(sp2 + 1));
        transfer->staged_reason.assign(reason.data(), reason.size());
      }
    }
    return total;
  }

  size_t colon = line.find(':');
  if (colon != std::string_view::npos && colon > 0) {
    std::string_view name = TrimAsciiWhitespace(line.substr(0, colon));
    std::string_view value = TrimAsciiWhitespace(line.substr(colon + 1));
    if (!name.empty()) {
      transfer->staged_headers.emplace_back(std::string(name),
                                            std::string(value));
    }
  }
  return total;
}

size_t OnCurlWrite(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* transfer = static_cast<CurlTransfer*>(userdata);
  size_t total = size * nmemb;
  if (transfer == nullptr || transfer->op->IsCanceled()) {
    return 0;
  }
  transfer->last_activity = Clock::now();
  transfer->CommitStagedHeadersIfNeeded();
  if (total == 0) {
    return 0;
  }

  {
    std::lock_guard<std::mutex> lock(transfer->op->mutex);
    if (transfer->op->resp_buffered_bytes >= kMaxResponseBufferBytes) {
      transfer->download_paused = true;
      return CURL_WRITEFUNC_PAUSE;
    }
  }

  transfer->op->PushResponseBytes(reinterpret_cast<const uint8_t*>(ptr), total);
  return total;
}

size_t OnCurlRead(char* buffer, size_t size, size_t nitems, void* userdata) {
  auto* transfer = static_cast<CurlTransfer*>(userdata);
  size_t cap = size * nitems;
  if (transfer == nullptr || transfer->op->IsCanceled()) {
    return CURL_READFUNC_ABORT;
  }
  if (cap == 0) {
    return 0;
  }
  if (!transfer->request_body_open) {
    // The pipe was closed after an early response. libcurl may still ask for
    // bytes while it reads a response marked `Connection: close`; ending the
    // body here would fail a fixed-length upload, so stay paused instead.
    transfer->upload_paused = true;
    return CURL_READFUNC_PAUSE;
  }

  if (transfer->upload_file != nullptr) {
    if (transfer->upload_file_remaining <= 0) {
      transfer->upload_file.reset();
      return 0;
    }
    size_t want = static_cast<size_t>(
        (std::min)(static_cast<uint64_t>(cap),
                   static_cast<uint64_t>(transfer->upload_file_remaining)));
    size_t n = std::fread(buffer, 1, want, transfer->upload_file.get());
    if (n > 0) {
      transfer->upload_file_remaining -= static_cast<int64_t>(n);
      transfer->bytes_fed_to_curl += static_cast<uint64_t>(n);
      if (transfer->upload_file_remaining == 0) {
        transfer->upload_file.reset();
      }
      return n;
    }
    transfer->upload_file.reset();
    transfer->file_read_error =
        "Upload file ended unexpectedly or could not be read.";
    return CURL_READFUNC_ABORT;
  }

  bool eof = false;
  size_t n = transfer->op->PopRequestBytes(reinterpret_cast<uint8_t*>(buffer),
                                           cap, &eof);
  if (n > 0) {
    transfer->bytes_fed_to_curl += static_cast<uint64_t>(n);
    return n;
  }
  if (eof) {
    return 0;
  }
  transfer->upload_paused = true;
  return CURL_READFUNC_PAUSE;
}

// libcurl calls this before it sends the request again on a new connection,
// which it does when a kept-alive connection it reused turns out to be dead.
int OnCurlSeek(void* userdata, curl_off_t offset, int origin) {
  auto* transfer = static_cast<CurlTransfer*>(userdata);
  if (transfer == nullptr || offset != 0 || origin != SEEK_SET ||
      !transfer->request_body_open || transfer->op->IsCanceled()) {
    return CURL_SEEKFUNC_FAIL;
  }
  const HttpOperation& op = *transfer->op;
  if (!op.request_body_file_path.empty()) {
    // The file is closed once its last byte was read, so open it again.
    UniqueFile file = OpenReadOnlyBinaryFile(op.request_body_file_path);
    if (file == nullptr ||
        !SeekFile(file.get(), op.request_body_file_offset)) {
      return CURL_SEEKFUNC_FAIL;
    }
    transfer->upload_file = std::move(file);
    transfer->upload_file_remaining = op.request_body_file_length;
  } else if (!transfer->op->TryRewindRequestBody()) {
    return CURL_SEEKFUNC_FAIL;
  }
  curl_off_t sent = 0;
  if (curl_easy_getinfo(transfer->easy.get(), CURLINFO_SIZE_UPLOAD_T, &sent) ==
      CURLE_OK) {
    transfer->upload_counter_base = sent;
  }
  transfer->bytes_fed_to_curl = 0;
  return CURL_SEEKFUNC_OK;
}

int OnCurlXferInfo(void* clientp, curl_off_t /*dltotal*/, curl_off_t /*dlnow*/,
                   curl_off_t /*ultotal*/, curl_off_t ulnow) {
  auto* transfer = static_cast<CurlTransfer*>(clientp);
  if (transfer == nullptr || transfer->op->IsCanceled()) {
    return 1;
  }
  // Body bytes libcurl wrote to the connection since the last rewind. For a
  // chunked upload its counter includes the chunk framing, so the count is
  // capped at the body bytes libcurl was given.
  const curl_off_t sent = ulnow - transfer->upload_counter_base;
  if (sent > 0) {
    transfer->op->RecordUploadBytesSent(
        (std::min)(static_cast<int64_t>(sent),
                   static_cast<int64_t>(transfer->bytes_fed_to_curl)));
  }
  return 0;
}

class CurlHttpEngine {
 public:
  static CurlHttpEngine& Instance() {
    static auto* engine = new CurlHttpEngine();
    return *engine;
  }

  void StartOperation(const std::shared_ptr<HttpOperation>& op) {
    int64_t id = op->id;
    {
      std::lock_guard<std::mutex> lock(op->mutex);
      if (op->IsCanceled()) {
        return;
      }
      op->on_request_data_changed = [this, id]() { EnqueueResumeUpload(id); };
      op->on_response_space_available = [this, id]() {
        EnqueueResumeDownload(id);
      };
      op->on_cancel = [this, id]() { EnqueueCancel(id); };
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      pending_starts_.push_back(op);
    }
    WakeLoop();
  }

 private:
  CurlHttpEngine() {
    // Share reference-counted curl_global_init lifetime with firebase_rest_lib
    // without spawning an unused CurlThread, ensuring App::Dispose() never
    // tears down libcurl globals underneath active HTTP operations.
    ::firebase::rest::curl::AcquireCurlGlobal();

    multi_.reset(curl_multi_init());
    if (multi_ != nullptr) {
      curl_multi_setopt(multi_.get(), CURLMOPT_MAX_HOST_CONNECTIONS, 16L);
      curl_multi_setopt(multi_.get(), CURLMOPT_MAX_TOTAL_CONNECTIONS, 64L);
    }
    worker_ = std::thread([this]() { RunLoop(); });
    worker_.detach();
  }

  void EnqueueResumeUpload(int64_t id) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pending_upload_resumes_.push_back(id);
    }
    WakeLoop();
  }

  void EnqueueResumeDownload(int64_t id) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pending_download_resumes_.push_back(id);
    }
    WakeLoop();
  }

  void EnqueueCancel(int64_t id) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pending_cancels_.push_back(id);
    }
    WakeLoop();
  }

  void WakeLoop() {
    if (multi_ != nullptr) {
      curl_multi_wakeup(multi_.get());
    }
    cv_.notify_one();
  }

  std::unique_ptr<CurlTransfer> BuildTransfer(
      const std::shared_ptr<HttpOperation>& op) {
    if (!IsHttpOrHttpsUrl(op->url)) {
      op->MarkFailed("Unsupported URI scheme; only http and https are allowed.",
                     kHttpErrorInvalidRequest);
      return nullptr;
    }

    const int64_t content_length = op->content_length;
    bool is_get = AsciiEqualsIgnoreCase(op->method, "GET");
    bool is_head = AsciiEqualsIgnoreCase(op->method, "HEAD");
    if ((is_get || is_head) &&
        (content_length > 0 || content_length == kChunkedRequestContent)) {
      op->MarkFailed("GET and HEAD requests cannot send a request body.",
                     kHttpErrorInvalidRequest);
      return nullptr;
    }

    ::firebase::rest::curl::UniqueEasy easy(curl_easy_init());
    if (easy == nullptr) {
      op->MarkFailed("Failed to initialize native libcurl handle.",
                     kHttpErrorOther);
      return nullptr;
    }

    if (auto setup_error = ApplyCurlConnectionOptions(
            easy.get(), "http,https", op->url, op->proxy_url)) {
      op->MarkFailed(setup_error->message, setup_error->error_class);
      return nullptr;
    }

    auto transfer = std::make_unique<CurlTransfer>();
    transfer->op = op;
    transfer->error_buf[0] = '\0';

    CURL* raw_easy = easy.get();
    CURLcode opt_err = CURLE_OK;
    ApplyOpt(raw_easy, CURLOPT_ERRORBUFFER, transfer->error_buf, &opt_err);
    ApplyOpt(raw_easy, CURLOPT_BUFFERSIZE, 256L * 1024L, &opt_err);
    ApplyOpt(raw_easy, CURLOPT_UPLOAD_BUFFERSIZE, 256L * 1024L, &opt_err);

    ApplyOpt(raw_easy, CURLOPT_URL, op->url.c_str(), &opt_err);
    ApplyOpt(raw_easy, CURLOPT_PRIVATE, transfer.get(), &opt_err);
    ApplyOpt(raw_easy, CURLOPT_HEADERFUNCTION, OnCurlHeader, &opt_err);
    ApplyOpt(raw_easy, CURLOPT_HEADERDATA, transfer.get(), &opt_err);
    ApplyOpt(raw_easy, CURLOPT_WRITEFUNCTION, OnCurlWrite, &opt_err);
    ApplyOpt(raw_easy, CURLOPT_WRITEDATA, transfer.get(), &opt_err);

    bool has_expect = HasHeaderIgnoreCase(op->request_headers, "Expect");
    bool has_transfer_encoding =
        HasHeaderIgnoreCase(op->request_headers, "Transfer-Encoding");
    bool has_content_length =
        HasHeaderIgnoreCase(op->request_headers, "Content-Length");

    ::firebase::rest::curl::UniqueSList header_list;
    for (const auto& kv : op->request_headers) {
      const std::string line = CurlHeaderLine(kv.first, kv.second);
      if (!AppendSList(&header_list, line.c_str())) {
        op->MarkFailed("Out of memory building request headers.",
                       kHttpErrorOther);
        return nullptr;
      }
    }
    if (!has_expect) {
      // Disable libcurl's automatic "Expect: 100-continue" wait on uploads.
      if (!AppendSList(&header_list, "Expect:")) {
        op->MarkFailed("Out of memory building request headers.",
                       kHttpErrorOther);
        return nullptr;
      }
    }

    bool no_body = content_length == kNoRequestContent ||
                   ((is_get || is_head) && content_length == 0);
    if (no_body) {
      if (is_head) {
        ApplyOpt(raw_easy, CURLOPT_NOBODY, 1L, &opt_err);
      } else if (is_get) {
        ApplyOpt(raw_easy, CURLOPT_HTTPGET, 1L, &opt_err);
      } else {
        ApplyOpt(raw_easy, CURLOPT_CUSTOMREQUEST, op->method.c_str(), &opt_err);
        if (!has_content_length &&
            (AsciiEqualsIgnoreCase(op->method, "POST") ||
             AsciiEqualsIgnoreCase(op->method, "PUT") ||
             AsciiEqualsIgnoreCase(op->method, "PATCH"))) {
          if (!AppendSList(&header_list, "Content-Length: 0")) {
            op->MarkFailed("Out of memory building request headers.",
                           kHttpErrorOther);
            return nullptr;
          }
        }
      }
    } else {
      if (!op->request_body_file_path.empty()) {
        transfer->upload_file =
            OpenReadOnlyBinaryFile(op->request_body_file_path);
        if (transfer->upload_file == nullptr ||
            !SeekFile(transfer->upload_file.get(),
                      op->request_body_file_offset)) {
          op->MarkFailed("Failed to open or seek request body file.",
                         kHttpErrorOther);
          return nullptr;
        }
        transfer->upload_file_remaining = op->request_body_file_length;
      }
      transfer->request_body_open = true;
      ApplyOpt(raw_easy, CURLOPT_UPLOAD, 1L, &opt_err);
      ApplyOpt(raw_easy, CURLOPT_CUSTOMREQUEST, op->method.c_str(), &opt_err);
      ApplyOpt(raw_easy, CURLOPT_READFUNCTION, OnCurlRead, &opt_err);
      ApplyOpt(raw_easy, CURLOPT_READDATA, transfer.get(), &opt_err);
      ApplyOpt(raw_easy, CURLOPT_SEEKFUNCTION, OnCurlSeek, &opt_err);
      ApplyOpt(raw_easy, CURLOPT_SEEKDATA, transfer.get(), &opt_err);
      ApplyOpt(raw_easy, CURLOPT_NOPROGRESS, 0L, &opt_err);
      ApplyOpt(raw_easy, CURLOPT_XFERINFOFUNCTION, OnCurlXferInfo, &opt_err);
      ApplyOpt(raw_easy, CURLOPT_XFERINFODATA, transfer.get(), &opt_err);
      if (content_length >= 0) {
        ApplyOpt(raw_easy, CURLOPT_INFILESIZE_LARGE,
                 static_cast<curl_off_t>(content_length), &opt_err);
      } else if (!has_transfer_encoding) {
        if (!AppendSList(&header_list, "Transfer-Encoding: chunked")) {
          op->MarkFailed("Out of memory building request headers.",
                         kHttpErrorOther);
          return nullptr;
        }
      }
    }

    transfer->headers = std::move(header_list);
    if (transfer->headers != nullptr) {
      ApplyOpt(raw_easy, CURLOPT_HTTPHEADER, transfer->headers.get(), &opt_err);
    }

    if (opt_err != CURLE_OK) {
      op->MarkFailed(curl_easy_strerror(opt_err),
                     ClassifyCurlError(opt_err, op->IsCanceled()));
      return nullptr;
    }

    transfer->easy = std::move(easy);
    return transfer;
  }

  void FailAllActive(CURLMcode mc) {
    std::string err = curl_multi_strerror(mc);
    std::unordered_map<int64_t, std::unique_ptr<CurlTransfer>> failed;
    failed.swap(active_);
    for (auto& kv : failed) {
      if (kv.second) {
        curl_multi_remove_handle(multi_.get(), kv.second->easy.get());
        if (!kv.second->op->IsCanceled()) {
          kv.second->op->MarkFailed(err, kHttpErrorOther);
        }
      }
    }
  }

  // Idle watchdog, see `kHttpIdleTimeoutSeconds`. Fails every transfer on
  // which no byte moved for `HttpIdleTimeout()` and returns how long the loop
  // may wait before another transfer can be due.
  std::chrono::milliseconds FailIdleTransfers() {
    const Clock::time_point now = Clock::now();
    const std::chrono::milliseconds idle_timeout = HttpIdleTimeout();
    Clock::duration wait = idle_timeout;
    std::vector<int64_t> timed_out;
    for (auto& kv : active_) {
      CurlTransfer& t = *kv.second;
      curl_off_t sent = 0;
      curl_easy_getinfo(t.easy.get(), CURLINFO_SIZE_UPLOAD_T, &sent);
      // Every byte libcurl was given is on the connection, and it waits for
      // the caller to write more.
      const bool waits_for_caller =
          t.upload_paused && t.request_body_open &&
          sent - t.upload_counter_base >=
              static_cast<curl_off_t>(t.bytes_fed_to_curl);
      if (sent != t.idle_upload_counter || t.download_paused ||
          waits_for_caller) {
        t.idle_upload_counter = sent;
        t.last_activity = now;
      }
      const Clock::duration idle = now - t.last_activity;
      if (idle >= idle_timeout) {
        timed_out.push_back(kv.first);
      } else {
        wait = (std::min<Clock::duration>)(wait, idle_timeout - idle);
      }
    }
    for (int64_t id : timed_out) {
      auto it = active_.find(id);
      std::unique_ptr<CurlTransfer> t = std::move(it->second);
      curl_multi_remove_handle(multi_.get(), t->easy.get());
      active_.erase(it);
      if (!t->op->IsCanceled()) {
        t->op->MarkFailed(
            "The transfer timed out: no data moved in either direction.",
            kHttpErrorTimeout);
      }
    }
    // Round up so the loop does not spin just before a deadline.
    return std::chrono::duration_cast<std::chrono::milliseconds>(wait) +
           std::chrono::milliseconds(1);
  }

  void RunLoop() {
    while (true) {
      std::deque<std::shared_ptr<HttpOperation>> starts;
      std::vector<int64_t> upload_resumes;
      std::vector<int64_t> download_resumes;
      std::vector<int64_t> cancels;

      {
        std::unique_lock<std::mutex> lock(mutex_);
        if (active_.empty() && pending_starts_.empty() &&
            pending_cancels_.empty()) {
          cv_.wait(lock, [this]() {
            return !pending_starts_.empty() || !pending_cancels_.empty();
          });
        }
        starts.swap(pending_starts_);
        upload_resumes.swap(pending_upload_resumes_);
        download_resumes.swap(pending_download_resumes_);
        cancels.swap(pending_cancels_);
      }

      for (int64_t id : cancels) {
        auto it = active_.find(id);
        if (it != active_.end()) {
          curl_multi_remove_handle(multi_.get(), it->second->easy.get());
          active_.erase(it);
        }
      }

      for (const auto& op : starts) {
        if (op->IsCanceled() || active_.find(op->id) != active_.end()) {
          continue;
        }
        if (multi_ == nullptr) {
          op->MarkFailed("Native libcurl multi engine failed to initialize.",
                         kHttpErrorOther);
          continue;
        }
        auto transfer = BuildTransfer(op);
        if (!transfer) {
          continue;
        }
        CURLMcode mc =
            curl_multi_add_handle(multi_.get(), transfer->easy.get());
        if (mc != CURLM_OK) {
          op->MarkFailed(curl_multi_strerror(mc), kHttpErrorOther);
          continue;
        }
        transfer->last_activity = Clock::now();
        active_.emplace(op->id, std::move(transfer));
      }

      auto apply_pause_mask = [](CurlTransfer& t) {
        int mask = (t.upload_paused ? CURLPAUSE_SEND : CURLPAUSE_SEND_CONT) |
                   (t.download_paused ? CURLPAUSE_RECV : CURLPAUSE_RECV_CONT);
        curl_easy_pause(t.easy.get(), mask);
      };

      for (int64_t id : upload_resumes) {
        auto it = active_.find(id);
        if (it != active_.end() && it->second->upload_paused) {
          it->second->upload_paused = false;
          apply_pause_mask(*it->second);
        }
      }

      for (int64_t id : download_resumes) {
        auto it = active_.find(id);
        if (it != active_.end() && it->second->download_paused) {
          it->second->download_paused = false;
          apply_pause_mask(*it->second);
        }
      }

      if (active_.empty()) {
        continue;
      }

      int still_running = 0;
      CURLMcode perform_rc = curl_multi_perform(multi_.get(), &still_running);
      if (perform_rc != CURLM_OK && perform_rc != CURLM_CALL_MULTI_PERFORM) {
        FailAllActive(perform_rc);
        continue;
      }

      int msgs_left = 0;
      while (CURLMsg* msg = curl_multi_info_read(multi_.get(), &msgs_left)) {
        if (msg->msg != CURLMSG_DONE) {
          continue;
        }
        // Extract fields from `msg` before `curl_multi_remove_handle()`, which
        // invalidates the CURLMsg pointer returned by `curl_multi_info_read()`.
        CURL* easy_handle = msg->easy_handle;
        CURLcode result = msg->data.result;
        CurlTransfer* raw_transfer = nullptr;
        curl_easy_getinfo(easy_handle, CURLINFO_PRIVATE, &raw_transfer);
        if (raw_transfer == nullptr) {
          curl_multi_remove_handle(multi_.get(), easy_handle);
          continue;
        }

        int64_t id = raw_transfer->op->id;
        auto it = active_.find(id);
        std::unique_ptr<CurlTransfer> owned_transfer;
        curl_multi_remove_handle(multi_.get(), easy_handle);
        if (it != active_.end()) {
          owned_transfer = std::move(it->second);
          active_.erase(it);
        }
        if (!owned_transfer) {
          continue;
        }

        if (!owned_transfer->op->IsCanceled()) {
          if (result == CURLE_OK) {
            if (!owned_transfer->headers_committed) {
              long code = 0;  // NOLINT
              curl_easy_getinfo(owned_transfer->easy.get(),
                                CURLINFO_RESPONSE_CODE, &code);
              if (owned_transfer->staged_status <= 0 && code > 0) {
                owned_transfer->staged_status = static_cast<int32_t>(code);
              }
              owned_transfer->CommitStagedHeadersIfNeeded();
            }
            owned_transfer->op->MarkResponseComplete();
          } else {
            std::string err = !owned_transfer->file_read_error.empty()
                                  ? owned_transfer->file_read_error
                                  : (owned_transfer->error_buf[0] != '\0'
                                         ? std::string(owned_transfer->error_buf)
                                         : std::string(curl_easy_strerror(result)));
            owned_transfer->op->MarkFailed(
                err, ClassifyCurlError(result, owned_transfer->op->IsCanceled()));
          }
        }
      }

      const std::chrono::milliseconds idle_wait = FailIdleTransfers();

      if (!active_.empty()) {
        // libcurl pauses socket writes (`Curl_xfer_pause_send`) whenever
        // `OnCurlRead` returns `CURL_READFUNC_PAUSE`, even if bytes from an
        // earlier read are still buffered in `data->req.sendbuf` after EAGAIN.
        // While any paused upload still has unflushed bytes, poll briefly and
        // bump it so `Curl_req_send_more` flushes `sendbuf` onto the wire.
        std::vector<int64_t> stranded_uploads;
        for (const auto& kv : active_) {
          const CurlTransfer& t = *kv.second;
          if (t.upload_paused && t.request_body_open &&
              t.bytes_fed_to_curl > 0) {
            curl_off_t sent = 0;
            if (curl_easy_getinfo(t.easy.get(), CURLINFO_SIZE_UPLOAD_T,
                                  &sent) == CURLE_OK &&
                sent >= t.upload_counter_base &&
                static_cast<uint64_t>(sent - t.upload_counter_base) <
                    t.bytes_fed_to_curl) {
              stranded_uploads.push_back(kv.first);
            }
          }
        }
        int poll_timeout_ms = stranded_uploads.empty() ? 1000 : 10;
        if (idle_wait.count() < poll_timeout_ms) {
          poll_timeout_ms = static_cast<int>(idle_wait.count());
        }
        int numfds = 0;
        CURLMcode poll_rc = curl_multi_poll(multi_.get(), nullptr, 0,
                                            poll_timeout_ms, &numfds);
        if (poll_rc != CURLM_OK) {
          FailAllActive(poll_rc);
        } else {
          for (int64_t id : stranded_uploads) {
            auto it = active_.find(id);
            if (it != active_.end() && it->second->upload_paused &&
                it->second->request_body_open) {
              it->second->upload_paused = false;
              apply_pause_mask(*it->second);
            }
          }
        }
      }
    }
  }

  ::firebase::rest::curl::UniqueMulti multi_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::shared_ptr<HttpOperation>> pending_starts_;
  std::vector<int64_t> pending_upload_resumes_;
  std::vector<int64_t> pending_download_resumes_;
  std::vector<int64_t> pending_cancels_;
  std::unordered_map<int64_t, std::unique_ptr<CurlTransfer>> active_;
  std::thread worker_;
};

}  // namespace

void StartPlatformHttpOperation(const std::shared_ptr<HttpOperation>& op) {
  CurlHttpEngine::Instance().StartOperation(op);
}

bool PlatformSupportsRequestBodyFile(int64_t offset, int64_t length,
                                     int64_t file_size) {
  if (offset < 0 || length <= 0 || file_size < 0 || offset > file_size ||
      length > file_size - offset) {
    return false;
  }
#if !defined(_WIN32)
  if (static_cast<int64_t>(static_cast<off_t>(offset)) != offset) {
    return false;
  }
#endif
  return true;
}

}  // namespace http
}  // namespace firebase
