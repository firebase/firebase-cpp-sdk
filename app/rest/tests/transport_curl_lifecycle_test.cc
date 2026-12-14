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

#include "app/rest/controller_interface.h"
#include "app/rest/request.h"
#include "app/rest/response.h"
#include "app/rest/transport_curl.h"
#include "app/rest/util.h"
#include "app/src/include/firebase/internal/platform.h"
#include "flatbuffers/stl_emulation.h"
#include "gtest/gtest.h"

#if FIREBASE_PLATFORM_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
using SocketFd = SOCKET;
constexpr SocketFd kInvalidSocket = INVALID_SOCKET;
inline void CloseSocket(SocketFd fd) {
  if (fd != kInvalidSocket) closesocket(fd);
}
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketFd = int;
constexpr SocketFd kInvalidSocket = -1;
inline void CloseSocket(SocketFd fd) {
  if (fd != kInvalidSocket) close(fd);
}
#endif

namespace firebase {
namespace rest {
namespace {

// Minimal hermetic loopback HTTP server that either stalls connections until
// released or responds immediately with HTTP 200 OK.
class LoopbackTestServer {
 public:
  LoopbackTestServer() = default;
  ~LoopbackTestServer() { Stop(); }

  bool Start(bool stall_until_release) {
    stall_.store(stall_until_release);
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ == kInvalidSocket) return false;

    int opt = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;  // Ephemeral port.
    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) !=
        0) {
      CloseSocket(listen_fd_);
      listen_fd_ = kInvalidSocket;
      return false;
    }
    socklen_t len = sizeof(addr);
    if (getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) !=
        0) {
      CloseSocket(listen_fd_);
      listen_fd_ = kInvalidSocket;
      return false;
    }
    port_ = ntohs(addr.sin_port);
    if (listen(listen_fd_, 64) != 0) {
      CloseSocket(listen_fd_);
      listen_fd_ = kInvalidSocket;
      return false;
    }

    running_.store(true);
    thread_ = std::thread([this] { ServeLoop(); });
    return true;
  }

  void ReleaseStalledClients() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      released_ = true;
    }
    cv_.notify_all();
  }

  void Stop() {
    if (!running_.exchange(false)) return;
    ReleaseStalledClients();
    if (listen_fd_ != kInvalidSocket) {
#if FIREBASE_PLATFORM_WINDOWS
      shutdown(listen_fd_, SD_BOTH);
#else
      shutdown(listen_fd_, SHUT_RDWR);
#endif
    }
    if (thread_.joinable()) {
      thread_.join();
    }
    if (listen_fd_ != kInvalidSocket) {
      CloseSocket(listen_fd_);
      listen_fd_ = kInvalidSocket;
    }
    std::lock_guard<std::mutex> lock(clients_mu_);
    for (SocketFd fd : stalled_fds_) {
      CloseSocket(fd);
    }
    stalled_fds_.clear();
  }

  std::string Url() const {
    return "http://127.0.0.1:" + std::to_string(port_) + "/test";
  }

 private:
  void ServeLoop() {
    static const char kOkResponse[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 2\r\n"
        "Connection: close\r\n"
        "\r\n"
        "ok";

    while (running_.load()) {
      fd_set read_fds;
      FD_ZERO(&read_fds);
      SocketFd fd = listen_fd_;
      if (fd == kInvalidSocket) break;
      FD_SET(fd, &read_fds);
      timeval tv{};
      tv.tv_sec = 0;
      tv.tv_usec = 20000;  // 20 ms
      int ready =
          select(static_cast<int>(fd) + 1, &read_fds, nullptr, nullptr, &tv);
      if (ready <= 0) continue;

      sockaddr_in client_addr{};
      socklen_t client_len = sizeof(client_addr);
      SocketFd client =
          accept(fd, reinterpret_cast<sockaddr*>(&client_addr), &client_len);
      if (client == kInvalidSocket) continue;

      // Drain HTTP request bytes (best effort).
      char buf[512];
      recv(client, buf, sizeof(buf), 0);

      if (stall_.load()) {
        std::lock_guard<std::mutex> lock(clients_mu_);
        stalled_fds_.push_back(client);
      } else {
        send(client, kOkResponse, static_cast<int>(std::strlen(kOkResponse)),
             0);
        CloseSocket(client);
      }
    }

    // If stalled clients are waiting for release, reply once released.
    if (stall_.load()) {
      std::unique_lock<std::mutex> lock(mu_);
      cv_.wait(lock, [this] { return released_ || !running_.load(); });
    }
  }

  SocketFd listen_fd_ = kInvalidSocket;
  uint16_t port_ = 0;
  std::atomic<bool> running_{false};
  std::atomic<bool> stall_{false};
  std::mutex mu_;
  std::condition_variable cv_;
  bool released_ = false;
  std::mutex clients_mu_;
  std::vector<SocketFd> stalled_fds_;
  std::thread thread_;
};

class LifecycleResponse : public Response {
 public:
  void MarkCompleted() override {
    Response::MarkCompleted();
    RecordTerminal(/*failed=*/false);
  }

  void MarkFailed() override {
    Response::MarkFailed();
    if (fail_delay_ms_ > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(fail_delay_ms_));
    }
    mark_failed_finished_.store(true, std::memory_order_release);
    RecordTerminal(/*failed=*/true);
  }

  bool WaitForTerminal(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, timeout, [this] { return terminal_count_ > 0; });
  }

  int terminal_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return terminal_count_;
  }

  int failed_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return failed_count_;
  }

  void set_fail_delay_ms(int ms) { fail_delay_ms_ = ms; }
  bool mark_failed_finished() const {
    return mark_failed_finished_.load(std::memory_order_acquire);
  }

 private:
  void RecordTerminal(bool failed) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      terminal_count_++;
      if (failed) failed_count_++;
    }
    cv_.notify_all();
  }

  mutable std::mutex mu_;
  std::condition_variable cv_;
  int terminal_count_ = 0;
  int failed_count_ = 0;
  int fail_delay_ms_ = 0;
  std::atomic<bool> mark_failed_finished_{false};
};

class TransportCurlLifecycleTest : public ::testing::Test {
 protected:
  void SetUp() override {
    util::Initialize();
    InitTransportCurl();
  }

  void TearDown() override {
    CleanupTransportCurl();
    util::Terminate();
  }
};

TEST_F(TransportCurlLifecycleTest, CancelRaceQueueFlushAndEarlyDestroy) {
  LoopbackTestServer server;
  ASSERT_TRUE(server.Start(/*stall_until_release=*/true));

  for (int i = 0; i < 40; ++i) {
    Request request;
    request.set_url(server.Url().c_str());
    request.set_method(util::kGet);
    request.options().timeout_ms = 30000;

    LifecycleResponse response;
    flatbuffers::unique_ptr<Controller> controller;

    auto start = std::chrono::steady_clock::now();
    {
      TransportCurl transport;
      transport.set_is_async(true);
      transport.Perform(&request, &response, &controller);
      ASSERT_NE(controller.get(), nullptr);

      // Vary delay slightly so we hit both queue-flushed cancels (before
      // CurlThread pops Perform) and in-flight cancels (while CurlThread is in
      // curl_multi_poll).
      if (i % 3 == 1) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      } else if (i % 3 == 2) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      EXPECT_TRUE(controller->Cancel());
      // ~TransportCurl() runs here and must drain quickly and safely before
      // controller, response, and request leave scope.
    }
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);

    EXPECT_TRUE(response.WaitForTerminal(std::chrono::milliseconds(500)));
    EXPECT_EQ(response.terminal_count(), 1);
    EXPECT_EQ(response.failed_count(), 1);
    EXPECT_LT(elapsed.count(), 500);
  }
}

TEST_F(TransportCurlLifecycleTest, DestructorWaitsForCompleteOperationFence) {
  LoopbackTestServer server;
  ASSERT_TRUE(server.Start(/*stall_until_release=*/true));

  Request request;
  request.set_url(server.Url().c_str());
  request.set_method(util::kGet);
  request.options().timeout_ms = 30000;

  LifecycleResponse response;
  response.set_fail_delay_ms(25);
  flatbuffers::unique_ptr<Controller> controller;

  {
    TransportCurl transport;
    transport.set_is_async(true);
    transport.Perform(&request, &response, &controller);
    ASSERT_NE(controller.get(), nullptr);
    EXPECT_TRUE(controller->Cancel());
  }

  // When ~TransportCurl() returns on a non-CurlThread, CompleteOperation()
  // (including MarkFailed()) must already have finished completely.
  EXPECT_TRUE(response.mark_failed_finished());
  EXPECT_EQ(response.terminal_count(), 1);
}

TEST_F(TransportCurlLifecycleTest, DestroyControllerEarlyWhileTransferActive) {
  LoopbackTestServer server;
  ASSERT_TRUE(server.Start(/*stall_until_release=*/false));

  for (int i = 0; i < 20; ++i) {
    Request request;
    request.set_url(server.Url().c_str());
    request.set_method(util::kGet);
    request.options().timeout_ms = 5000;

    LifecycleResponse response;
    {
      TransportCurl transport;
      transport.set_is_async(true);
      {
        flatbuffers::unique_ptr<Controller> controller;
        transport.Perform(&request, &response, &controller);
        // Immediately destroy controller before transfer completes or even
        // starts on CurlThread.
      }
      EXPECT_TRUE(response.WaitForTerminal(std::chrono::milliseconds(2000)));
    }
    EXPECT_EQ(response.terminal_count(), 1);
    EXPECT_EQ(response.status(), 200);
  }
}

TEST_F(TransportCurlLifecycleTest, ReentrantDestroyTransportInsideCallback) {
  LoopbackTestServer server;
  ASSERT_TRUE(server.Start(/*stall_until_release=*/false));

  struct ReentrantResponse : public Response {
    std::unique_ptr<TransportCurl> owned_transport;
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;

    void MarkCompleted() override {
      Response::MarkCompleted();
      // Destroy TransportCurl synchronously on CurlThread (matching Cloud
      // Functions callback teardown); must not self-deadlock or UAF.
      owned_transport.reset();
      {
        std::lock_guard<std::mutex> lock(mu);
        done = true;
        cv.notify_all();
      }
    }
  };

  Request request;
  request.set_url(server.Url().c_str());
  request.set_method(util::kGet);
  request.options().timeout_ms = 5000;

  ReentrantResponse response;
  response.owned_transport = std::make_unique<TransportCurl>();
  response.owned_transport->set_is_async(true);
  response.owned_transport->Perform(&request, &response, nullptr);

  std::unique_lock<std::mutex> lock(response.mu);
  EXPECT_TRUE(response.cv.wait_for(lock, std::chrono::milliseconds(2000),
                                   [&] { return response.done; }));
  EXPECT_EQ(response.owned_transport, nullptr);
  EXPECT_EQ(response.status(), 200);
}

TEST_F(TransportCurlLifecycleTest,
       CancelQueuedRequestAndDestroyControllerImmediately) {
  LoopbackTestServer server;
  ASSERT_TRUE(server.Start(/*stall_until_release=*/true));

  for (int i = 0; i < 60; ++i) {
    Request request;
    request.set_url(server.Url().c_str());
    request.set_method(util::kGet);
    request.options().timeout_ms = 30000;

    LifecycleResponse response;
    {
      TransportCurl transport;
      transport.set_is_async(true);
      {
        flatbuffers::unique_ptr<Controller> controller;
        transport.Perform(&request, &response, &controller);
        ASSERT_NE(controller.get(), nullptr);
        EXPECT_TRUE(controller->Cancel());
        // Destroy ControllerCurl immediately so ~ControllerCurl() races with
        // CurlThread popping and detaching kRequestedActionFailCancelled.
      }
      EXPECT_TRUE(response.WaitForTerminal(std::chrono::milliseconds(2000)));
    }
    EXPECT_EQ(response.terminal_count(), 1);
    EXPECT_EQ(response.failed_count(), 1);
  }
}

}  // namespace
}  // namespace rest
}  // namespace firebase
