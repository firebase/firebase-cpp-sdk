// Copyright 2017 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "storage/src/desktop/curl_requests.h"

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <utility>

#include "app/rest/util.h"
#include "storage/src/desktop/desktop_operation.h"
#include "storage/src/include/firebase/storage/common.h"

namespace firebase {
namespace storage {
namespace internal {

const char* const kInvalidJsonResponse =
    "The server did not return a valid JSON response.  "
    "Contact Firebase support if this issue persists.";

namespace {

bool AsciiCaseInsensitiveEquals(const std::string& a, const char* b) {
  size_t i = 0;
  for (; i < a.size() && b[i] != '\0'; ++i) {
    unsigned char ca = static_cast<unsigned char>(a[i]);
    unsigned char cb = static_cast<unsigned char>(b[i]);
    if (std::tolower(ca) != std::tolower(cb)) {
      return false;
    }
  }
  return i == a.size() && b[i] == '\0';
}

bool TryParseContentLengthHeader(const char* buffer, size_t length,
                                 int64_t* value_out) {
  std::string line(buffer, length);
  size_t colon = line.find(rest::util::kHttpHeaderSeparator);
  if (colon == std::string::npos) return false;
  std::string key = rest::util::TrimWhitespace(line.substr(0, colon));
  if (!AsciiCaseInsensitiveEquals(key, "content-length")) return false;
  std::string value = rest::util::TrimWhitespace(line.substr(colon + 1));
  if (value.empty()) return false;
  char* endptr = nullptr;
  errno = 0;
  long long parsed = std::strtoll(value.c_str(), &endptr, 10);
  if (errno == ERANGE || endptr == value.c_str() || *endptr != '\0' ||
      parsed < 0 || parsed > std::numeric_limits<int64_t>::max()) {
    return false;
  }
  *value_out = static_cast<int64_t>(parsed);
  return true;
}

}  // namespace

Error HttpToErrorCode(int http_status) {
  switch (http_status) {
    case rest::util::HttpSuccess:
      return kErrorNone;
    case rest::util::HttpBadRequest:
      return kErrorUnknown;
    case rest::util::HttpUnauthorized:
      return kErrorUnauthenticated;
    case rest::util::HttpPaymentRequired:
      return kErrorQuotaExceeded;
    case rest::util::HttpForbidden:
      return kErrorUnauthorized;
    case rest::util::HttpNotFound:
      return kErrorObjectNotFound;
    default:
      return kErrorUnknown;
  }
}

bool StorageNetworkError::Parse(const char* json_txt) {
  if (!rest::util::JsonData::Parse(json_txt)) return false;

  if (!root_.is_map()) return false;
  if (root_.map().find(Variant("error")) == root_.map().end()) return false;
  Variant error = root_.map()[Variant("error")];
  if (!error.is_map()) return false;
  if (error.map().find(Variant("code")) == error.map().end() ||
      error.map().find(Variant("message")) == error.map().end()) {
    return false;
  }
  if (!error.map()[Variant("code")].is_int64() ||
      !error.map()[Variant("message")].is_string()) {
    return false;
  }
  error_code_ = static_cast<int>(error.map()[Variant("code")].int64_value());
  error_message_ = error.map()[Variant("message")].string_value() +
                   std::string("  Http Code: ") +
                   error.map()[Variant("code")].AsString().string_value();
  is_valid_ = true;
  return true;
}

AttemptRequest::AttemptRequest(std::weak_ptr<DesktopOperation> op,
                               bool report_progress)
    : op_(std::move(op)), report_progress_(report_progress) {}

size_t AttemptRequest::ReadBody(char* buffer, size_t length, bool* abort) {
  auto op = op_.lock();
  if (!op || op->is_cancelled_or_shutting_down()) {
    if (abort) *abort = true;
    return 0;
  }
  (void)report_progress_;
  return rest::Request::ReadBody(buffer, length, abort);
}

AttemptRequestBinary::AttemptRequestBinary(const char* buffer,
                                           size_t buffer_size,
                                           std::weak_ptr<DesktopOperation> op,
                                           bool report_progress)
    : rest::RequestBinary(buffer != nullptr ? buffer : "",
                          buffer != nullptr ? buffer_size : 0),
      op_(std::move(op)),
      report_progress_(report_progress),
      total_bytes_(buffer != nullptr ? buffer_size : 0) {}

size_t AttemptRequestBinary::ReadBody(char* buffer, size_t length,
                                      bool* abort) {
  auto op = op_.lock();
  if (!op || op->is_cancelled_or_shutting_down()) {
    if (abort) *abort = true;
    return 0;
  }
  size_t read_size = rest::RequestBinary::ReadBody(buffer, length, abort);
  if (read_size > 0) {
    bytes_sent_ += read_size;
    op->OnTransferProgress(static_cast<int64_t>(bytes_sent_),
                           static_cast<int64_t>(total_bytes_),
                           report_progress_);
  }
  return read_size;
}

AttemptRequestFile::AttemptRequestFile(const char* filename, size_t offset,
                                       std::weak_ptr<DesktopOperation> op,
                                       bool report_progress)
    : rest::RequestFile(filename, offset),
      op_(std::move(op)),
      report_progress_(report_progress),
      total_bytes_(file_size()) {}

size_t AttemptRequestFile::ReadBody(char* buffer, size_t length, bool* abort) {
  auto op = op_.lock();
  if (!op || op->is_cancelled_or_shutting_down()) {
    if (abort) *abort = true;
    return 0;
  }
  size_t read_size = rest::RequestFile::ReadBody(buffer, length, abort);
  if (read_size > 0) {
    bytes_sent_ += read_size;
    op->OnTransferProgress(static_cast<int64_t>(bytes_sent_),
                           static_cast<int64_t>(total_bytes_),
                           report_progress_);
  }
  return read_size;
}

AttemptResponse::AttemptResponse(std::weak_ptr<DesktopOperation> op,
                                 uint64_t attempt_id, bool report_progress)
    : op_(std::move(op)),
      attempt_id_(attempt_id),
      report_progress_(report_progress) {}

AttemptResponse::~AttemptResponse() {
  if (file_.is_open()) {
    file_.close();
  }
}

bool AttemptResponse::ProcessHeader(const char* buffer, size_t length) {
  if (!rest::Response::ProcessHeader(buffer, length)) {
    return false;
  }
  auto op = op_.lock();
  if (!op || op->is_cancelled_or_shutting_down()) {
    return false;
  }
  const OperationKind kind = op->spec().kind;
  if (report_progress_ &&
      (kind == OperationKind::kGetFile || kind == OperationKind::kGetBytes) &&
      status() == rest::util::HttpSuccess) {
    int64_t content_length = -1;
    if (TryParseContentLengthHeader(buffer, length, &content_length)) {
      op->OnTransferProgress(/*bytes_transferred=*/-1, content_length,
                             report_progress_);
    }
  }
  return true;
}

bool AttemptResponse::ProcessBody(const char* buffer, size_t length) {
  auto op = op_.lock();
  if (!op || op->is_cancelled_or_shutting_down()) {
    return false;
  }

  const OperationSpec& spec = op->spec();
  switch (spec.kind) {
    case OperationKind::kGetBytes: {
      if (status() == rest::util::HttpSuccess) {
        if (length > spec.buffer_size - bytes_written_) {
          buffer_overflow_ = true;
          return false;
        }
        if (length > 0 && spec.download_buffer != nullptr) {
          std::memcpy(static_cast<char*>(spec.download_buffer) + bytes_written_,
                      buffer, length);
          bytes_written_ += length;
          op->OnTransferProgress(static_cast<int64_t>(bytes_written_),
                                 /*total_byte_count=*/-1, report_progress_);
        }
      } else {
        // Isolate non-200 error bodies so caller download buffer stays intact.
        error_buffer_.append(buffer, length);
      }
      return true;
    }
    case OperationKind::kGetFile: {
      if (status() == rest::util::HttpSuccess) {
        if (!file_.is_open()) {
          file_.open(spec.local_file_path,
                     std::ios::out | std::ios::binary | std::ios::trunc);
          if (!file_.is_open()) {
            local_file_error_ = true;
            return false;
          }
        }
        if (length > 0) {
          file_.write(buffer, static_cast<std::streamsize>(length));
          if (!file_.good()) {
            local_file_error_ = true;
            return false;
          }
          bytes_written_ += length;
          op->OnTransferProgress(static_cast<int64_t>(bytes_written_),
                                 /*total_byte_count=*/-1, report_progress_);
        }
      } else {
        error_buffer_.append(buffer, length);
      }
      return true;
    }
    default: {
      body_buffer_.append(buffer, length);
      return true;
    }
  }
}

void AttemptResponse::MarkCompleted() {
  rest::Response::MarkCompleted();
  FinishAttempt(/*transport_failed=*/false);
}

void AttemptResponse::MarkFailed() {
  rest::Response::MarkFailed();
  FinishAttempt(/*transport_failed=*/true);
}

void AttemptResponse::FinishAttempt(bool transport_failed) {
  if (finished_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }

  if (file_.is_open()) {
    file_.flush();
    if (!file_.good()) {
      local_file_error_ = true;
    }
    file_.close();
  }

  auto op = op_.lock();
  if (!op) {
    return;
  }

  AttemptOutcome outcome;
  outcome.http_status = status();
  outcome.buffer_overflow = buffer_overflow_;
  outcome.local_file_error = local_file_error_;
  outcome.bytes_transferred = bytes_written_;
  if (local_file_error_) {
    outcome.error_message = "Could not write file.";
  }

  const bool op_cancelled = op->is_cancelled_or_shutting_down();
  if (!buffer_overflow_ && !local_file_error_) {
    if (op_cancelled) {
      outcome.cancelled = true;
    } else if (transport_failed) {
      if (status() == rest::util::HttpRequestTimeout) {
        outcome.timed_out = true;
      } else if (status() == rest::util::HttpNoContent) {
        outcome.cancelled = true;
      }
    }
  }

  const OperationKind kind = op->spec().kind;
  if (kind == OperationKind::kGetBytes || kind == OperationKind::kGetFile) {
    outcome.response_body = std::move(error_buffer_);
  } else {
    outcome.response_body = std::move(body_buffer_);
  }

  op->PostAttemptFinished(attempt_id_, std::move(outcome));
}

}  // namespace internal
}  // namespace storage
}  // namespace firebase
