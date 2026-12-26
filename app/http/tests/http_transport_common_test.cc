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
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/http/http_transport.h"
#include "gtest/gtest.h"

namespace firebase {
namespace http {
namespace {

TEST(HttpTransportCommonTest, IsHttpOrHttpsUrlChecksSchemeOnly) {
  EXPECT_TRUE(IsHttpOrHttpsUrl("http://localhost/foo?bar=1"));
  EXPECT_TRUE(
      IsHttpOrHttpsUrl("HTTPS://FireBaseStorage.GoogleAPIs.com/v0/b/x"));
  EXPECT_TRUE(IsHttpOrHttpsUrl("HtTp://127.0.0.1:5001/proj/us/fn"));
  EXPECT_TRUE(IsHttpOrHttpsUrl("https://[::1]:8443/path"));
  EXPECT_TRUE(IsHttpOrHttpsUrl("http://x"));

  EXPECT_FALSE(IsHttpOrHttpsUrl(""));
  EXPECT_FALSE(IsHttpOrHttpsUrl("http://"));
  EXPECT_FALSE(IsHttpOrHttpsUrl("https://"));
  EXPECT_FALSE(IsHttpOrHttpsUrl("file:///etc/passwd"));
  EXPECT_FALSE(IsHttpOrHttpsUrl("ftp://example.com/a"));
  EXPECT_FALSE(IsHttpOrHttpsUrl("httpx://example.com/a"));
  EXPECT_FALSE(IsHttpOrHttpsUrl("http:/example.com/a"));
  EXPECT_FALSE(IsHttpOrHttpsUrl("example.com/a"));
  // Whitespace and control characters are rejected anywhere in the URL.
  EXPECT_FALSE(IsHttpOrHttpsUrl(" http://example.com/a"));
  EXPECT_FALSE(IsHttpOrHttpsUrl("http://example.com/a "));
  EXPECT_FALSE(IsHttpOrHttpsUrl("http://example.com/a b"));
  EXPECT_FALSE(IsHttpOrHttpsUrl("http://example.com/a\tb"));
  EXPECT_FALSE(IsHttpOrHttpsUrl("http://example.com/a\r\nHost: other"));
  EXPECT_FALSE(IsHttpOrHttpsUrl("http://example.com/a\x7f"));
  EXPECT_FALSE(
      IsHttpOrHttpsUrl(std::string_view("http://example.com/a\0b", 22)));
}

TEST(HttpTransportCommonTest, IsValidHttpMethodRequiresToken) {
  EXPECT_TRUE(IsValidHttpMethod("GET"));
  EXPECT_TRUE(IsValidHttpMethod("PATCH"));
  EXPECT_TRUE(IsValidHttpMethod("M-SEARCH"));
  EXPECT_TRUE(IsValidHttpMethod("get"));

  EXPECT_FALSE(IsValidHttpMethod(""));
  EXPECT_FALSE(IsValidHttpMethod("GE T"));
  EXPECT_FALSE(IsValidHttpMethod("GET\r\n"));
  EXPECT_FALSE(IsValidHttpMethod("GET/1"));
  EXPECT_FALSE(IsValidHttpMethod("G:ET"));
  EXPECT_FALSE(IsValidHttpMethod(std::string_view("GET\0", 4)));
}

TEST(HttpTransportCommonTest, ParsePackedHeadersPreservesDuplicates) {
  std::vector<std::pair<std::string, std::string>> headers;
  ASSERT_TRUE(
      TryParsePackedHeaders("Authorization\tBearer tok\n"
                            "X-Multi\tfirst\r\n"
                            "X-Multi\tsecond\n"
                            "Content-Type\tapplication/json\n",
                            &headers));
  ASSERT_EQ(headers.size(), 4u);
  EXPECT_EQ(headers[0], std::make_pair(std::string("Authorization"),
                                       std::string("Bearer tok")));
  EXPECT_EQ(headers[1],
            std::make_pair(std::string("X-Multi"), std::string("first")));
  EXPECT_EQ(headers[2],
            std::make_pair(std::string("X-Multi"), std::string("second")));
  EXPECT_EQ(headers[3], std::make_pair(std::string("Content-Type"),
                                       std::string("application/json")));

  // The separator is a tab; `Name: Value` lines are not accepted.
  EXPECT_FALSE(
      TryParsePackedHeaders("Content-Type: application/json\n", &headers));
  EXPECT_TRUE(headers.empty());
}

TEST(HttpTransportCommonTest, HeaderValidationRejectsCrLfNulAndBadTokens) {
  EXPECT_TRUE(IsValidHeaderName("X-Custom-Token_1"));
  EXPECT_FALSE(IsValidHeaderName(""));
  EXPECT_FALSE(IsValidHeaderName("Bad Name"));
  EXPECT_FALSE(IsValidHeaderName("Bad:Name"));
  EXPECT_FALSE(IsValidHeaderName("Bad\rName"));
  EXPECT_FALSE(IsValidHeaderName("Bad\nName"));
  EXPECT_FALSE(IsValidHeaderName(std::string_view("Bad\0Name", 8)));

  EXPECT_TRUE(IsValidHeaderValue("application/json; charset=utf-8"));
  EXPECT_TRUE(IsValidHeaderValue("tab\tok"));
  EXPECT_FALSE(IsValidHeaderValue("bad\rvalue"));
  EXPECT_FALSE(IsValidHeaderValue("bad\nvalue"));
  EXPECT_FALSE(IsValidHeaderValue(std::string_view("bad\0value", 9)));
  EXPECT_FALSE(IsValidHeaderValue("bad\x01value"));

  std::vector<std::pair<std::string, std::string>> out;
  EXPECT_FALSE(TryParsePackedHeaders("X-Foo\tbar\rInjected: 1\n", &out));
  EXPECT_FALSE(
      TryParsePackedHeaders(std::string_view("X-Foo\tbar\0baz\n", 14), &out));
  EXPECT_FALSE(TryParsePackedHeaders("Bad Name\tval\n", &out));
  EXPECT_FALSE(TryParsePackedHeaders("X-Foo\tbar\nno-separator-line\n", &out));

  // CreateOperation also rejects CR/LF in header values.
  HttpRequestOptions opts;
  opts.method = "GET";
  opts.url = "http://127.0.0.1:80/test";
  opts.headers.emplace_back("X-Test", "val\r\nInjected: 1");
  int64_t h = CreateOperation(std::move(opts));
  EXPECT_EQ(HttpPollResponseHeadersInternal(h), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(h), kHttpErrorInvalidRequest);
  HttpDestroyRequestInternal(h);
}

TEST(HttpTransportCommonTest, CreateOperationRejectsInvalidMethod) {
  HttpRequestOptions opts;
  opts.method = "GET\r\nX-Injected: 1";
  opts.url = "http://127.0.0.1:80/method";
  int64_t h = CreateOperation(std::move(opts));
  EXPECT_EQ(HttpPollResponseHeadersInternal(h), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(h), kHttpErrorInvalidRequest);
  EXPECT_EQ(HttpGetErrorInternal(h), "Invalid HTTP request method.");
  HttpDestroyRequestInternal(h);

  int64_t bridged = HttpCreateRequestInternal(
      "PO ST", "http://127.0.0.1:80/bridged-method", "", "", kNoRequestContent);
  EXPECT_EQ(HttpPollResponseHeadersInternal(bridged), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(bridged), kHttpErrorInvalidRequest);
  HttpDestroyRequestInternal(bridged);
}

TEST(HttpTransportCommonTest, InvalidReadWriteArgsAndContentLength) {
  int64_t bad_len = HttpCreateRequestInternal(
      "POST", "http://127.0.0.1:80/bad-len", "", "", -3);
  EXPECT_EQ(HttpPollResponseHeadersInternal(bad_len), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(bad_len), kHttpErrorInvalidRequest);
  EXPECT_FALSE(HttpGetErrorInternal(bad_len).empty());
  HttpDestroyRequestInternal(bad_len);

  int64_t h =
      HttpCreateRequestInternal("POST", "http://127.0.0.1:80/args", "", "", 16);
  ASSERT_GT(h, 0);
  uint8_t buf[16] = {};
  // S5: invalid read arguments must return error (-1), never 0 (EOF).
  EXPECT_EQ(HttpTryReadResponseBodyInternal(h, nullptr, 16),
            kHttpReadErrorOrCanceled);
  EXPECT_EQ(HttpTryReadResponseBodyInternal(h, buf, 0),
            kHttpReadErrorOrCanceled);
  EXPECT_EQ(HttpTryReadResponseBodyInternal(h, buf, -4),
            kHttpReadErrorOrCanceled);

  // Invalid write arguments return -1.
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(h, nullptr, 16), -1);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(h, buf, -1), -1);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(h, buf, 0), 0);

  HttpDestroyRequestInternal(h);
}

TEST(HttpTransportCommonTest, ErrorClassAndCancelAllOperations) {
  int64_t h1 = HttpCreateRequestInternal("GET", "http://127.0.0.1:80/a", "", "",
                                         kNoRequestContent);
  int64_t h2 = HttpCreateRequestInternal("GET", "http://127.0.0.1:80/b", "", "",
                                         kNoRequestContent);
  ASSERT_GT(h1, 0);
  ASSERT_GT(h2, 0);

  auto op1 = FindOperation(h1);
  ASSERT_NE(op1, nullptr);
  op1->MarkFailed("certificate verify failed", kHttpErrorCertificate);
  EXPECT_EQ(HttpGetErrorClassInternal(h1), kHttpErrorCertificate);

  HttpCancelRequestInternal(h2);
  EXPECT_EQ(HttpGetErrorClassInternal(h2), kHttpErrorCanceled);

  int64_t h3 = HttpCreateRequestInternal("GET", "http://127.0.0.1:80/c", "", "",
                                         kNoRequestContent);
  auto op3 = FindOperation(h3);
  ASSERT_NE(op3, nullptr);
  HttpCancelAllRequestsInternal();
  EXPECT_TRUE(op3->IsCanceled());
  EXPECT_EQ(FindOperation(h1), nullptr);
  EXPECT_EQ(FindOperation(h2), nullptr);
  EXPECT_EQ(FindOperation(h3), nullptr);
}

TEST(HttpTransportCommonTest, WakeEventPumpUnblocksInfiniteWait) {
  // Drain any stale events left by earlier unit tests.
  while (HttpWaitNextEventInternal(0) != 0) {
  }

  std::mutex mu;
  std::condition_variable cv;
  bool thread_started = false;
  std::atomic<int64_t> wait_result{-1};

  std::thread waiter([&]() {
    {
      std::lock_guard<std::mutex> lock(mu);
      thread_started = true;
    }
    cv.notify_one();
    wait_result.store(HttpWaitNextEventInternal(-1), std::memory_order_release);
  });

  {
    std::unique_lock<std::mutex> lock(mu);
    cv.wait(lock, [&]() { return thread_started; });
  }
  HttpWakeEventPumpInternal();
  waiter.join();
  EXPECT_EQ(wait_result.load(std::memory_order_acquire), 0);
}

TEST(HttpTransportCommonTest, RequestAndResponsePipeWatermarksAndCancel) {
  while (HttpWaitNextEventInternal(0) != 0) {
  }
  int64_t handle = HttpCreateRequestInternal(
      "POST", "http://127.0.0.1:80/upload", "X-Test\t1\n", "",
      static_cast<int64_t>(kMaxRequestBufferBytes + 1024));
  ASSERT_GT(handle, 0);
  auto op = FindOperation(handle);
  ASSERT_NE(op, nullptr);

  // Fill upload buffer beyond kMaxRequestBufferBytes to test cap & arming.
  std::vector<uint8_t> upload_buf(kMaxRequestBufferBytes + 1024, 0xAB);
  int32_t accepted = HttpTryWriteRequestBodyInternal(
      handle, upload_buf.data(), static_cast<int32_t>(upload_buf.size()));
  EXPECT_EQ(static_cast<size_t>(accepted), kMaxRequestBufferBytes);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(handle, upload_buf.data(), 16), 0);

  // The refused write armed the request-space event. Draining to one byte
  // above the low-water mark does not post it; reaching the mark posts it
  // once.
  std::vector<uint8_t> drain(kMaxRequestBufferBytes);
  bool eof = false;
  const size_t above_low_water =
      kMaxRequestBufferBytes - kLowWaterRequestBytes - 1;
  size_t popped = op->PopRequestBytes(drain.data(), above_low_water, &eof);
  EXPECT_EQ(popped, above_low_water);
  EXPECT_EQ(HttpWaitNextEventInternal(0), 0);
  popped += op->PopRequestBytes(drain.data(), kMaxRequestBufferBytes, &eof);
  EXPECT_EQ(popped, kMaxRequestBufferBytes);
  EXPECT_FALSE(eof);
  int64_t space_event = HttpWaitNextEventInternal(0);
  EXPECT_EQ(space_event >> 8, handle);
  EXPECT_EQ(static_cast<HttpEventKind>(space_event & 0xFF),
            kHttpEventRequestSpaceAvailable);
  EXPECT_EQ(HttpWaitNextEventInternal(0), 0);

  // Commit response headers and push response bytes over high-water mark.
  EXPECT_EQ(HttpPollResponseHeadersInternal(handle), 0);
  op->CommitResponseHeaders(200, "OK", {{"X-A", "1"}, {"X-A", "2"}});
  EXPECT_EQ(HttpPollResponseHeadersInternal(handle), 200);
  EXPECT_EQ(HttpGetResponseHeadersInternal(handle), "OK\nX-A\t1\nX-A\t2\n");

  std::atomic<bool> resumed{false};
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    op->on_response_space_available = [&resumed]() { resumed.store(true); };
  }
  std::vector<uint8_t> big(kMaxResponseBufferBytes, 0x5A);
  EXPECT_TRUE(op->PushResponseBytes(big.data(), big.size()));

  std::vector<uint8_t> out(kMaxResponseBufferBytes);
  int32_t read_n = HttpTryReadResponseBodyInternal(
      handle, out.data(), static_cast<int32_t>(out.size()));
  EXPECT_EQ(static_cast<size_t>(read_n), kMaxResponseBufferBytes);
  EXPECT_TRUE(resumed.load());

  // Next read when empty returns WouldBlock until canceled.
  EXPECT_EQ(HttpTryReadResponseBodyInternal(handle, out.data(), 64),
            kHttpReadWouldBlock);
  HttpCancelRequestInternal(handle);
  EXPECT_EQ(HttpTryReadResponseBodyInternal(handle, out.data(), 64),
            kHttpReadErrorOrCanceled);

  HttpDestroyRequestInternal(handle);
  EXPECT_EQ(FindOperation(handle), nullptr);
}

TEST(HttpTransportCommonTest, MarkResponseCompleteWakesBlockedUploader) {
  while (HttpWaitNextEventInternal(0) != 0) {
  }
  int64_t handle = HttpCreateRequestInternal(
      "PUT", "http://127.0.0.1:80/early-413", "", "",
      static_cast<int64_t>(kMaxRequestBufferBytes * 2));
  ASSERT_GT(handle, 0);
  auto op = FindOperation(handle);
  ASSERT_NE(op, nullptr);

  // Fill request buffer past high-water mark so req_space_armed is set.
  std::vector<uint8_t> chunk(kMaxRequestBufferBytes + 1024, 0xCC);
  int32_t accepted = HttpTryWriteRequestBodyInternal(
      handle, chunk.data(), static_cast<int32_t>(chunk.size()));
  EXPECT_EQ(static_cast<size_t>(accepted), kMaxRequestBufferBytes);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(handle, chunk.data(), 64), 0);

  // Server completes an early clean response without draining the upload.
  op->CommitResponseHeaders(413, "Payload Too Large", {});
  op->MarkResponseComplete();

  // Completion queue must wake the armed uploader and subsequent writes report
  // the closed write side immediately instead of blocking forever.
  int64_t ev = HttpWaitNextEventInternal(1000);
  EXPECT_EQ(ev >> 8, handle);
  EXPECT_EQ(static_cast<HttpEventKind>(ev & 0xFF),
            kHttpEventRequestSpaceAvailable);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(handle, chunk.data(), 64),
            kHttpWriteClosed);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(handle, chunk.data(), 0),
            kHttpWriteClosed);
  EXPECT_EQ(HttpGetErrorClassInternal(handle), kHttpErrorNone);

  HttpDestroyRequestInternal(handle);
}

TEST(HttpTransportCommonTest, MarkRequestWriteClosedWakesBlockedUploader) {
  while (HttpWaitNextEventInternal(0) != 0) {
  }
  int64_t handle = HttpCreateRequestInternal(
      "PUT", "http://127.0.0.1:80/early-429", "", "",
      static_cast<int64_t>(kMaxRequestBufferBytes * 3));
  ASSERT_GT(handle, 0);
  auto op = FindOperation(handle);
  ASSERT_NE(op, nullptr);

  std::vector<uint8_t> chunk(kMaxRequestBufferBytes + 2048, 0xDD);
  int32_t accepted = HttpTryWriteRequestBodyInternal(
      handle, chunk.data(), static_cast<int32_t>(chunk.size()));
  EXPECT_EQ(static_cast<size_t>(accepted), kMaxRequestBufferBytes);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(handle, chunk.data(), 32), 0);

  // The backend stops consuming the body while the response is still open.
  op->CommitResponseHeaders(429, "Too Many Requests", {});
  op->MarkRequestWriteClosed();

  int64_t ev = HttpWaitNextEventInternal(1000);
  EXPECT_EQ(ev >> 8, handle);
  EXPECT_EQ(static_cast<HttpEventKind>(ev & 0xFF),
            kHttpEventRequestSpaceAvailable);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(handle, chunk.data(), 32),
            kHttpWriteClosed);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(handle, chunk.data(), 0),
            kHttpWriteClosed);

  // Finishing the body is a no-op once the write side is closed.
  HttpFinishRequestBodyInternal(handle);
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    EXPECT_FALSE(op->req_eof);
  }
  EXPECT_EQ(HttpPollResponseHeadersInternal(handle), 429);
  EXPECT_EQ(HttpGetErrorClassInternal(handle), kHttpErrorNone);

  // A later failure takes precedence over the closed write side.
  op->MarkFailed("connection reset", kHttpErrorConnect);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(handle, chunk.data(), 32), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(handle), kHttpErrorConnect);

  HttpDestroyRequestInternal(handle);
}

TEST(HttpTransportCommonTest, WriteAfterCancelReturnsError) {
  int64_t handle =
      HttpCreateRequestInternal("POST", "http://127.0.0.1:80/canceled-upload",
                                "", "", kChunkedRequestContent);
  ASSERT_GT(handle, 0);
  auto op = FindOperation(handle);
  ASSERT_NE(op, nullptr);

  uint8_t bytes[48] = {};
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(handle, bytes, sizeof(bytes)),
            static_cast<int32_t>(sizeof(bytes)));

  // Cancellation takes precedence over a completed response.
  op->CommitResponseHeaders(200, "OK", {});
  op->MarkResponseComplete();
  HttpCancelRequestInternal(handle);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(handle, bytes, sizeof(bytes)), -1);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(handle, bytes, 0), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(handle), kHttpErrorCanceled);

  HttpDestroyRequestInternal(handle);
}

TEST(HttpTransportCommonTest, StartOperationSingleStartFlag) {
  int64_t handle = HttpCreateRequestInternal("GET", "http://127.0.0.1:80/once",
                                             "", "", kNoRequestContent);
  ASSERT_GT(handle, 0);
  auto op = FindOperation(handle);
  ASSERT_NE(op, nullptr);

  // A canceled operation is marked started but is not handed to the backend,
  // however often it is started. That a second start of a live operation
  // sends nothing is tested against a server
  // (`HttpTransportCurlTest.SecondStartSendsNothing`).
  HttpCancelRequestInternal(handle);
  EXPECT_FALSE(op->started.load());
  StartOperation(handle);
  EXPECT_TRUE(op->started.load());
  StartOperation(handle);
  EXPECT_TRUE(op->started.load());

  HttpDestroyRequestInternal(handle);
}

TEST(HttpTransportCommonTest, SetRequestBodyFileValidationAndUploadBytesSent) {
  EXPECT_EQ(HttpGetUploadBytesSentInternal(9999999), -1);

  std::string temp_path =
      testing::TempDir() + "firebase_http_common_file_body_test.bin";
  {
    std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
    std::string data(1024, 'Z');
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    ASSERT_TRUE(out.good());
  }
  struct Cleanup {
    std::string path;
    ~Cleanup() { std::remove(path.c_str()); }
  } cleanup{temp_path};

  // Invalid handles, arguments, GET/HEAD, directory, mismatched length, and
  // out-of-range slices return 0 without failing the handle.
  int64_t h_get =
      HttpCreateRequestInternal("GET", "http://127.0.0.1:80/get", "", "", 1024);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(h_get, temp_path.c_str(), 0, 1024),
            0);
  HttpDestroyRequestInternal(h_get);

  int64_t h_head = HttpCreateRequestInternal("HEAD", "http://127.0.0.1:80/head",
                                             "", "", 1024);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(h_head, temp_path.c_str(), 0, 1024),
            0);
  HttpDestroyRequestInternal(h_head);

  int64_t h_post = HttpCreateRequestInternal("POST", "http://127.0.0.1:80/post",
                                             "", "", 512);
  ASSERT_GT(h_post, 0);
  EXPECT_EQ(HttpGetUploadBytesSentInternal(h_post), 0);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(h_post, nullptr, 0, 512), 0);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(h_post, "", 0, 512), 0);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(h_post, testing::TempDir().c_str(),
                                           0, 512),
            0);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(h_post, temp_path.c_str(), -1, 512),
            0);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(h_post, temp_path.c_str(), 0, 0), 0);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(h_post, temp_path.c_str(), 0, 1024),
            0);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(h_post, temp_path.c_str(), 600, 512),
            0);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(
                h_post, (temp_path + ".missing").c_str(), 0, 512),
            0);
  // Handle stays healthy after rejected file-body calls and accepts valid
  // range.
  EXPECT_EQ(HttpGetErrorClassInternal(h_post), kHttpErrorNone);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(h_post, temp_path.c_str(), 256, 512),
            1);

  auto op = FindOperation(h_post);
  ASSERT_NE(op, nullptr);
  EXPECT_EQ(op->request_body_file_path, temp_path);
  EXPECT_EQ(op->request_body_file_offset, 256);
  EXPECT_EQ(op->request_body_file_length, 512);

  // Monotonic upload progress tracking never moves backward.
  op->RecordUploadBytesSent(128);
  EXPECT_EQ(HttpGetUploadBytesSentInternal(h_post), 128);
  op->RecordUploadBytesSent(64);
  EXPECT_EQ(HttpGetUploadBytesSentInternal(h_post), 128);
  op->RecordUploadBytesSent(512);
  EXPECT_EQ(HttpGetUploadBytesSentInternal(h_post), 512);

  // Rejects re-binding once started or canceled.
  op->started.store(true, std::memory_order_release);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(h_post, temp_path.c_str(), 0, 512),
            0);
  HttpCancelRequestInternal(h_post);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(h_post, temp_path.c_str(), 0, 512),
            0);
  HttpDestroyRequestInternal(h_post);

  // Rejects binding after pipe bytes have already been queued.
  int64_t h_piped = HttpCreateRequestInternal(
      "POST", "http://127.0.0.1:80/piped", "", "", 512);
  ASSERT_GT(h_piped, 0);
  uint8_t byte = 0x5A;
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(h_piped, &byte, 1), 1);
  EXPECT_EQ(HttpSetRequestBodyFileInternal(h_piped, temp_path.c_str(), 0, 512),
            0);
  HttpDestroyRequestInternal(h_piped);
}

TEST(HttpTransportCommonTest,
     ReadResponseBodyWaitCoalescesAndWakesOnEofCancel) {
  auto wait_for_waiter_count =
      [](const std::shared_ptr<HttpOperation>& target_op,
         size_t expected_count) {
        for (int i = 0; i < 500; ++i) {
          {
            std::lock_guard<std::mutex> lock(target_op->mutex);
            if (target_op->resp_wait_targets.size() == expected_count) {
              return true;
            }
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
      };

  // 1. Validation, unknown handle, and zero-timeout non-blocking behavior.
  uint8_t probe[16] = {};
  EXPECT_EQ(HttpReadResponseBodyWaitInternal(999999999, probe, 16, 10),
            kHttpReadErrorOrCanceled);

  int64_t h = HttpCreateRequestInternal("GET", "http://127.0.0.1:80/coalesce",
                                        "", "", kNoRequestContent);
  ASSERT_GT(h, 0);
  auto op = FindOperation(h);
  ASSERT_NE(op, nullptr);

  EXPECT_EQ(HttpReadResponseBodyWaitInternal(h, nullptr, 16, 10),
            kHttpReadErrorOrCanceled);
  EXPECT_EQ(HttpReadResponseBodyWaitInternal(h, probe, 0, 10),
            kHttpReadErrorOrCanceled);
  EXPECT_EQ(HttpReadResponseBodyWaitInternal(h, probe, 16, -1),
            kHttpReadErrorOrCanceled);

  // timeout_ms == 0 returns WouldBlock immediately without arming
  // resp_read_armed.
  EXPECT_EQ(HttpReadResponseBodyWaitInternal(h, probe, 16, 0),
            kHttpReadWouldBlock);
  // Non-zero timeout on empty buffer also returns WouldBlock without arming.
  EXPECT_EQ(HttpReadResponseBodyWaitInternal(h, probe, 16, 5),
            kHttpReadWouldBlock);
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    EXPECT_FALSE(op->resp_read_armed);
  }

  // timeout_ms == 0 drains immediately when data is already buffered.
  const uint8_t quick[4] = {'a', 'b', 'c', 'd'};
  op->PushResponseBytes(quick, sizeof(quick));
  EXPECT_EQ(HttpReadResponseBodyWaitInternal(h, probe, sizeof(probe), 0), 4);
  EXPECT_EQ(std::memcmp(probe, quick, 4), 0);

  // 2. Coalesces four 16 KiB chunks after reader is deterministically waiting.
  std::thread producer([op, &wait_for_waiter_count]() {
    ASSERT_TRUE(wait_for_waiter_count(op, 1));
    std::vector<uint8_t> part(16 * 1024);
    for (int i = 0; i < 4; ++i) {
      std::fill(part.begin(), part.end(), static_cast<uint8_t>(0x10 + i));
      op->PushResponseBytes(part.data(), part.size());
    }
  });
  std::vector<uint8_t> out(64 * 1024);
  int32_t n = HttpReadResponseBodyWaitInternal(
      h, out.data(), static_cast<int32_t>(out.size()), 5000);
  producer.join();
  EXPECT_EQ(n, 64 * 1024);
  EXPECT_EQ(out[0], 0x10);
  EXPECT_EQ(out[16 * 1024], 0x11);
  EXPECT_EQ(out[48 * 1024], 0x13);

  // 3. Partial buffer (< target) returns available bytes cleanly after timeout.
  const uint8_t partial[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  op->PushResponseBytes(partial, sizeof(partial));
  int32_t partial_n = HttpReadResponseBodyWaitInternal(
      h, out.data(), static_cast<int32_t>(out.size()), 15);
  EXPECT_EQ(partial_n, 10);
  EXPECT_EQ(std::memcmp(out.data(), partial, sizeof(partial)), 0);

  // 4. Target clamping above kLowWaterResponseBytes + low-water resume hook.
  std::atomic<int> resume_calls{0};
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    op->on_response_space_available = [&resume_calls]() {
      resume_calls.fetch_add(1, std::memory_order_relaxed);
    };
  }
  const size_t huge_want = kLowWaterResponseBytes * 2;
  std::vector<uint8_t> huge_out(huge_want);
  std::thread clamp_producer([op, &wait_for_waiter_count]() {
    ASSERT_TRUE(wait_for_waiter_count(op, 1));
    std::vector<uint8_t> chunk(kLowWaterResponseBytes, 0xAB);
    op->PushResponseBytes(chunk.data(), chunk.size());
  });
  auto t_clamp = std::chrono::steady_clock::now();
  int32_t clamp_n = HttpReadResponseBodyWaitInternal(
      h, huge_out.data(), static_cast<int32_t>(huge_out.size()), 5000);
  auto clamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t_clamp)
                      .count();
  clamp_producer.join();
  EXPECT_EQ(static_cast<size_t>(clamp_n), kLowWaterResponseBytes);
  EXPECT_LT(clamp_ms, 1000);
  EXPECT_EQ(resume_calls.load(), 1);

  // 5. Partial tail + MarkResponseComplete wakes immediately instead of
  // waiting.
  std::thread eof_producer([op, &wait_for_waiter_count]() {
    ASSERT_TRUE(wait_for_waiter_count(op, 1));
    const uint8_t tail[5] = {'t', 'a', 'i', 'l', '!'};
    op->PushResponseBytes(tail, sizeof(tail));
    op->MarkResponseComplete();
  });
  auto t0 = std::chrono::steady_clock::now();
  int32_t tail_n = HttpReadResponseBodyWaitInternal(
      h, out.data(), static_cast<int32_t>(out.size()), 5000);
  auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
  eof_producer.join();
  EXPECT_EQ(tail_n, 5);
  EXPECT_LT(elapsed_ms, 1000);
  EXPECT_EQ(HttpReadResponseBodyWaitInternal(
                h, out.data(), static_cast<int32_t>(out.size()), 5000),
            0);
  HttpDestroyRequestInternal(h);

  // 6. MarkFailed wakes a waiting reader immediately (empty and buffered
  // cases).
  int64_t h_fail = HttpCreateRequestInternal(
      "GET", "http://127.0.0.1:80/wait-fail", "", "", kNoRequestContent);
  ASSERT_GT(h_fail, 0);
  auto op_fail = FindOperation(h_fail);
  ASSERT_NE(op_fail, nullptr);
  std::thread failer([op_fail, &wait_for_waiter_count]() {
    ASSERT_TRUE(wait_for_waiter_count(op_fail, 1));
    op_fail->MarkFailed("boom", kHttpErrorConnect);
  });
  auto tf0 = std::chrono::steady_clock::now();
  EXPECT_EQ(HttpReadResponseBodyWaitInternal(
                h_fail, out.data(), static_cast<int32_t>(out.size()), 5000),
            kHttpReadErrorOrCanceled);
  EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - tf0)
                .count(),
            1000);
  failer.join();
  HttpDestroyRequestInternal(h_fail);

  // Buffered bytes pushed before MarkFailed are drained before returning error.
  int64_t h_fail_buf = HttpCreateRequestInternal(
      "GET", "http://127.0.0.1:80/wait-fail-buf", "", "", kNoRequestContent);
  ASSERT_GT(h_fail_buf, 0);
  auto op_fail_buf = FindOperation(h_fail_buf);
  ASSERT_NE(op_fail_buf, nullptr);
  std::thread failer_buf([op_fail_buf, &wait_for_waiter_count]() {
    ASSERT_TRUE(wait_for_waiter_count(op_fail_buf, 1));
    const uint8_t pre[3] = {'x', 'y', 'z'};
    op_fail_buf->PushResponseBytes(pre, sizeof(pre));
    op_fail_buf->MarkFailed("mid-stream failure", kHttpErrorConnect);
  });
  EXPECT_EQ(HttpReadResponseBodyWaitInternal(
                h_fail_buf, out.data(), static_cast<int32_t>(out.size()), 5000),
            3);
  failer_buf.join();
  EXPECT_EQ(HttpReadResponseBodyWaitInternal(
                h_fail_buf, out.data(), static_cast<int32_t>(out.size()), 5000),
            kHttpReadErrorOrCanceled);
  HttpDestroyRequestInternal(h_fail_buf);

  // 7. Cancellation wakes a waiting reader immediately.
  int64_t h_cancel = HttpCreateRequestInternal(
      "GET", "http://127.0.0.1:80/wait-cancel", "", "", kNoRequestContent);
  ASSERT_GT(h_cancel, 0);
  auto op_cancel = FindOperation(h_cancel);
  ASSERT_NE(op_cancel, nullptr);
  std::thread canceler([h_cancel, op_cancel, &wait_for_waiter_count]() {
    ASSERT_TRUE(wait_for_waiter_count(op_cancel, 1));
    HttpCancelRequestInternal(h_cancel);
  });
  auto tc0 = std::chrono::steady_clock::now();
  int32_t rc = HttpReadResponseBodyWaitInternal(
      h_cancel, out.data(), static_cast<int32_t>(out.size()), 5000);
  auto cancel_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - tc0)
                       .count();
  canceler.join();
  EXPECT_EQ(rc, kHttpReadErrorOrCanceled);
  EXPECT_LT(cancel_ms, 1000);
  HttpDestroyRequestInternal(h_cancel);

  // 8. Non-LIFO concurrent waiters: exiting waiter A (larger target, shorter
  // timeout) must not clobber waiter B's smaller target.
  int64_t h_non_lifo = HttpCreateRequestInternal(
      "GET", "http://127.0.0.1:80/wait-non-lifo", "", "", kNoRequestContent);
  ASSERT_GT(h_non_lifo, 0);
  auto op_non_lifo = FindOperation(h_non_lifo);
  ASSERT_NE(op_non_lifo, nullptr);

  int32_t res_a = 0;
  std::thread waiter_a([h_non_lifo, &res_a]() {
    std::vector<uint8_t> buf(64 * 1024);
    res_a = HttpReadResponseBodyWaitInternal(
        h_non_lifo, buf.data(), static_cast<int32_t>(buf.size()), 150);
  });
  // Nothing is asserted before both threads are joined.
  const bool a_waiting = wait_for_waiter_count(op_non_lifo, 1);

  int32_t res_b = 0;
  int64_t waiter_b_ms = 0;
  std::thread waiter_b([h_non_lifo, &res_b, &waiter_b_ms]() {
    std::vector<uint8_t> buf(16 * 1024);
    auto tb0 = std::chrono::steady_clock::now();
    res_b = HttpReadResponseBodyWaitInternal(
        h_non_lifo, buf.data(), static_cast<int32_t>(buf.size()), 5000);
    waiter_b_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - tb0)
                      .count();
  });
  const bool b_waiting = wait_for_waiter_count(op_non_lifo, 2);

  // Wait for waiter_a to time out and exit while waiter_b stays parked.
  waiter_a.join();
  size_t targets_after_a = 0;
  size_t min_target_after_a = 0;
  {
    std::lock_guard<std::mutex> lock(op_non_lifo->mutex);
    targets_after_a = op_non_lifo->resp_wait_targets.size();
    min_target_after_a = op_non_lifo->resp_wait_min_target;
  }

  // Pushing exactly 16 KiB must wake waiter_b immediately (not wait for 5s).
  std::vector<uint8_t> payload_b(16 * 1024, 0x7E);
  op_non_lifo->PushResponseBytes(payload_b.data(), payload_b.size());
  waiter_b.join();
  ASSERT_TRUE(a_waiting);
  ASSERT_TRUE(b_waiting);
  EXPECT_EQ(res_a, kHttpReadWouldBlock);
  EXPECT_EQ(targets_after_a, 1u);
  EXPECT_EQ(min_target_after_a, 16u * 1024u);
  EXPECT_EQ(res_b, 16 * 1024);
  EXPECT_LT(waiter_b_ms, 1000);
  HttpDestroyRequestInternal(h_non_lifo);
}

// Pops up to `max_bytes` request body bytes and returns them as text.
std::string PopRequestText(HttpOperation* op, size_t max_bytes, bool* eof) {
  std::string out(max_bytes, '\0');
  size_t n = op->PopRequestBytes(reinterpret_cast<uint8_t*>(out.data()),
                                 max_bytes, eof);
  out.resize(n);
  return out;
}

int32_t WriteRequestText(int64_t handle, std::string text) {
  return HttpTryWriteRequestBodyInternal(handle, text.data(),
                                         static_cast<int32_t>(text.size()));
}

TEST(HttpTransportCommonTest, TryRewindRequestBodyStartsAgainAtByteZero) {
  int64_t handle = HttpCreateRequestInternal(
      "POST", "http://127.0.0.1:80/rewind", "", "", kChunkedRequestContent);
  auto op = FindOperation(handle);
  ASSERT_NE(op, nullptr);

  // Nothing popped yet: there is nothing to rewind, which is fine.
  EXPECT_TRUE(op->TryRewindRequestBody());

  ASSERT_EQ(WriteRequestText(handle, "abcdefgh"), 8);
  ASSERT_EQ(WriteRequestText(handle, "ijkl"), 4);
  bool eof = true;
  // One chunk popped partly, then one popped whole and the next one partly.
  EXPECT_EQ(PopRequestText(op.get(), 5, &eof), "abcde");
  EXPECT_EQ(PopRequestText(op.get(), 5, &eof), "fghij");
  EXPECT_FALSE(eof);

  ASSERT_TRUE(op->TryRewindRequestBody());
  EXPECT_EQ(PopRequestText(op.get(), 32, &eof), "abcdefghijkl");
  EXPECT_FALSE(eof);

  // Bytes written after a rewind follow the replayed ones, and the end of
  // the body is reported again.
  ASSERT_TRUE(op->TryRewindRequestBody());
  ASSERT_EQ(WriteRequestText(handle, "mn"), 2);
  HttpFinishRequestBodyInternal(handle);
  EXPECT_EQ(PopRequestText(op.get(), 3, &eof), "abc");
  EXPECT_FALSE(eof);
  EXPECT_EQ(PopRequestText(op.get(), 32, &eof), "defghijklmn");
  EXPECT_TRUE(eof);
  ASSERT_TRUE(op->TryRewindRequestBody());
  EXPECT_EQ(PopRequestText(op.get(), 32, &eof), "abcdefghijklmn");
  EXPECT_TRUE(eof);

  // Once response headers are committed the request cannot be sent again.
  op->CommitResponseHeaders(200, "OK", {});
  EXPECT_FALSE(op->TryRewindRequestBody());
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    EXPECT_TRUE(op->req_replay_chunks.empty());
  }
  HttpDestroyRequestInternal(handle);

  // Neither can the request of a failed or canceled operation.
  int64_t failed =
      HttpCreateRequestInternal("POST", "http://127.0.0.1:80/rewind-failed", "",
                                "", kChunkedRequestContent);
  auto failed_op = FindOperation(failed);
  ASSERT_NE(failed_op, nullptr);
  ASSERT_EQ(WriteRequestText(failed, "payload"), 7);
  EXPECT_EQ(PopRequestText(failed_op.get(), 4, &eof), "payl");
  failed_op->MarkFailed("connection reset", kHttpErrorConnect);
  EXPECT_FALSE(failed_op->TryRewindRequestBody());
  HttpDestroyRequestInternal(failed);

  int64_t canceled =
      HttpCreateRequestInternal("POST", "http://127.0.0.1:80/rewind-canceled",
                                "", "", kChunkedRequestContent);
  auto canceled_op = FindOperation(canceled);
  ASSERT_NE(canceled_op, nullptr);
  ASSERT_EQ(WriteRequestText(canceled, "payload"), 7);
  EXPECT_EQ(PopRequestText(canceled_op.get(), 4, &eof), "payl");
  HttpCancelRequestInternal(canceled);
  EXPECT_FALSE(canceled_op->TryRewindRequestBody());
  HttpDestroyRequestInternal(canceled);
}

TEST(HttpTransportCommonTest, TryRewindRequestBodyFailsPastTheReplayLimit) {
  int64_t handle =
      HttpCreateRequestInternal("POST", "http://127.0.0.1:80/rewind-limit", "",
                                "", kChunkedRequestContent);
  auto op = FindOperation(handle);
  ASSERT_NE(op, nullptr);

  // Exactly the limit is still kept.
  std::vector<uint8_t> block(kMaxRequestReplayBytes);
  for (size_t i = 0; i < block.size(); ++i) {
    block[i] = static_cast<uint8_t>(i * 7 + 3);
  }
  ASSERT_EQ(static_cast<size_t>(HttpTryWriteRequestBodyInternal(
                handle, block.data(), static_cast<int32_t>(block.size()))),
            block.size());
  std::vector<uint8_t> popped(block.size());
  bool eof = true;
  ASSERT_EQ(op->PopRequestBytes(popped.data(), popped.size(), &eof),
            block.size());
  ASSERT_TRUE(op->TryRewindRequestBody());
  std::fill(popped.begin(), popped.end(), 0);
  ASSERT_EQ(op->PopRequestBytes(popped.data(), popped.size(), &eof),
            block.size());
  EXPECT_TRUE(popped == block);

  // One byte more and the kept bytes are freed.
  ASSERT_EQ(WriteRequestText(handle, "x"), 1);
  EXPECT_EQ(PopRequestText(op.get(), 8, &eof), "x");
  EXPECT_FALSE(op->TryRewindRequestBody());
  {
    std::lock_guard<std::mutex> lock(op->mutex);
    EXPECT_TRUE(op->req_replay_chunks.empty());
    EXPECT_EQ(op->req_buffered_bytes, 0u);
  }

  // The refused rewind left the pipe where it was.
  ASSERT_EQ(WriteRequestText(handle, "yz"), 2);
  EXPECT_EQ(PopRequestText(op.get(), 8, &eof), "yz");
  HttpDestroyRequestInternal(handle);
}

TEST(HttpTransportCommonTest, ToValidUtf8KeepsUtf8AndTranscodesLatin1) {
  // Valid UTF-8 of every sequence length is returned as it is.
  EXPECT_EQ(ToValidUtf8(""), "");
  EXPECT_EQ(ToValidUtf8("plain ascii"), "plain ascii");
  EXPECT_EQ(ToValidUtf8("caf\xC3\xA9"), "caf\xC3\xA9");
  EXPECT_EQ(ToValidUtf8("\xE2\x82\xAC 5"), "\xE2\x82\xAC 5");
  EXPECT_EQ(ToValidUtf8("\xF0\x9F\x98\x80"), "\xF0\x9F\x98\x80");
  EXPECT_EQ(ToValidUtf8("\xF4\x8F\xBF\xBF"), "\xF4\x8F\xBF\xBF");

  // Anything else is read as Latin-1, byte by byte.
  EXPECT_EQ(ToValidUtf8("caf\xE9"), "caf\xC3\xA9");
  // A sequence cut short.
  EXPECT_EQ(ToValidUtf8("\xC3"), "\xC3\x83");
  // An overlong form.
  EXPECT_EQ(ToValidUtf8("\xC0\xAF"), "\xC3\x80\xC2\xAF");
  // A surrogate.
  EXPECT_EQ(ToValidUtf8("\xED\xA0\x80"), "\xC3\xAD\xC2\xA0\xC2\x80");
  // Above U+10FFFF.
  EXPECT_EQ(ToValidUtf8("\xF4\x90\x80\x80"),
            "\xC3\xB4\xC2\x90\xC2\x80\xC2\x80");
  // A lone continuation byte.
  EXPECT_EQ(ToValidUtf8("\x80"), "\xC2\x80");
  // One bad byte makes the whole string Latin-1, valid sequences included.
  EXPECT_EQ(ToValidUtf8("ok\xC3\xA9\xFF"), "ok\xC3\x83\xC2\xA9\xC3\xBF");
}

TEST(HttpTransportCommonTest, BridgeReturnsPeerTextAsValidUtf8) {
  int64_t handle = HttpCreateRequestInternal(
      "GET", "http://127.0.0.1:80/latin1", "", "", kNoRequestContent);
  auto op = FindOperation(handle);
  ASSERT_NE(op, nullptr);
  op->CommitResponseHeaders(
      200, "Caf\xE9", {{"X-Latin1", "na\xEFve"}, {"X-Utf8", "na\xC3\xAFve"}});
  EXPECT_EQ(HttpGetResponseHeadersInternal(handle),
            "Caf\xC3\xA9\nX-Latin1\tna\xC3\xAFve\nX-Utf8\tna\xC3\xAFve\n");
  op->MarkFailed("reset by \xFF", kHttpErrorConnect);
  EXPECT_EQ(HttpGetErrorInternal(handle), "reset by \xC3\xBF");
  HttpDestroyRequestInternal(handle);
}

}  // namespace
}  // namespace http
}  // namespace firebase
