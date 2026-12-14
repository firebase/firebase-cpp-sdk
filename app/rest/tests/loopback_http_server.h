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

#ifndef FIREBASE_APP_REST_TESTS_LOOPBACK_HTTP_SERVER_H_
#define FIREBASE_APP_REST_TESTS_LOOPBACK_HTTP_SERVER_H_

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/src/include/firebase/internal/platform.h"

#if FIREBASE_PLATFORM_WINDOWS
// clang-format off
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
// clang-format on
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace firebase {
namespace rest {
namespace testing {

struct HttpRequest {
  std::string method;
  std::string path;
  // Header names are stored lowercased for case-insensitive lookup.
  std::map<std::string, std::string> headers;
  std::string body;

  bool HasHeader(const std::string& name) const {
    return headers.find(ToLowerAscii(name)) != headers.end();
  }

  std::string GetHeader(const std::string& name) const {
    auto it = headers.find(ToLowerAscii(name));
    return it == headers.end() ? std::string() : it->second;
  }

  static std::string ToLowerAscii(const std::string& input) {
    std::string out = input;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    return out;
  }
};

struct HttpResponse {
  int status_code = 200;
  std::string status_text = "OK";
  std::string content_type = "application/json";
  std::map<std::string, std::string> extra_headers;
  std::string body;
};

// Hermetic POSIX/Winsock2 HTTP/1.1 loopback test server bound to 127.0.0.1:0.
// Uses bounded poll/select timeouts so Stop() and destruction never hang.
class LoopbackHttpServer {
 public:
  using Handler = std::function<HttpResponse(const HttpRequest&)>;

  explicit LoopbackHttpServer(Handler handler) : handler_(std::move(handler)) {
#if FIREBASE_PLATFORM_WINDOWS
    WSADATA wsa_data;
    wsa_initialized_ = (WSAStartup(MAKEWORD(2, 2), &wsa_data) == 0);
#endif
  }

  ~LoopbackHttpServer() {
    Stop();
#if FIREBASE_PLATFORM_WINDOWS
    if (wsa_initialized_) {
      WSACleanup();
    }
#endif
  }

  LoopbackHttpServer(const LoopbackHttpServer&) = delete;
  LoopbackHttpServer& operator=(const LoopbackHttpServer&) = delete;

  bool Start() {
#if FIREBASE_PLATFORM_WINDOWS
    if (!wsa_initialized_) {
      return false;
    }
#endif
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

    if (listen(listen_sock_, 128) != 0) {
      CloseSocket(listen_sock_);
      listen_sock_ = kInvalidSocket;
      return false;
    }

    sockaddr_in bound_addr;
    socklen_t addr_len = sizeof(bound_addr);
    if (getsockname(listen_sock_, reinterpret_cast<sockaddr*>(&bound_addr),
                    &addr_len) != 0) {
      CloseSocket(listen_sock_);
      listen_sock_ = kInvalidSocket;
      return false;
    }
    port_.store(ntohs(bound_addr.sin_port), std::memory_order_release);

    stop_requested_.store(false, std::memory_order_release);
    accept_thread_ = std::thread(&LoopbackHttpServer::AcceptLoop, this);
    return true;
  }

  void Stop() {
    stop_requested_.store(true, std::memory_order_release);
    if (accept_thread_.joinable()) {
      accept_thread_.join();
    }
    if (listen_sock_ != kInvalidSocket) {
      CloseSocket(listen_sock_);
      listen_sock_ = kInvalidSocket;
    }
    std::vector<std::thread> threads;
    {
      std::lock_guard<std::mutex> lock(threads_mutex_);
      threads.swap(connection_threads_);
    }
    for (std::thread& t : threads) {
      if (t.joinable()) {
        t.join();
      }
    }
  }

  uint16_t port() const { return port_.load(std::memory_order_acquire); }

  std::string url() const {
    return "http://127.0.0.1:" + std::to_string(port());
  }

  bool stop_requested() const {
    return stop_requested_.load(std::memory_order_acquire);
  }

 private:
#if FIREBASE_PLATFORM_WINDOWS
  using SocketHandle = SOCKET;
  static constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
  static void CloseSocket(SocketHandle sock) { closesocket(sock); }
#else
  using SocketHandle = int;
  static constexpr SocketHandle kInvalidSocket = -1;
  static void CloseSocket(SocketHandle sock) { close(sock); }
#endif

  static bool WaitReadable(SocketHandle sock, int timeout_ms) {
#if FIREBASE_PLATFORM_WINDOWS
    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(sock, &read_fds);
    timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    return select(0, &read_fds, nullptr, nullptr, &tv) > 0;
#else
    pollfd pfd;
    pfd.fd = sock;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int rc = -1;
    do {
      rc = poll(&pfd, 1, timeout_ms);
    } while (rc < 0 && errno == EINTR);
    return rc > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
#endif
  }

  static bool SendAll(SocketHandle sock, const char* data, size_t len) {
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    size_t offset = 0;
    while (offset < len) {
      int chunk = static_cast<int>(len - offset);
      auto sent = send(sock, data + offset, chunk, flags);
#if !FIREBASE_PLATFORM_WINDOWS
      if (sent < 0 && errno == EINTR) {
        continue;
      }
#endif
      if (sent <= 0) {
        return false;
      }
      offset += static_cast<size_t>(sent);
    }
    return true;
  }

  static std::string TrimAscii(const std::string& input) {
    size_t start = 0;
    while (start < input.size() &&
           (input[start] == ' ' || input[start] == '\t' ||
            input[start] == '\r' || input[start] == '\n')) {
      ++start;
    }
    size_t end = input.size();
    while (end > start && (input[end - 1] == ' ' || input[end - 1] == '\t' ||
                           input[end - 1] == '\r' || input[end - 1] == '\n')) {
      --end;
    }
    return input.substr(start, end - start);
  }

  void AcceptLoop() {
    while (!stop_requested_.load(std::memory_order_acquire)) {
      if (!WaitReadable(listen_sock_, /*timeout_ms=*/20)) {
        continue;
      }
      sockaddr_in client_addr;
      socklen_t client_len = sizeof(client_addr);
      SocketHandle client = accept(
          listen_sock_, reinterpret_cast<sockaddr*>(&client_addr), &client_len);
      if (client == kInvalidSocket) {
        continue;
      }
#ifdef SO_NOSIGPIPE
      int nosigpipe = 1;
      setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE,
                 reinterpret_cast<const char*>(&nosigpipe), sizeof(nosigpipe));
#endif
      std::lock_guard<std::mutex> lock(threads_mutex_);
      connection_threads_.emplace_back(&LoopbackHttpServer::HandleConnection,
                                       this, client);
    }
  }

  bool ReadUntil(SocketHandle sock, std::string* buffer,
                 const std::string& delimiter) const {
    char chunk[4096];
    while (buffer->find(delimiter) == std::string::npos) {
      if (stop_requested_.load(std::memory_order_acquire)) {
        return false;
      }
      if (!WaitReadable(sock, /*timeout_ms=*/20)) {
        continue;
      }
      auto received = recv(sock, chunk, static_cast<int>(sizeof(chunk)), 0);
#if !FIREBASE_PLATFORM_WINDOWS
      if (received < 0 && errno == EINTR) {
        continue;
      }
#endif
      if (received <= 0) {
        return false;
      }
      buffer->append(chunk, static_cast<size_t>(received));
    }
    return true;
  }

  bool ReadExactBytes(SocketHandle sock, std::string* buffer,
                      size_t target_size) const {
    char chunk[4096];
    while (buffer->size() < target_size) {
      if (stop_requested_.load(std::memory_order_acquire)) {
        return false;
      }
      if (!WaitReadable(sock, /*timeout_ms=*/20)) {
        continue;
      }
      auto received = recv(sock, chunk, static_cast<int>(sizeof(chunk)), 0);
#if !FIREBASE_PLATFORM_WINDOWS
      if (received < 0 && errno == EINTR) {
        continue;
      }
#endif
      if (received <= 0) {
        return false;
      }
      buffer->append(chunk, static_cast<size_t>(received));
    }
    return true;
  }

  void HandleConnection(SocketHandle client) {
    std::string raw;
    if (!ReadUntil(client, &raw, "\r\n\r\n")) {
      CloseSocket(client);
      return;
    }

    const size_t header_end = raw.find("\r\n\r\n");
    const std::string header_block = raw.substr(0, header_end);
    std::string body = raw.substr(header_end + 4);

    HttpRequest request;
    std::istringstream stream(header_block);
    std::string request_line;
    if (std::getline(stream, request_line)) {
      if (!request_line.empty() && request_line.back() == '\r') {
        request_line.pop_back();
      }
      std::istringstream line_stream(request_line);
      line_stream >> request.method >> request.path;
    }

    std::string header_line;
    while (std::getline(stream, header_line)) {
      if (!header_line.empty() && header_line.back() == '\r') {
        header_line.pop_back();
      }
      size_t colon = header_line.find(':');
      if (colon == std::string::npos) {
        continue;
      }
      std::string name =
          HttpRequest::ToLowerAscii(TrimAscii(header_line.substr(0, colon)));
      std::string value = TrimAscii(header_line.substr(colon + 1));
      request.headers[name] = value;
    }

    if (HttpRequest::ToLowerAscii(request.GetHeader("expect")) ==
        "100-continue") {
      static constexpr char kContinue[] = "HTTP/1.1 100 Continue\r\n\r\n";
      if (!SendAll(client, kContinue, sizeof(kContinue) - 1)) {
        CloseSocket(client);
        return;
      }
    }

    const std::string content_length_str = request.GetHeader("content-length");
    if (!content_length_str.empty()) {
      char* end_ptr = nullptr;
      unsigned long long content_length =
          std::strtoull(content_length_str.c_str(), &end_ptr, 10);
      if (end_ptr != content_length_str.c_str()) {
        if (!ReadExactBytes(client, &body,
                            static_cast<size_t>(content_length))) {
          CloseSocket(client);
          return;
        }
        body.resize(static_cast<size_t>(content_length));
      }
    }
    request.body = std::move(body);

    HttpResponse response = handler_ ? handler_(request) : HttpResponse();

    std::ostringstream wire;
    wire << "HTTP/1.1 " << response.status_code << " " << response.status_text
         << "\r\n";
    if (!response.content_type.empty()) {
      wire << "Content-Type: " << response.content_type << "\r\n";
    }
    for (const auto& pair : response.extra_headers) {
      wire << pair.first << ": " << pair.second << "\r\n";
    }
    wire << "Content-Length: " << response.body.size() << "\r\n";
    wire << "Connection: close\r\n\r\n";
    wire << response.body;

    const std::string payload = wire.str();
    SendAll(client, payload.data(), payload.size());
    CloseSocket(client);
  }

  Handler handler_;
#if FIREBASE_PLATFORM_WINDOWS
  bool wsa_initialized_ = false;
#endif
  SocketHandle listen_sock_ = kInvalidSocket;
  std::atomic<uint16_t> port_{0};
  std::atomic<bool> stop_requested_{false};
  std::thread accept_thread_;
  std::mutex threads_mutex_;
  std::vector<std::thread> connection_threads_;
};

}  // namespace testing
}  // namespace rest
}  // namespace firebase

#endif  // FIREBASE_APP_REST_TESTS_LOOPBACK_HTTP_SERVER_H_
