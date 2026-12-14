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

#ifndef FIREBASE_STORAGE_SRC_DESKTOP_CURL_REQUESTS_H_
#define FIREBASE_STORAGE_SRC_DESKTOP_CURL_REQUESTS_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>

#include "app/rest/request.h"
#include "app/rest/request_binary.h"
#include "app/rest/request_file.h"
#include "app/rest/response.h"
#include "app/rest/util.h"
#include "storage/src/include/firebase/storage/common.h"

namespace firebase {
namespace storage {
namespace internal {

class DesktopOperation;

extern const char* const kInvalidJsonResponse;

// Maps HTTP status codes onto Firebase Storage Error codes.
Error HttpToErrorCode(int http_status);

// Outcome of a single HTTP attempt reported back to OperationExecutor.
struct AttemptOutcome {
  int http_status = 0;
  bool cancelled = false;
  bool timed_out = false;
  bool local_file_error = false;
  bool buffer_overflow = false;
  Error mapped_error = kErrorNone;
  size_t bytes_transferred = 0;
  std::string error_message;
  std::string response_body;  // Metadata/List JSON or non-200 error body.
};

// Utility class for parsing a Storage REST error response (in JSON form):
//   { "error": { "code": 403, "message": "Permission denied." } }
class StorageNetworkError : public rest::util::JsonData {
 public:
  StorageNetworkError() : error_code_(0), is_valid_(false) {}

  bool Parse(const char* json_txt) override;
  int error_code() const { return error_code_; }
  const std::string& error_message() const { return error_message_; }
  bool is_valid() override { return is_valid_; }

 private:
  int error_code_;
  std::string error_message_;
  bool is_valid_;
};

// Base REST request that aborts immediately when the owning DesktopOperation
// is cancelled or shutting down.
class AttemptRequest : public rest::Request {
 public:
  AttemptRequest(std::weak_ptr<DesktopOperation> op, bool report_progress);
  size_t ReadBody(char* buffer, size_t length, bool* abort) override;

 private:
  std::weak_ptr<DesktopOperation> op_;
  bool report_progress_ = false;
};

// Streaming binary upload request for PutBytes with cancellation abort and
// upload byte-progress reporting.
class AttemptRequestBinary : public rest::RequestBinary {
 public:
  AttemptRequestBinary(const char* buffer, size_t buffer_size,
                       std::weak_ptr<DesktopOperation> op,
                       bool report_progress);
  size_t ReadBody(char* buffer, size_t length, bool* abort) override;

 private:
  std::weak_ptr<DesktopOperation> op_;
  bool report_progress_ = true;
  size_t total_bytes_ = 0;
  size_t bytes_sent_ = 0;
};

// Streaming file upload request for PutFile with cancellation abort and
// upload byte-progress reporting.
class AttemptRequestFile : public rest::RequestFile {
 public:
  AttemptRequestFile(const char* filename, size_t offset,
                     std::weak_ptr<DesktopOperation> op, bool report_progress);
  size_t ReadBody(char* buffer, size_t length, bool* abort) override;

 private:
  std::weak_ptr<DesktopOperation> op_;
  bool report_progress_ = true;
  size_t total_bytes_ = 0;
  size_t bytes_sent_ = 0;
};

// Per-attempt REST response handler running on CurlThread. Never invokes user
// callbacks, constructs Metadata/StorageReference, or deletes RestAttempt;
// posts AttemptFinishedEvent to OperationExecutor instead.
class AttemptResponse : public rest::Response {
 public:
  AttemptResponse(std::weak_ptr<DesktopOperation> op, uint64_t attempt_id,
                  bool report_progress);
  ~AttemptResponse() override;

  bool ProcessHeader(const char* buffer, size_t length) override;
  bool ProcessBody(const char* buffer, size_t length) override;
  void MarkCompleted() override;
  void MarkFailed() override;

 private:
  void FinishAttempt(bool transport_failed);

  std::weak_ptr<DesktopOperation> op_;
  uint64_t attempt_id_ = 0;
  bool report_progress_ = true;
  bool buffer_overflow_ = false;
  bool local_file_error_ = false;
  std::fstream file_;
  size_t bytes_written_ = 0;
  std::string body_buffer_;
  std::string error_buffer_;
  std::atomic<bool> finished_{false};
};

}  // namespace internal
}  // namespace storage
}  // namespace firebase

#endif  // FIREBASE_STORAGE_SRC_DESKTOP_CURL_REQUESTS_H_
