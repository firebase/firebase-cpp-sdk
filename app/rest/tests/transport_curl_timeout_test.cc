// Copyright 2026 Google LLC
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

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// clang-format off
#include "app/src/include/firebase/internal/platform.h"
#if FIREBASE_PLATFORM_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
// clang-format on

#include "app/rest/request.h"
#include "app/rest/response.h"
#include "app/rest/transport_curl.h"
#include "app/rest/util.h"
#include "curl/curl.h"
#include "gtest/gtest.h"

namespace firebase {
namespace rest {
namespace {

#if FIREBASE_PLATFORM_WINDOWS
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
void CloseSocket(SocketHandle s) { closesocket(s); }
int SelectSocket(SocketHandle /*max_fd*/, fd_set* rfds, timeval* tv) {
  return select(0, rfds, nullptr, nullptr, tv);
}
#else
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
void CloseSocket(SocketHandle s) { close(s); }
int SelectSocket(SocketHandle max_fd, fd_set* rfds, timeval* tv) {
  return select(max_fd + 1, rfds, nullptr, nullptr, tv);
}
#endif

int64_t ElapsedMs(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now() - start)
      .count();
}

void SendAll(SocketHandle sock, const std::string& data) {
  const char* ptr = data.data();
  size_t remaining = data.size();
  int flags = 0;
#ifdef MSG_NOSIGNAL
  flags = MSG_NOSIGNAL;
#endif
  while (remaining > 0) {
    auto sent = send(sock, ptr, static_cast<int>(remaining), flags);
    if (sent <= 0) {
      return;
    }
    ptr += sent;
    remaining -= static_cast<size_t>(sent);
  }
}

// Reads incoming HTTP request bytes until header termination or timeout.
void DrainRequestHeaders(SocketHandle sock, const std::atomic<bool>& stop) {
  std::string buf;
  char chunk[512];
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!stop.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(sock, &rfds);
    timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 20000;  // 20 ms
    int ready = SelectSocket(sock, &rfds, &tv);
    if (ready > 0) {
      auto n = recv(sock, chunk, static_cast<int>(sizeof(chunk)), 0);
      if (n <= 0) {
        return;
      }
      buf.append(chunk, static_cast<size_t>(n));
      if (buf.find("\r\n\r\n") != std::string::npos) {
        return;
      }
    } else if (ready < 0) {
      return;
    }
  }
}

class LoopbackTestServer {
 public:
  enum class Mode {
    // Accepts TCP connections and sends zero bytes, holding sockets open.
    kSilent,
    // Sends HTTP 200 headers with Content-Length: 1024 + 8 bytes, then stalls.
    kPartialBodyThenStall,
    // Sends HTTP 200 headers with Content-Length: 1024 + 8 bytes, then closes.
    kPartialBodyThenClose,
    // Delays `delay_ms_` then returns HTTP 200 OK with body "ok".
    kDelayThenHttp200,
  };

  explicit LoopbackTestServer(Mode mode, int delay_ms = 0)
      : mode_(mode), delay_ms_(delay_ms) {
#if FIREBASE_PLATFORM_WINDOWS
    WSADATA wsa_data;
    WSAStartup(MAKEWORD(2, 2), &wsa_data);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
  }

  ~LoopbackTestServer() {
    Stop();
#if FIREBASE_PLATFORM_WINDOWS
    WSACleanup();
#endif
  }

  bool Start() {
    listen_sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_sock_ == kInvalidSocket) {
      return false;
    }
    int opt = 1;
    setsockopt(listen_sock_, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(listen_sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) !=
        0) {
      CloseSocket(listen_sock_);
      listen_sock_ = kInvalidSocket;
      return false;
    }
#if FIREBASE_PLATFORM_WINDOWS
    int addr_len = sizeof(addr);
#else
    socklen_t addr_len = sizeof(addr);
#endif
    if (getsockname(listen_sock_, reinterpret_cast<sockaddr*>(&addr),
                    &addr_len) != 0) {
      CloseSocket(listen_sock_);
      listen_sock_ = kInvalidSocket;
      return false;
    }
    port_ = ntohs(addr.sin_port);
    if (listen(listen_sock_, 16) != 0) {
      CloseSocket(listen_sock_);
      listen_sock_ = kInvalidSocket;
      return false;
    }

    stop_.store(false, std::memory_order_release);
    thread_ = std::thread(&LoopbackTestServer::ServeLoop, this);
    return true;
  }

  void Stop() {
    stop_.store(true, std::memory_order_release);
    if (thread_.joinable()) {
      thread_.join();
    }
    for (SocketHandle client : held_clients_) {
      CloseSocket(client);
    }
    held_clients_.clear();
    if (listen_sock_ != kInvalidSocket) {
      CloseSocket(listen_sock_);
      listen_sock_ = kInvalidSocket;
    }
  }

  std::string url() const {
    return "http://127.0.0.1:" + std::to_string(port_) + "/test";
  }

  int accepted_count() const {
    return accepted_count_.load(std::memory_order_acquire);
  }

  bool WaitForAccepted(int expected_count, int timeout_ms) {
    std::unique_lock<std::mutex> lock(accepted_mutex_);
    return accepted_cv_.wait_for(
        lock, std::chrono::milliseconds(timeout_ms),
        [this, expected_count]() { return accepted_count_ >= expected_count; });
  }

 private:
  void ServeLoop() {
    while (!stop_.load(std::memory_order_acquire)) {
      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(listen_sock_, &rfds);
      timeval tv;
      tv.tv_sec = 0;
      tv.tv_usec = 20000;  // 20 ms
      int ready = SelectSocket(listen_sock_, &rfds, &tv);
      if (ready <= 0) {
        continue;
      }
      SocketHandle client = accept(listen_sock_, nullptr, nullptr);
      if (client == kInvalidSocket) {
        continue;
      }
      {
        std::lock_guard<std::mutex> lock(accepted_mutex_);
        accepted_count_.fetch_add(1, std::memory_order_acq_rel);
      }
      accepted_cv_.notify_all();

      switch (mode_) {
        case Mode::kSilent:
          held_clients_.push_back(client);
          break;
        case Mode::kPartialBodyThenStall: {
          DrainRequestHeaders(client, stop_);
          SendAll(client,
                  "HTTP/1.1 200 OK\r\nContent-Length: 1024\r\n\r\n12345678");
          held_clients_.push_back(client);
          break;
        }
        case Mode::kPartialBodyThenClose: {
          DrainRequestHeaders(client, stop_);
          SendAll(client,
                  "HTTP/1.1 200 OK\r\nContent-Length: 1024\r\n\r\n12345678");
          CloseSocket(client);
          break;
        }
        case Mode::kDelayThenHttp200: {
          DrainRequestHeaders(client, stop_);
          auto end = std::chrono::steady_clock::now() +
                     std::chrono::milliseconds(delay_ms_);
          while (!stop_.load(std::memory_order_acquire) &&
                 std::chrono::steady_clock::now() < end) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
          }
          if (!stop_.load(std::memory_order_acquire)) {
            SendAll(client, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
          }
          CloseSocket(client);
          break;
        }
      }
    }
  }

  Mode mode_;
  int delay_ms_;
  uint16_t port_ = 0;
  SocketHandle listen_sock_ = kInvalidSocket;
  std::atomic<bool> stop_{false};
  std::atomic<int> accepted_count_{0};
  std::mutex accepted_mutex_;
  std::condition_variable accepted_cv_;
  std::vector<SocketHandle> held_clients_;
  std::thread thread_;
};

uint16_t PickClosedLoopbackPort() {
#if FIREBASE_PLATFORM_WINDOWS
  WSADATA wsa_data;
  WSAStartup(MAKEWORD(2, 2), &wsa_data);
#endif
  SocketHandle sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  EXPECT_NE(sock, kInvalidSocket);
  sockaddr_in addr;
  std::memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  EXPECT_EQ(bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
#if FIREBASE_PLATFORM_WINDOWS
  int addr_len = sizeof(addr);
#else
  socklen_t addr_len = sizeof(addr);
#endif
  EXPECT_EQ(getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &addr_len),
            0);
  const uint16_t port = ntohs(addr.sin_port);
  CloseSocket(sock);
#if FIREBASE_PLATFORM_WINDOWS
  WSACleanup();
#endif
  return port;
}

class TransportCurlTimeoutTest : public ::testing::Test {
 protected:
  void SetUp() override { InitTransportCurl(); }
  void TearDown() override { CleanupTransportCurl(); }
};

TEST_F(TransportCurlTimeoutTest, TotalTimeoutAbortsSilentServer) {
  LoopbackTestServer server(LoopbackTestServer::Mode::kSilent);
  ASSERT_TRUE(server.Start());

  Request request;
  request.set_url(server.url().c_str());
  request.options().timeout_ms = 300;
  request.options().connect_timeout_ms = 5000;

  Response response;
  TransportCurl transport;
  const auto start = std::chrono::steady_clock::now();
  transport.Perform(request, &response);
  const int64_t elapsed_ms = ElapsedMs(start);

  EXPECT_LT(elapsed_ms, 1500);
  EXPECT_EQ(response.status(), util::HttpRequestTimeout);
  EXPECT_EQ(response.sdk_error_code(), CURLE_OPERATION_TIMEDOUT);
  EXPECT_FALSE(response.body_completed());
  EXPECT_FALSE(request.completed());
}

TEST_F(TransportCurlTimeoutTest, LowSpeedTimeoutAbortsStalledResponse) {
  LoopbackTestServer server(LoopbackTestServer::Mode::kPartialBodyThenStall);
  ASSERT_TRUE(server.Start());

  Request request;
  request.set_url(server.url().c_str());
  request.options().timeout_ms = 30000;
  request.options().connect_timeout_ms = 5000;
  request.options().low_speed_limit_bytes_per_sec = 10;
  request.options().low_speed_time_seconds = 1;

  Response response;
  TransportCurl transport;
  const auto start = std::chrono::steady_clock::now();
  transport.Perform(request, &response);
  const int64_t elapsed_ms = ElapsedMs(start);

  EXPECT_LT(elapsed_ms, 3500);
  EXPECT_EQ(response.status(), util::HttpRequestTimeout);
  EXPECT_EQ(response.sdk_error_code(), CURLE_OPERATION_TIMEDOUT);
  EXPECT_FALSE(response.body_completed());
  EXPECT_FALSE(request.completed());
}

TEST_F(TransportCurlTimeoutTest, CancelWakesCurlThreadImmediately) {
  LoopbackTestServer server(LoopbackTestServer::Mode::kSilent);
  ASSERT_TRUE(server.Start());

  Request request;
  request.set_url(server.url().c_str());
  request.options().timeout_ms = 30000;
  request.options().connect_timeout_ms = 5000;

  Response response;
  TransportCurl transport;
  std::thread worker([&]() { transport.Perform(request, &response); });

  ASSERT_TRUE(server.WaitForAccepted(1, 3000));
  const auto cancel_start = std::chrono::steady_clock::now();
  transport.Cancel();
  worker.join();
  const int64_t cancel_elapsed_ms = ElapsedMs(cancel_start);

  EXPECT_LT(cancel_elapsed_ms, 500);
  EXPECT_EQ(response.status(), util::HttpNoContent);
  EXPECT_EQ(response.sdk_error_code(), 0);
  EXPECT_FALSE(response.body_completed());
  EXPECT_FALSE(request.completed());
}

TEST_F(TransportCurlTimeoutTest, CancelBeforePerformFailsWithoutNetworkIO) {
  LoopbackTestServer server(LoopbackTestServer::Mode::kSilent);
  ASSERT_TRUE(server.Start());

  Request request;
  request.set_url(server.url().c_str());
  request.options().timeout_ms = 30000;

  Response response;
  TransportCurl transport;
  transport.Cancel();

  const auto start = std::chrono::steady_clock::now();
  transport.Perform(request, &response);
  const int64_t elapsed_ms = ElapsedMs(start);

  EXPECT_LT(elapsed_ms, 500);
  EXPECT_EQ(response.status(), util::HttpNoContent);
  EXPECT_EQ(response.sdk_error_code(), 0);
  EXPECT_FALSE(response.body_completed());
  EXPECT_FALSE(request.completed());
  EXPECT_EQ(server.accepted_count(), 0);
}

TEST_F(TransportCurlTimeoutTest, CancelWhileQueuedMarksFailedWithoutNetworkIO) {
  LoopbackTestServer server(LoopbackTestServer::Mode::kSilent);
  ASSERT_TRUE(server.Start());

  class SignalingResponse : public Response {
   public:
    void MarkCompleted() override {
      Response::MarkCompleted();
      SignalDone();
    }
    void MarkFailed() override {
      Response::MarkFailed();
      SignalDone();
    }
    bool Wait() {
      std::unique_lock<std::mutex> lock(mutex_);
      return cv_.wait_for(lock, std::chrono::seconds(5),
                          [this]() { return done_; });
    }

   private:
    void SignalDone() {
      std::lock_guard<std::mutex> lock(mutex_);
      done_ = true;
      cv_.notify_all();
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    bool done_ = false;
  };

  // Exercise back-to-back async Perform() + Cancel() (hits queued path) as well
  // as cross-thread sync Perform() + Cancel() across jittered timings so both
  // queued and active cancellation paths are covered.
  for (int i = 0; i < 20; ++i) {
    Request request;
    request.set_url(server.url().c_str());
    request.options().timeout_ms = 30000;
    request.options().connect_timeout_ms = 5000;

    SignalingResponse response;
    {
      TransportCurl transport;
      if (i % 2 == 0) {
        transport.set_is_async(true);
        transport.Perform(request, &response);
        transport.Cancel();
      } else {
        std::thread worker([&]() { transport.Perform(request, &response); });
        if (i % 4 == 3) {
          std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        transport.Cancel();
        worker.join();
      }
    }
    ASSERT_TRUE(response.Wait());

    EXPECT_EQ(response.status(), util::HttpNoContent);
    EXPECT_EQ(response.sdk_error_code(), 0);
    EXPECT_FALSE(response.body_completed());
    EXPECT_FALSE(request.completed());
  }
}

TEST_F(TransportCurlTimeoutTest, MidBodyDropAfterHttp200RecordsSdkErrorCode) {
  LoopbackTestServer server(LoopbackTestServer::Mode::kPartialBodyThenClose);
  ASSERT_TRUE(server.Start());

  Request request;
  request.set_url(server.url().c_str());
  request.options().timeout_ms = 5000;
  request.options().connect_timeout_ms = 5000;

  Response response;
  TransportCurl transport;
  transport.Perform(request, &response);

  EXPECT_EQ(response.status(), util::HttpSuccess);
  EXPECT_NE(response.sdk_error_code(), 0);
  EXPECT_TRUE(response.sdk_error_code() == CURLE_PARTIAL_FILE ||
              response.sdk_error_code() == CURLE_RECV_ERROR);
}

TEST_F(TransportCurlTimeoutTest, StorageZeroTimeoutAllowsSlowTransfers) {
  LoopbackTestServer server(LoopbackTestServer::Mode::kDelayThenHttp200,
                            /*delay_ms=*/1200);
  ASSERT_TRUE(server.Start());

  Request request;
  request.set_url(server.url().c_str());
  request.options().timeout_ms = 0;
  request.options().low_speed_limit_bytes_per_sec = 0;
  request.options().low_speed_time_seconds = 0;
  request.options().connect_timeout_ms = 5000;

  Response response;
  TransportCurl transport;
  transport.Perform(request, &response);

  EXPECT_EQ(response.status(), util::HttpSuccess);
  EXPECT_EQ(response.sdk_error_code(), 0);
  EXPECT_TRUE(response.body_completed());
  EXPECT_STREQ(response.GetBody(), "ok");
}

TEST_F(TransportCurlTimeoutTest, TransportFailureRecordsSdkErrorCode) {
  const uint16_t closed_port = PickClosedLoopbackPort();

  Request request;
  const std::string url =
      "http://127.0.0.1:" + std::to_string(closed_port) + "/closed";
  request.set_url(url.c_str());
  request.options().connect_timeout_ms = 5000;
  request.options().timeout_ms = 5000;

  Response response;
  TransportCurl transport;
  transport.Perform(request, &response);

  EXPECT_EQ(response.status(), util::HttpInvalid);
  EXPECT_NE(response.sdk_error_code(), 0);
}

}  // namespace
}  // namespace rest
}  // namespace firebase
