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
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using SocketFd = SOCKET;
constexpr SocketFd kInvalidSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketFd = int;
constexpr SocketFd kInvalidSocket = -1;
#endif

#include "app/http/http_transport.h"
#include "gtest/gtest.h"

namespace firebase {
namespace http {
namespace {

void EnsureSocketSubsystemInitialized() {
#if defined(_WIN32)
  static std::once_flag wsa_once;
  std::call_once(wsa_once, []() {
    WSADATA data{};
    WSAStartup(MAKEWORD(2, 2), &data);
  });
#else
  static std::once_flag sigpipe_once;
  std::call_once(sigpipe_once, []() { std::signal(SIGPIPE, SIG_IGN); });
#endif
}

void CloseSocket(SocketFd fd) {
  if (fd == kInvalidSocket) return;
#if defined(_WIN32)
  closesocket(fd);
#else
  close(fd);
#endif
}

void ShutdownWrite(SocketFd fd) {
  if (fd == kInvalidSocket) return;
#if defined(_WIN32)
  shutdown(fd, SD_SEND);
#else
  shutdown(fd, SHUT_WR);
#endif
}

bool WaitForSocketReadable(SocketFd fd, int timeout_ms) {
  fd_set read_fds;
  FD_ZERO(&read_fds);
  FD_SET(fd, &read_fds);
  timeval tv{};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
#if defined(_WIN32)
  int ready = select(0, &read_fds, nullptr, nullptr, &tv);
#else
  int ready = select(fd + 1, &read_fds, nullptr, nullptr, &tv);
#endif
  return ready > 0;
}

bool WaitForSocketWritable(SocketFd fd, int timeout_ms) {
  fd_set write_fds;
  FD_ZERO(&write_fds);
  FD_SET(fd, &write_fds);
  timeval tv{};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
#if defined(_WIN32)
  int ready = select(0, nullptr, &write_fds, nullptr, &tv);
#else
  int ready = select(fd + 1, nullptr, &write_fds, nullptr, &tv);
#endif
  return ready > 0;
}

void SetNonBlocking(SocketFd fd) {
#if defined(_WIN32)
  u_long enabled = 1;
  ioctlsocket(fd, FIONBIO, &enabled);
#else
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
#endif
}

// Sends what a non-blocking socket accepts right now. Returns the number of
// bytes sent, 0 if the socket buffer is full, or -1 on any other error.
int SendSome(SocketFd fd, const char* data, size_t len) {
#if defined(_WIN32)
  int n = send(fd, data, static_cast<int>(len), 0);
  if (n < 0) {
    return WSAGetLastError() == WSAEWOULDBLOCK ? 0 : -1;
  }
  return n;
#else
#ifdef MSG_NOSIGNAL
  constexpr int kSendFlags = MSG_NOSIGNAL;
#else
  constexpr int kSendFlags = 0;
#endif
  ssize_t n = send(fd, data, len, kSendFlags);
  if (n < 0) {
    return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
  }
  return static_cast<int>(n);
#endif
}

// Returns a loopback port that nothing listens on.
int ClosedLoopbackPort() {
  SocketFd probe = socket(AF_INET, SOCK_STREAM, 0);
  EXPECT_NE(probe, kInvalidSocket);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  EXPECT_EQ(bind(probe, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  sockaddr_in bound{};
#if defined(_WIN32)
  int bound_len = sizeof(bound);
#else
  socklen_t bound_len = sizeof(bound);
#endif
  EXPECT_EQ(getsockname(probe, reinterpret_cast<sockaddr*>(&bound), &bound_len),
            0);
  CloseSocket(probe);
  return ntohs(bound.sin_port);
}

bool WaitForPeerClose(SocketFd fd, int timeout_ms) {
  auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  char drain[4096];
  while (true) {
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return false;
    }
    int rem_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count());
    if (rem_ms <= 0) rem_ms = 1;
    if (!WaitForSocketReadable(fd, rem_ms)) {
      return false;
    }
#if defined(_WIN32)
    int n = recv(fd, drain, sizeof(drain), 0);
#else
    ssize_t n = recv(fd, drain, sizeof(drain), 0);
#endif
    if (n <= 0) {
      return true;
    }
  }
}

bool SendAll(SocketFd fd, const char* data, size_t len) {
  size_t sent = 0;
  while (sent < len) {
#if defined(_WIN32)
    int n = send(fd, data + sent, static_cast<int>(len - sent), 0);
#else
#ifdef MSG_NOSIGNAL
    constexpr int kSendFlags = MSG_NOSIGNAL;
#else
    constexpr int kSendFlags = 0;
#endif
    ssize_t n = send(fd, data + sent, len - sent, kSendFlags);
#endif
    if (n <= 0) {
      return false;
    }
    sent += static_cast<size_t>(n);
  }
  return true;
}

bool SendAll(SocketFd fd, std::string_view s) {
  return SendAll(fd, s.data(), s.size());
}

// Reads from `fd` until the request head and `body_bytes` bytes after it have
// arrived. Use only for requests whose body is not chunked.
bool ReadRequestHeadAndBody(SocketFd fd, size_t body_bytes) {
  std::string head;
  size_t body_received = 0;
  bool head_complete = false;
  char tmp[16384];
  while (!head_complete || body_received < body_bytes) {
#if defined(_WIN32)
    int n = recv(fd, tmp, sizeof(tmp), 0);
#else
    ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
#endif
    if (n <= 0) {
      return false;
    }
    if (head_complete) {
      body_received += static_cast<size_t>(n);
      continue;
    }
    head.append(tmp, static_cast<size_t>(n));
    size_t head_end = head.find("\r\n\r\n");
    if (head_end != std::string::npos) {
      head_complete = true;
      body_received = head.size() - (head_end + 4);
    }
  }
  return true;
}

// Deterministic body byte for `offset`; unlike a short repeating pattern it
// exposes dropped, duplicated, or reordered blocks.
uint8_t PatternByte(size_t offset) {
  return static_cast<uint8_t>((static_cast<uint64_t>(offset) * 2654435761u) >>
                              24);
}

struct ParsedRequest {
  std::string method;
  std::string target;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;

  std::string GetHeader(std::string_view name) const {
    for (const auto& kv : headers) {
      if (AsciiEqualsIgnoreCase(kv.first, name)) {
        return kv.second;
      }
    }
    return {};
  }

  bool HasHeader(std::string_view name) const {
    for (const auto& kv : headers) {
      if (AsciiEqualsIgnoreCase(kv.first, name)) {
        return true;
      }
    }
    return false;
  }
};

// Minimal in-process HTTP/1.1 loopback test server for deterministic HTTP & SSE
// integration testing (supports chunked uploads, SSE trickle streams, idle
// stalls, raw connection handlers, and concurrent connections).
class LoopbackHttpServer {
 public:
  using Handler = std::function<void(const ParsedRequest&, SocketFd)>;
  // Handles an accepted connection itself; the server reads nothing first.
  using RawHandler = std::function<void(SocketFd)>;

  // When `raw_handler` is set it serves every connection and `handler` is not
  // used.
  explicit LoopbackHttpServer(Handler handler, RawHandler raw_handler = nullptr)
      : handler_(std::move(handler)), raw_handler_(std::move(raw_handler)) {
    EnsureSocketSubsystemInitialized();
    SocketFd fd = socket(AF_INET, SOCK_STREAM, 0);
    listen_fd_.store(fd, std::memory_order_release);
    EXPECT_NE(fd, kInvalidSocket);

    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    EXPECT_EQ(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    EXPECT_EQ(listen(fd, 32), 0);

    sockaddr_in bound{};
#if defined(_WIN32)
    int bound_len = sizeof(bound);
#else
    socklen_t bound_len = sizeof(bound);
#endif
    EXPECT_EQ(getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &bound_len),
              0);
    port_ = ntohs(bound.sin_port);

    accept_thread_ = std::thread([this]() { AcceptLoop(); });
  }

  ~LoopbackHttpServer() { Stop(); }

  void Stop() {
    if (stopped_.exchange(true)) {
      return;
    }
    if (port_ > 0) {
      SocketFd wake = socket(AF_INET, SOCK_STREAM, 0);
      if (wake != kInvalidSocket) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<uint16_t>(port_));
        (void)connect(wake, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        CloseSocket(wake);
      }
    }
    if (accept_thread_.joinable()) {
      accept_thread_.join();
    }
    SocketFd to_close =
        listen_fd_.exchange(kInvalidSocket, std::memory_order_acq_rel);
    if (to_close != kInvalidSocket) {
      CloseSocket(to_close);
    }
    std::vector<std::thread> to_join;
    {
      std::lock_guard<std::mutex> lock(workers_mutex_);
      to_join.swap(workers_);
    }
    for (auto& t : to_join) {
      if (t.joinable()) {
        t.join();
      }
    }
  }

  int port() const { return port_; }

  std::string Url(std::string_view path) const {
    return "http://127.0.0.1:" + std::to_string(port_) + std::string(path);
  }

 private:
  void AcceptLoop() {
    while (!stopped_.load()) {
      SocketFd fd = listen_fd_.load(std::memory_order_acquire);
      if (fd == kInvalidSocket) {
        break;
      }
      if (!WaitForSocketReadable(fd, 50)) {
        continue;
      }
      if (stopped_.load()) {
        break;
      }
      sockaddr_in client_addr{};
#if defined(_WIN32)
      int len = sizeof(client_addr);
#else
      socklen_t len = sizeof(client_addr);
#endif
      SocketFd client =
          accept(fd, reinterpret_cast<sockaddr*>(&client_addr), &len);
      if (client == kInvalidSocket) {
        if (stopped_.load()) break;
        continue;
      }
      if (stopped_.load()) {
        CloseSocket(client);
        break;
      }
      int nodelay = 1;
      setsockopt(client, IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
#ifdef SO_NOSIGPIPE
      int nosigpipe = 1;
      setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE,
                 reinterpret_cast<const char*>(&nosigpipe), sizeof(nosigpipe));
#endif
      std::lock_guard<std::mutex> lock(workers_mutex_);
      workers_.emplace_back([this, client]() {
        HandleClient(client);
        CloseSocket(client);
      });
    }
  }

  static bool ReadHttpRequest(SocketFd fd, ParsedRequest* out) {
    std::string buf;
    char tmp[4096];
    size_t header_end = std::string::npos;
    while (header_end == std::string::npos) {
#if defined(_WIN32)
      int n = recv(fd, tmp, sizeof(tmp), 0);
#else
      ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
#endif
      if (n <= 0) return false;
      buf.append(tmp, static_cast<size_t>(n));
      header_end = buf.find("\r\n\r\n");
    }

    std::string header_block = buf.substr(0, header_end);
    std::string remainder = buf.substr(header_end + 4);

    size_t line_end = header_block.find("\r\n");
    std::string req_line = line_end == std::string::npos
                               ? header_block
                               : header_block.substr(0, line_end);
    size_t sp1 = req_line.find(' ');
    size_t sp2 = sp1 == std::string::npos ? std::string::npos
                                          : req_line.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) {
      return false;
    }
    out->method = req_line.substr(0, sp1);
    out->target = req_line.substr(sp1 + 1, sp2 - (sp1 + 1));

    size_t pos =
        line_end == std::string::npos ? header_block.size() : line_end + 2;
    while (pos < header_block.size()) {
      size_t next = header_block.find("\r\n", pos);
      std::string_view line =
          next == std::string::npos
              ? std::string_view(header_block).substr(pos)
              : std::string_view(header_block).substr(pos, next - pos);
      pos = next == std::string::npos ? header_block.size() : next + 2;
      size_t colon = line.find(':');
      if (colon != std::string_view::npos && colon > 0) {
        out->headers.emplace_back(
            std::string(TrimAsciiWhitespace(line.substr(0, colon))),
            std::string(TrimAsciiWhitespace(line.substr(colon + 1))));
      }
    }

    std::string te = out->GetHeader("Transfer-Encoding");
    if (AsciiEqualsIgnoreCase(te, "chunked")) {
      std::string raw = std::move(remainder);
      auto ensure = [&](size_t need) -> bool {
        while (raw.size() < need) {
#if defined(_WIN32)
          int n = recv(fd, tmp, sizeof(tmp), 0);
#else
          ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
#endif
          if (n <= 0) return false;
          raw.append(tmp, static_cast<size_t>(n));
        }
        return true;
      };
      while (true) {
        size_t crlf = raw.find("\r\n");
        while (crlf == std::string::npos) {
          if (!ensure(raw.size() + 1)) return false;
          crlf = raw.find("\r\n");
        }
        size_t chunk_len = static_cast<size_t>(
            std::strtoull(raw.substr(0, crlf).c_str(), nullptr, 16));
        raw.erase(0, crlf + 2);
        if (chunk_len == 0) {
          ensure(2);
          break;
        }
        if (!ensure(chunk_len + 2)) return false;
        out->body.append(raw.data(), chunk_len);
        raw.erase(0, chunk_len + 2);
      }
    } else {
      std::string cl = out->GetHeader("Content-Length");
      size_t content_len =
          cl.empty()
              ? 0
              : static_cast<size_t>(std::strtoull(cl.c_str(), nullptr, 10));
      out->body = std::move(remainder);
      while (out->body.size() < content_len) {
#if defined(_WIN32)
        int n = recv(fd, tmp, sizeof(tmp), 0);
#else
        ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
#endif
        if (n <= 0) return false;
        out->body.append(tmp, static_cast<size_t>(n));
      }
      if (out->body.size() > content_len) {
        out->body.resize(content_len);
      }
    }
    return true;
  }

  void HandleClient(SocketFd fd) {
    if (raw_handler_) {
      raw_handler_(fd);
      return;
    }
    ParsedRequest req;
    if (!ReadHttpRequest(fd, &req)) {
      return;
    }
    handler_(req, fd);
  }

  Handler handler_;
  RawHandler raw_handler_;
  std::atomic<SocketFd> listen_fd_{kInvalidSocket};
  int port_ = 0;
  std::atomic<bool> stopped_{false};
  std::thread accept_thread_;
  std::mutex workers_mutex_;
  std::vector<std::thread> workers_;
};

// Event-driven test helper that asserts exact completion events using blocking
// `HttpWaitNextEventInternal` calls (never polling in a sleep loop, T2).
class BlockingEventDemux {
 public:
  void DrainStale() {
    buffered_.clear();
    while (HttpWaitNextEventInternal(0) != 0) {
    }
  }

  bool WaitFor(int64_t handle, HttpEventKind expected_kind, int timeout_ms) {
    auto& q = buffered_[handle];
    for (auto it = q.begin(); it != q.end(); ++it) {
      if (*it == expected_kind) {
        q.erase(it);
        return true;
      }
    }

    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeout_ms);
    while (true) {
      auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        return false;
      }
      int32_t rem_ms = static_cast<int32_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count());
      if (rem_ms <= 0) {
        rem_ms = 1;
      }
      int64_t ev = HttpWaitNextEventInternal(rem_ms);
      if (ev == 0) {
        return false;
      }
      int64_t ev_handle = ev >> 8;
      auto ev_kind = static_cast<HttpEventKind>(ev & 0xFF);
      if (ev_handle == handle && ev_kind == expected_kind) {
        return true;
      }
      buffered_[ev_handle].push_back(ev_kind);
    }
  }

 private:
  std::unordered_map<int64_t, std::deque<HttpEventKind>> buffered_;
};

int32_t WaitHeaders(BlockingEventDemux* demux, int64_t handle,
                    int timeout_ms = 5000) {
  int32_t status = HttpPollResponseHeadersInternal(handle);
  if (status != 0) {
    return status;
  }
  EXPECT_TRUE(
      demux->WaitFor(handle, kHttpEventResponseHeadersReady, timeout_ms))
      << "Timed out waiting for kHttpEventResponseHeadersReady on handle "
      << handle;
  return HttpPollResponseHeadersInternal(handle);
}

bool ReadAllBody(BlockingEventDemux* demux, int64_t handle, std::string* out,
                 int timeout_ms = 10000) {
  auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  char buf[16384];
  while (true) {
    int32_t n = HttpTryReadResponseBodyInternal(handle, buf, sizeof(buf));
    if (n > 0) {
      out->append(buf, static_cast<size_t>(n));
      continue;
    }
    if (n == 0) {
      return true;
    }
    if (n == kHttpReadErrorOrCanceled) {
      return false;
    }
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return false;
    }
    int rem_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count());
    if (!demux->WaitFor(handle, kHttpEventResponseBodyAvailable,
                        (std::max)(rem_ms, 1))) {
      ADD_FAILURE() << "Expected kHttpEventResponseBodyAvailable event";
      return false;
    }
  }
}

// Result of `WriteBody` when the deadline passed before every byte was
// accepted.
constexpr int32_t kWriteTimedOut = 1;

// Writes `len` request body bytes without finishing the body. Returns 0 once
// every byte was accepted, the negative result of
// `HttpTryWriteRequestBodyInternal` if it refused a write, or `kWriteTimedOut`.
int32_t WriteBody(BlockingEventDemux* demux, int64_t handle,
                  const uint8_t* data, size_t len, int timeout_ms = 10000) {
  auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  size_t offset = 0;
  while (offset < len) {
    int32_t to_send = static_cast<int32_t>(
        (std::min)(len - offset, static_cast<size_t>(65536)));
    int32_t n = HttpTryWriteRequestBodyInternal(
        handle, const_cast<uint8_t*>(data + offset), to_send);
    if (n < 0) return n;
    if (n > 0) {
      offset += static_cast<size_t>(n);
      continue;
    }
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return kWriteTimedOut;
    }
    int rem_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
            .count());
    if (!demux->WaitFor(handle, kHttpEventRequestSpaceAvailable,
                        (std::max)(rem_ms, 1))) {
      ADD_FAILURE() << "Expected kHttpEventRequestSpaceAvailable event";
      return kWriteTimedOut;
    }
  }
  return 0;
}

bool WriteAllBody(BlockingEventDemux* demux, int64_t handle,
                  const uint8_t* data, size_t len, int timeout_ms = 10000) {
  if (WriteBody(demux, handle, data, len, timeout_ms) != 0) {
    return false;
  }
  HttpFinishRequestBodyInternal(handle);
  return true;
}

TEST(HttpTransportCurlTest, GetBasic200AndMultiValueHeaders) {
  BlockingEventDemux demux;
  demux.DrainStale();

  LoopbackHttpServer server([](const ParsedRequest& req, SocketFd fd) {
    EXPECT_EQ(req.method, "GET");
    EXPECT_EQ(req.target, "/hello");
    EXPECT_EQ(req.GetHeader("X-Client"), "firebase-cpp");
    SendAll(fd,
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/plain\r\n"
            "Set-Cookie: a=1\r\n"
            "Set-Cookie: b=2\r\n"
            "Content-Length: 5\r\n"
            "Connection: close\r\n"
            "\r\n"
            "world");
  });

  int64_t h = HttpCreateRequestInternal("GET", server.Url("/hello").c_str(),
                                        "X-Client\tfirebase-cpp\n", "",
                                        kNoRequestContent);
  HttpStartRequestInternal(h);
  ASSERT_EQ(WaitHeaders(&demux, h), 200);

  std::string raw_headers = HttpGetResponseHeadersInternal(h);
  EXPECT_NE(raw_headers.find("Set-Cookie\ta=1\n"), std::string::npos);
  EXPECT_NE(raw_headers.find("Set-Cookie\tb=2\n"), std::string::npos);

  std::string body;
  ASSERT_TRUE(ReadAllBody(&demux, h, &body));
  EXPECT_EQ(body, "world");
  HttpDestroyRequestInternal(h);
}

TEST(HttpTransportCurlTest, ZeroLengthGetAndHeadStayGetAndHead) {
  BlockingEventDemux demux;
  demux.DrainStale();

  std::mutex mu;
  std::string get_method;
  std::string head_method;
  LoopbackHttpServer server([&](const ParsedRequest& req, SocketFd fd) {
    if (req.target == "/zero-get") {
      {
        std::lock_guard<std::mutex> lock(mu);
        get_method = req.method;
      }
      SendAll(fd,
              "HTTP/1.1 200 OK\r\n"
              "Content-Length: 2\r\n"
              "Connection: close\r\n\r\nok");
    } else if (req.target == "/zero-head") {
      {
        std::lock_guard<std::mutex> lock(mu);
        head_method = req.method;
      }
      SendAll(fd,
              "HTTP/1.1 200 OK\r\n"
              "Content-Length: 1234\r\n"
              "Connection: close\r\n\r\n");
    }
  });

  int64_t h1 = HttpCreateRequestInternal("GET", server.Url("/zero-get").c_str(),
                                         "", "", 0);
  HttpStartRequestInternal(h1);
  ASSERT_EQ(WaitHeaders(&demux, h1), 200);
  std::string b1;
  ASSERT_TRUE(ReadAllBody(&demux, h1, &b1));
  EXPECT_EQ(b1, "ok");
  HttpDestroyRequestInternal(h1);

  int64_t h2 = HttpCreateRequestInternal(
      "HEAD", server.Url("/zero-head").c_str(), "", "", 0);
  HttpStartRequestInternal(h2);
  ASSERT_EQ(WaitHeaders(&demux, h2), 200);
  std::string b2;
  ASSERT_TRUE(ReadAllBody(&demux, h2, &b2));
  EXPECT_TRUE(b2.empty());
  HttpDestroyRequestInternal(h2);

  std::lock_guard<std::mutex> lock(mu);
  EXPECT_EQ(get_method, "GET");
  EXPECT_EQ(head_method, "HEAD");
}

TEST(HttpTransportCurlTest, PostJsonAndError400And204NoContent) {
  BlockingEventDemux demux;
  demux.DrainStale();

  LoopbackHttpServer server([](const ParsedRequest& req, SocketFd fd) {
    if (req.target == "/callable") {
      EXPECT_EQ(req.method, "POST");
      EXPECT_EQ(req.body, "{\"data\":{\"msg\":\"hi\"}}");
      std::string resp = "{\"result\":{\"echo\":\"hi\"}}";
      SendAll(fd,
              "HTTP/1.1 200 OK\r\n"
              "Content-Type: application/json\r\n"
              "Content-Length: " +
                  std::to_string(resp.size()) +
                  "\r\nConnection: close\r\n\r\n" + resp);
    } else if (req.target == "/err400") {
      std::string resp = "{\"error\":{\"status\":\"INVALID_ARGUMENT\"}}";
      SendAll(fd,
              "HTTP/1.1 400 Bad Request\r\n"
              "Content-Type: application/json\r\n"
              "Content-Length: " +
                  std::to_string(resp.size()) +
                  "\r\nConnection: close\r\n\r\n" + resp);
    } else if (req.target == "/delete") {
      EXPECT_EQ(req.method, "DELETE");
      SendAll(fd,
              "HTTP/1.1 204 No Content\r\n"
              "Connection: close\r\n\r\n");
    }
  });

  // 1. JSON POST
  const std::string payload = "{\"data\":{\"msg\":\"hi\"}}";
  int64_t h1 =
      HttpCreateRequestInternal("POST", server.Url("/callable").c_str(),
                                "Content-Type\tapplication/json\n", "",
                                static_cast<int64_t>(payload.size()));
  HttpStartRequestInternal(h1);
  ASSERT_TRUE(WriteAllBody(&demux, h1,
                           reinterpret_cast<const uint8_t*>(payload.data()),
                           payload.size()));
  ASSERT_EQ(WaitHeaders(&demux, h1), 200);
  std::string body1;
  ASSERT_TRUE(ReadAllBody(&demux, h1, &body1));
  EXPECT_EQ(body1, "{\"result\":{\"echo\":\"hi\"}}");
  HttpDestroyRequestInternal(h1);

  // 2. 400 error JSON body preserved
  int64_t h2 = HttpCreateRequestInternal("POST", server.Url("/err400").c_str(),
                                         "", "", 0);
  HttpStartRequestInternal(h2);
  ASSERT_EQ(WaitHeaders(&demux, h2), 400);
  std::string body2;
  ASSERT_TRUE(ReadAllBody(&demux, h2, &body2));
  EXPECT_EQ(body2, "{\"error\":{\"status\":\"INVALID_ARGUMENT\"}}");
  HttpDestroyRequestInternal(h2);

  // 3. 204 No Content
  int64_t h3 = HttpCreateRequestInternal(
      "DELETE", server.Url("/delete").c_str(), "", "", kNoRequestContent);
  HttpStartRequestInternal(h3);
  ASSERT_EQ(WaitHeaders(&demux, h3), 204);
  std::string body3;
  ASSERT_TRUE(ReadAllBody(&demux, h3, &body3));
  EXPECT_TRUE(body3.empty());
  HttpDestroyRequestInternal(h3);
}

TEST(HttpTransportCurlTest, SseTrickleStreamingImmediateDelivery) {
  BlockingEventDemux demux;
  demux.DrainStale();

  std::mutex gate_mu;
  std::condition_variable gate_cv;
  int client_acked_chunk = 0;

  LoopbackHttpServer server([&](const ParsedRequest& req, SocketFd fd) {
    EXPECT_EQ(req.method, "POST");
    EXPECT_EQ(req.GetHeader("Accept"), "text/event-stream");
    SendAll(fd,
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Transfer-Encoding: chunked\r\n"
            "Connection: close\r\n"
            "\r\n");

    auto send_chunk = [&](std::string_view sse) {
      char hex[32];
      std::snprintf(hex, sizeof(hex), "%zx\r\n", sse.size());
      SendAll(fd, hex);
      SendAll(fd, sse);
      SendAll(fd, "\r\n");
    };

    send_chunk("data: {\"seq\":1}\n\n");
    {
      std::unique_lock<std::mutex> lock(gate_mu);
      ASSERT_TRUE(gate_cv.wait_for(lock, std::chrono::seconds(5),
                                   [&]() { return client_acked_chunk >= 1; }));
    }

    send_chunk("data: {\"seq\":2}\n\n");
    {
      std::unique_lock<std::mutex> lock(gate_mu);
      ASSERT_TRUE(gate_cv.wait_for(lock, std::chrono::seconds(5),
                                   [&]() { return client_acked_chunk >= 2; }));
    }

    send_chunk("data: {\"seq\":3}\n\n");
    SendAll(fd, "0\r\n\r\n");
  });

  const std::string req_body = "{\"prompt\":\"stream\"}";
  int64_t h = HttpCreateRequestInternal(
      "POST", server.Url("/sse").c_str(),
      "Accept\ttext/event-stream\nContent-Type\tapplication/json\n", "",
      static_cast<int64_t>(req_body.size()));
  HttpStartRequestInternal(h);
  ASSERT_TRUE(WriteAllBody(&demux, h,
                           reinterpret_cast<const uint8_t*>(req_body.data()),
                           req_body.size()));
  ASSERT_EQ(WaitHeaders(&demux, h), 200);

  auto read_until = [&](std::string* accum, std::string_view needle) -> bool {
    char buf[1024];
    while (accum->find(needle) == std::string::npos) {
      int32_t n = HttpTryReadResponseBodyInternal(h, buf, sizeof(buf));
      if (n > 0) {
        accum->append(buf, static_cast<size_t>(n));
      } else if (n == 0 || n == kHttpReadErrorOrCanceled) {
        break;
      } else {
        if (!demux.WaitFor(h, kHttpEventResponseBodyAvailable, 5000)) {
          return false;
        }
      }
    }
    return accum->find(needle) != std::string::npos;
  };

  std::string accum;
  ASSERT_TRUE(read_until(&accum, "data: {\"seq\":1}\n\n"));
  {
    std::lock_guard<std::mutex> lock(gate_mu);
    client_acked_chunk = 1;
  }
  gate_cv.notify_all();

  ASSERT_TRUE(read_until(&accum, "data: {\"seq\":2}\n\n"));
  {
    std::lock_guard<std::mutex> lock(gate_mu);
    client_acked_chunk = 2;
  }
  gate_cv.notify_all();

  std::string rest;
  ASSERT_TRUE(ReadAllBody(&demux, h, &rest));
  accum.append(rest);
  EXPECT_NE(accum.find("data: {\"seq\":3}\n\n"), std::string::npos);
  HttpDestroyRequestInternal(h);
}

TEST(HttpTransportCurlTest, SseIdleCancelUnblocksPromptly) {
  BlockingEventDemux demux;
  demux.DrainStale();

  // T1: Server explicitly waits for peer socket close (EOF/RST) on cancel.
  std::mutex close_mu;
  std::condition_variable close_cv;
  bool server_observed_close = false;

  LoopbackHttpServer server([&](const ParsedRequest&, SocketFd fd) {
    SendAll(fd,
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Transfer-Encoding: chunked\r\n"
            "\r\n"
            "12\r\ndata: {\"ok\":true}\n\r\n");
    bool closed = WaitForPeerClose(fd, 5000);
    {
      std::lock_guard<std::mutex> lock(close_mu);
      server_observed_close = closed;
    }
    close_cv.notify_all();
  });

  int64_t h = HttpCreateRequestInternal("GET", server.Url("/hang").c_str(),
                                        "Accept\ttext/event-stream\n", "",
                                        kNoRequestContent);
  HttpStartRequestInternal(h);
  ASSERT_EQ(WaitHeaders(&demux, h), 200);

  // Read the first SSE chunk using blocking event waits (T2).
  std::string got;
  char buf[512];
  while (got.empty()) {
    int32_t n = HttpTryReadResponseBodyInternal(h, buf, sizeof(buf));
    if (n > 0) {
      got.append(buf, static_cast<size_t>(n));
    } else {
      ASSERT_EQ(n, kHttpReadWouldBlock);
      ASSERT_TRUE(demux.WaitFor(h, kHttpEventResponseBodyAvailable, 5000));
    }
  }
  EXPECT_EQ(got, "data: {\"ok\":true}\n");

  // Arm a read while server is silent, then signal canceler via cv (T3: no
  // sleep-based synchronization).
  ASSERT_EQ(HttpTryReadResponseBodyInternal(h, buf, sizeof(buf)),
            kHttpReadWouldBlock);
  std::mutex cancel_mu;
  std::condition_variable cancel_cv;
  bool armed = false;
  std::thread canceler([&]() {
    {
      std::unique_lock<std::mutex> lock(cancel_mu);
      cancel_cv.wait(lock, [&]() { return armed; });
    }
    HttpCancelRequestInternal(h);
  });

  auto t0 = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> lock(cancel_mu);
    armed = true;
  }
  cancel_cv.notify_one();

  ASSERT_TRUE(demux.WaitFor(h, kHttpEventResponseBodyAvailable, 3000));
  int32_t rc = HttpTryReadResponseBodyInternal(h, buf, sizeof(buf));
  canceler.join();

  auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
  EXPECT_EQ(rc, kHttpReadErrorOrCanceled);
  EXPECT_EQ(HttpGetErrorClassInternal(h), kHttpErrorCanceled);
  EXPECT_LT(elapsed_ms, 1000);

  // Assert the TCP socket actually closed from HttpCancelRequestInternal alone,
  // BEFORE HttpDestroyRequestInternal is called (T1).
  {
    std::unique_lock<std::mutex> lock(close_mu);
    EXPECT_TRUE(close_cv.wait_for(lock, std::chrono::seconds(3),
                                  [&]() { return server_observed_close; }))
        << "Server did not observe TCP socket closure after cancel";
  }

  HttpDestroyRequestInternal(h);
}

TEST(HttpTransportCurlTest, RedirectResponsesAreDeliveredNotFollowed) {
  BlockingEventDemux demux;
  demux.DrainStale();

  std::mutex mu;
  std::vector<std::string> seen_requests;
  LoopbackHttpServer server([&](const ParsedRequest& req, SocketFd fd) {
    {
      std::lock_guard<std::mutex> lock(mu);
      seen_requests.push_back(req.method + " " + req.target + " " + req.body);
    }
    // "/redirect/<status>" answers with that status and points at
    // "/target/<status>", which must never be requested.
    const std::string prefix = "/redirect/";
    if (req.target.rfind(prefix, 0) != 0) {
      SendAll(fd,
              "HTTP/1.1 200 OK\r\n"
              "Content-Length: 8\r\n"
              "Connection: close\r\n\r\nfollowed");
      return;
    }
    std::string status = req.target.substr(prefix.size());
    std::string body = "moved-" + status;
    SendAll(fd, "HTTP/1.1 " + status +
                    " Redirect\r\n"
                    "Location: /target/" +
                    status +
                    "\r\n"
                    "Content-Length: " +
                    std::to_string(body.size()) +
                    "\r\nConnection: close\r\n\r\n" + body);
  });

  std::vector<std::string> expected_requests;
  for (int status : {301, 302, 303, 307, 308}) {
    SCOPED_TRACE(status);
    const std::string code = std::to_string(status);
    int64_t h = HttpCreateRequestInternal(
        "GET", server.Url("/redirect/" + code).c_str(), "", "",
        kNoRequestContent);
    HttpStartRequestInternal(h);
    ASSERT_EQ(WaitHeaders(&demux, h), status);
    EXPECT_NE(HttpGetResponseHeadersInternal(h).find("Location\t/target/" +
                                                     code + "\n"),
              std::string::npos);
    std::string body;
    ASSERT_TRUE(ReadAllBody(&demux, h, &body));
    EXPECT_EQ(body, "moved-" + code);
    EXPECT_EQ(HttpGetErrorClassInternal(h), kHttpErrorNone);
    HttpDestroyRequestInternal(h);
    expected_requests.push_back("GET /redirect/" + code + " ");
  }

  // A request with a body gets the 3xx as its response too.
  const std::string upload = "not-replayed";
  int64_t h_post =
      HttpCreateRequestInternal("POST", server.Url("/redirect/307").c_str(), "",
                                "", static_cast<int64_t>(upload.size()));
  HttpStartRequestInternal(h_post);
  ASSERT_TRUE(WriteAllBody(&demux, h_post,
                           reinterpret_cast<const uint8_t*>(upload.data()),
                           upload.size()));
  ASSERT_EQ(WaitHeaders(&demux, h_post), 307);
  std::string post_body;
  ASSERT_TRUE(ReadAllBody(&demux, h_post, &post_body));
  EXPECT_EQ(post_body, "moved-307");
  EXPECT_EQ(HttpGetErrorClassInternal(h_post), kHttpErrorNone);
  HttpDestroyRequestInternal(h_post);
  expected_requests.push_back("POST /redirect/307 not-replayed");

  // Exactly one request per operation reached the server.
  std::lock_guard<std::mutex> lock(mu);
  EXPECT_EQ(seen_requests, expected_requests);
}

TEST(HttpTransportCurlTest, InvalidRequestsFailWithoutConnecting) {
  BlockingEventDemux demux;
  demux.DrainStale();

  std::atomic<int> connections{0};
  LoopbackHttpServer server(nullptr,
                            [&](SocketFd) { connections.fetch_add(1); });

  struct Case {
    const char* name;
    const char* method;
    std::string url;
    const char* headers;
    int64_t content_length;
  };
  const std::string port = std::to_string(server.port());
  const Case cases[] = {
      {"method with a space", "GE T", server.Url("/m1"), "", kNoRequestContent},
      {"method with CRLF", "GET\r\nX-Injected: 1", server.Url("/m2"), "",
       kNoRequestContent},
      {"header value with CR", "GET", server.Url("/h1"),
       "X-Test\tvalue\rInjected: 1\n", kNoRequestContent},
      {"header line without separator", "GET", server.Url("/h2"),
       "X-Test\tvalue\nmalformed_line\n", kNoRequestContent},
      {"header in colon form", "GET", server.Url("/h3"), "X-Test: value\n",
       kNoRequestContent},
      {"header name with a space", "GET", server.Url("/h4"),
       "Bad Name\tvalue\n", kNoRequestContent},
      {"content length below the sentinels", "POST", server.Url("/c1"), "", -3},
      {"GET with a request body", "GET", server.Url("/c2"), "", 4},
      {"scheme other than http(s)", "GET", "ftp://127.0.0.1:" + port + "/s1",
       "", kNoRequestContent},
      {"URL with whitespace", "GET", server.Url("/s2 x"), "",
       kNoRequestContent},
      {"URL rejected by libcurl", "GET", "http://127.0.0.1:99999/s3", "",
       kNoRequestContent},
      {"URL with userinfo", "GET", "http://user:pass@127.0.0.1:" + port + "/s4",
       "", kNoRequestContent},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.name);
    int64_t h = HttpCreateRequestInternal(c.method, c.url.c_str(), c.headers,
                                          "", c.content_length);
    HttpStartRequestInternal(h);
    EXPECT_EQ(WaitHeaders(&demux, h), -1);
    EXPECT_EQ(HttpGetErrorClassInternal(h), kHttpErrorInvalidRequest);
    EXPECT_FALSE(HttpGetErrorInternal(h).empty());
    HttpDestroyRequestInternal(h);
  }

  EXPECT_EQ(connections.load(), 0);
}

TEST(HttpTransportCurlTest, ProxyUrlReachesLibcurlUnchanged) {
  BlockingEventDemux demux;
  demux.DrainStale();

  std::atomic<int> direct_connections{0};
  LoopbackHttpServer server(nullptr,
                            [&](SocketFd) { direct_connections.fetch_add(1); });

  // libcurl understands SOCKS proxy URLs. Nothing listens on the proxy port,
  // so the transfer fails to connect instead of being rejected as invalid or
  // going to the server directly.
  const std::string proxy =
      "socks5://127.0.0.1:" + std::to_string(ClosedLoopbackPort());
  int64_t h = HttpCreateRequestInternal("GET", server.Url("/via-proxy").c_str(),
                                        "", proxy.c_str(), kNoRequestContent);
  HttpStartRequestInternal(h);
  EXPECT_EQ(WaitHeaders(&demux, h), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(h), kHttpErrorConnect);
  HttpDestroyRequestInternal(h);

  EXPECT_EQ(direct_connections.load(), 0);
}

TEST(HttpTransportCurlTest, ErrorClassesConnectAndTlsHandshake) {
  BlockingEventDemux demux;
  demux.DrainStale();

  // 1. Connect error against a closed loopback port.
  EnsureSocketSubsystemInitialized();
  SocketFd probe = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_NE(probe, kInvalidSocket);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  ASSERT_EQ(bind(probe, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  sockaddr_in bound{};
#if defined(_WIN32)
  int blen = sizeof(bound);
#else
  socklen_t blen = sizeof(bound);
#endif
  ASSERT_EQ(getsockname(probe, reinterpret_cast<sockaddr*>(&bound), &blen), 0);
  int closed_port = ntohs(bound.sin_port);
  CloseSocket(probe);

  std::string closed_url =
      "http://127.0.0.1:" + std::to_string(closed_port) + "/refused";
  int64_t h_conn = HttpCreateRequestInternal("GET", closed_url.c_str(), "", "",
                                             kNoRequestContent);
  HttpStartRequestInternal(h_conn);
  EXPECT_EQ(WaitHeaders(&demux, h_conn), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(h_conn), kHttpErrorConnect);
  HttpDestroyRequestInternal(h_conn);

  // 2. A TLS handshake rejected by the peer is a connect failure: no
  // certificate was verified.
  SocketFd tls_listen = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_NE(tls_listen, kInvalidSocket);
  int reuse = 1;
  setsockopt(tls_listen, SOL_SOCKET, SO_REUSEADDR,
             reinterpret_cast<const char*>(&reuse), sizeof(reuse));
  sockaddr_in taddr{};
  taddr.sin_family = AF_INET;
  taddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  taddr.sin_port = 0;
  ASSERT_EQ(bind(tls_listen, reinterpret_cast<sockaddr*>(&taddr), sizeof(taddr)),
            0);
  ASSERT_EQ(listen(tls_listen, 4), 0);
  sockaddr_in tbound{};
#if defined(_WIN32)
  int tblen = sizeof(tbound);
#else
  socklen_t tblen = sizeof(tbound);
#endif
  ASSERT_EQ(
      getsockname(tls_listen, reinterpret_cast<sockaddr*>(&tbound), &tblen), 0);
  int tls_port = ntohs(tbound.sin_port);

  std::atomic<bool> stop_tls_server{false};
  std::thread bad_tls_server([tls_listen, &stop_tls_server]() {
    while (!stop_tls_server.load(std::memory_order_acquire)) {
      if (!WaitForSocketReadable(tls_listen, 50)) {
        continue;
      }
      sockaddr_in cli{};
#if defined(_WIN32)
      int clen = sizeof(cli);
#else
      socklen_t clen = sizeof(cli);
#endif
      SocketFd c =
          accept(tls_listen, reinterpret_cast<sockaddr*>(&cli), &clen);
      if (c == kInvalidSocket) {
        break;
      }
      char buf[512];
      (void)recv(c, buf, sizeof(buf), 0);
      // Respond with a TLS 1.2 fatal handshake_failure alert.
      const char kTlsAlert[] = {0x15, 0x03, 0x03, 0x00, 0x02, 0x02, 0x28};
      SendAll(c, kTlsAlert, sizeof(kTlsAlert));
      ShutdownWrite(c);
      CloseSocket(c);
    }
    CloseSocket(tls_listen);
  });

  std::string https_url =
      "https://127.0.0.1:" + std::to_string(tls_port) + "/bad-tls";
  int64_t h_tls = HttpCreateRequestInternal("GET", https_url.c_str(), "", "",
                                            kNoRequestContent);
  HttpStartRequestInternal(h_tls);
  EXPECT_EQ(WaitHeaders(&demux, h_tls), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(h_tls), kHttpErrorConnect);
  HttpDestroyRequestInternal(h_tls);
  stop_tls_server.store(true, std::memory_order_release);
  bad_tls_server.join();

  // 3. A server that closes the connection during the TLS handshake.
  LoopbackHttpServer closing_server(nullptr, [](SocketFd fd) {
    // Wait for the ClientHello, then close without answering.
    char hello[4096];
    (void)recv(fd, hello, sizeof(hello), 0);
  });
  std::string closing_url =
      "https://127.0.0.1:" + std::to_string(closing_server.port()) +
      "/closed-in-handshake";
  int64_t h_closed = HttpCreateRequestInternal("GET", closing_url.c_str(), "",
                                               "", kNoRequestContent);
  HttpStartRequestInternal(h_closed);
  EXPECT_EQ(WaitHeaders(&demux, h_closed), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(h_closed), kHttpErrorConnect);
  HttpDestroyRequestInternal(h_closed);
}

TEST(HttpTransportCurlTest,
     StreamingChunkedUploadAndLargeDownloadBackpressure) {
  BlockingEventDemux demux;
  demux.DrainStale();

  constexpr size_t kUploadSize = 1024 * 1024;  // 1 MiB (> 256 KiB pipe)
  // Far more than the 2 MiB response buffer plus what the socket buffers of
  // both ends can hold, so the server cannot send it all to a stalled reader.
  constexpr size_t kDownloadSize = 64 * 1024 * 1024;
  // How long the server waits for socket space before reporting a stall.
  constexpr int kStallMs = 500;

  std::vector<uint8_t> expected_upload(kUploadSize);
  for (size_t i = 0; i < kUploadSize; ++i) {
    expected_upload[i] = static_cast<uint8_t>((i * 31 + 7) & 0xFF);
  }

  std::mutex upload_mu;
  std::string server_received_upload;
  std::mutex dl_mu;
  std::condition_variable dl_cv;
  bool dl_stalled = false;
  size_t dl_sent_at_stall = 0;
  bool dl_finished = false;
  LoopbackHttpServer server([&](const ParsedRequest& req, SocketFd fd) {
    if (req.target == "/upload") {
      {
        std::lock_guard<std::mutex> lock(upload_mu);
        server_received_upload = req.body;
      }
      SendAll(fd,
              "HTTP/1.1 200 OK\r\n"
              "Content-Length: 2\r\n"
              "Connection: close\r\n\r\nok");
    } else if (req.target == "/download") {
      SendAll(fd,
              "HTTP/1.1 200 OK\r\n"
              "Content-Length: " +
                  std::to_string(kDownloadSize) +
                  "\r\nConnection: close\r\n\r\n");
      // Send without blocking so the server can tell when the client stopped
      // taking bytes.
      SetNonBlocking(fd);
      std::vector<char> block(64 * 1024);
      size_t sent = 0;
      int stalls = 0;
      while (sent < kDownloadSize) {
        size_t block_len = (std::min)(block.size(), kDownloadSize - sent);
        for (size_t i = 0; i < block_len; ++i) {
          block[i] = static_cast<char>(PatternByte(sent + i));
        }
        size_t block_sent = 0;
        while (block_sent < block_len) {
          if (!WaitForSocketWritable(fd, kStallMs)) {
            {
              std::lock_guard<std::mutex> lock(dl_mu);
              if (!dl_stalled) {
                dl_stalled = true;
                dl_sent_at_stall = sent + block_sent;
              }
            }
            dl_cv.notify_all();
            // Give up after 30 s without progress so a broken client cannot
            // hang the test.
            if (++stalls >= 30000 / kStallMs) {
              return;
            }
            continue;
          }
          stalls = 0;
          int n =
              SendSome(fd, block.data() + block_sent, block_len - block_sent);
          if (n < 0) {
            return;
          }
          block_sent += static_cast<size_t>(n);
        }
        sent += block_len;
      }
      {
        std::lock_guard<std::mutex> lock(dl_mu);
        dl_finished = true;
      }
      dl_cv.notify_all();
    }
  });

  // 1. Unknown-length chunked streaming upload.
  int64_t h_up = HttpCreateRequestInternal(
      "PUT", server.Url("/upload").c_str(),
      "Content-Type\tapplication/octet-stream\n", "", kChunkedRequestContent);
  HttpStartRequestInternal(h_up);
  ASSERT_TRUE(
      WriteAllBody(&demux, h_up, expected_upload.data(), expected_upload.size()));
  ASSERT_EQ(WaitHeaders(&demux, h_up), 200);
  std::string up_resp;
  ASSERT_TRUE(ReadAllBody(&demux, h_up, &up_resp));
  EXPECT_EQ(up_resp, "ok");
  {
    std::lock_guard<std::mutex> lock(upload_mu);
    ASSERT_EQ(server_received_upload.size(), expected_upload.size());
    EXPECT_EQ(std::memcmp(server_received_upload.data(), expected_upload.data(),
                          expected_upload.size()),
              0);
  }
  HttpDestroyRequestInternal(h_up);

  // 2. Download far larger than kMaxResponseBufferBytes with a reader that
  // does not read. The transport must stop taking bytes from the socket once
  // its buffer is full, which the server observes as being unable to send the
  // rest of the body.
  int64_t h_dl = HttpCreateRequestInternal(
      "GET", server.Url("/download").c_str(), "", "", kNoRequestContent);
  HttpStartRequestInternal(h_dl);
  ASSERT_EQ(WaitHeaders(&demux, h_dl), 200);
  {
    std::unique_lock<std::mutex> lock(dl_mu);
    ASSERT_TRUE(dl_cv.wait_for(lock, std::chrono::seconds(30),
                               [&]() { return dl_stalled || dl_finished; }));
    EXPECT_FALSE(dl_finished)
        << "The server sent the whole body although nothing was read";
    EXPECT_TRUE(dl_stalled);
    EXPECT_LT(dl_sent_at_stall, kDownloadSize);
  }

  auto dl_op = FindOperation(h_dl);
  ASSERT_NE(dl_op, nullptr);
  auto buffered_bytes = [&dl_op]() {
    std::lock_guard<std::mutex> lock(dl_op->mutex);
    return dl_op->resp_buffered_bytes;
  };
  // The bound is checked before each libcurl write callback, so at most one
  // callback's worth of bytes (CURLOPT_BUFFERSIZE, 256 KiB) lands above it.
  constexpr size_t kBufferedLimit = kMaxResponseBufferBytes + 256 * 1024;
  EXPECT_LE(buffered_bytes(), kBufferedLimit);

  // Reading resumes the transfer and the whole body arrives intact.
  std::vector<char> dl_buf(64 * 1024);
  size_t dl_received = 0;
  size_t dl_mismatches = 0;
  size_t dl_max_buffered = 0;
  while (true) {
    dl_max_buffered = (std::max)(dl_max_buffered, buffered_bytes());
    int32_t n = HttpTryReadResponseBodyInternal(
        h_dl, dl_buf.data(), static_cast<int32_t>(dl_buf.size()));
    if (n > 0) {
      for (int32_t i = 0; i < n; ++i) {
        if (static_cast<uint8_t>(dl_buf[i]) != PatternByte(dl_received + i)) {
          ++dl_mismatches;
        }
      }
      dl_received += static_cast<size_t>(n);
      continue;
    }
    if (n == 0) {
      break;
    }
    ASSERT_EQ(n, kHttpReadWouldBlock);
    ASSERT_TRUE(demux.WaitFor(h_dl, kHttpEventResponseBodyAvailable, 15000));
  }
  EXPECT_EQ(dl_received, kDownloadSize);
  EXPECT_EQ(dl_mismatches, 0u);
  EXPECT_LE(dl_max_buffered, kBufferedLimit);
  {
    std::unique_lock<std::mutex> lock(dl_mu);
    EXPECT_TRUE(dl_cv.wait_for(lock, std::chrono::seconds(5),
                               [&]() { return dl_finished; }));
  }
  HttpDestroyRequestInternal(h_dl);
}

TEST(HttpTransportCurlTest, ConcurrentMixedTransfers) {
  BlockingEventDemux demux;
  demux.DrainStale();

  LoopbackHttpServer server([](const ParsedRequest& req, SocketFd fd) {
    if (req.target.rfind("/echo/", 0) == 0) {
      std::string payload(64 * 1024, req.target.back());
      SendAll(fd,
              "HTTP/1.1 200 OK\r\n"
              "Content-Length: " +
                  std::to_string(payload.size()) +
                  "\r\nConnection: close\r\n\r\n" + payload);
    } else if (req.target.rfind("/sse/", 0) == 0) {
      SendAll(fd,
              "HTTP/1.1 200 OK\r\n"
              "Content-Type: text/event-stream\r\n"
              "Transfer-Encoding: chunked\r\n"
              "Connection: close\r\n\r\n");
      for (int i = 0; i < 4; ++i) {
        std::string evt =
            "data: " + req.target + "#" + std::to_string(i) + "\n\n";
        char hex[32];
        std::snprintf(hex, sizeof(hex), "%zx\r\n", evt.size());
        SendAll(fd, hex);
        SendAll(fd, evt);
        SendAll(fd, "\r\n");
      }
      SendAll(fd, "0\r\n\r\n");
    }
  });

  constexpr int kOps = 6;
  std::vector<int64_t> handles;
  handles.reserve(kOps);
  for (int i = 0; i < 3; ++i) {
    char tag = static_cast<char>('A' + i);
    std::string url = server.Url(std::string("/echo/") + tag);
    int64_t h = HttpCreateRequestInternal("GET", url.c_str(), "", "",
                                          kNoRequestContent);
    HttpStartRequestInternal(h);
    handles.push_back(h);
  }
  for (int i = 0; i < 3; ++i) {
    std::string url = server.Url("/sse/" + std::to_string(i));
    int64_t h = HttpCreateRequestInternal("GET", url.c_str(),
                                          "Accept\ttext/event-stream\n", "",
                                          kNoRequestContent);
    HttpStartRequestInternal(h);
    handles.push_back(h);
  }

  for (int i = 0; i < 3; ++i) {
    ASSERT_EQ(WaitHeaders(&demux, handles[i]), 200);
    std::string body;
    ASSERT_TRUE(ReadAllBody(&demux, handles[i], &body));
    EXPECT_EQ(body.size(), 64u * 1024u);
    EXPECT_EQ(body.front(), static_cast<char>('A' + i));
    EXPECT_EQ(body.back(), static_cast<char>('A' + i));
    HttpDestroyRequestInternal(handles[i]);
  }
  for (int i = 3; i < 6; ++i) {
    ASSERT_EQ(WaitHeaders(&demux, handles[i]), 200);
    std::string body;
    ASSERT_TRUE(ReadAllBody(&demux, handles[i], &body));
    std::string expected_last =
        "data: /sse/" + std::to_string(i - 3) + "#3\n\n";
    EXPECT_NE(body.find(expected_last), std::string::npos);
    HttpDestroyRequestInternal(handles[i]);
  }
}

TEST(HttpTransportCurlTest, EarlyServerResponseEndsLargeUploadWithoutError) {
  BlockingEventDemux demux;
  demux.DrainStale();

  constexpr size_t kUploadSize = 2 * 1024 * 1024;
  constexpr size_t kSentBeforeReject = 512 * 1024;
  constexpr int kIterations = 50;

  // The server answers 413 once the request head and the first
  // kSentBeforeReject body bytes arrived, so the client is in the middle of
  // its upload. It then keeps the socket open until the client closes it, so
  // the response is never lost to a reset caused by unread request bytes. Every
  // other response carries `Connection: close`, which changes how libcurl
  // winds the upload down.
  std::atomic<int> connections{0};
  LoopbackHttpServer server(nullptr, [&](SocketFd fd) {
    int index = connections.fetch_add(1);
    if (!ReadRequestHeadAndBody(fd, kSentBeforeReject)) {
      ADD_FAILURE() << "Connection closed before the request arrived";
      return;
    }
    std::string response =
        "HTTP/1.1 413 Payload Too Large\r\n"
        "Content-Length: 9\r\n";
    if (index % 2 == 1) {
      response += "Connection: close\r\n";
    }
    response += "\r\ntoo large";
    SendAll(fd, response);
    EXPECT_TRUE(WaitForPeerClose(fd, 5000));
  });

  std::vector<uint8_t> payload(kUploadSize, 0x42);
  for (int i = 0; i < kIterations; ++i) {
    SCOPED_TRACE(i);
    int64_t h = HttpCreateRequestInternal(
        "PUT", server.Url("/early-reject/" + std::to_string(i)).c_str(),
        "Content-Type\tapplication/octet-stream\n", "",
        static_cast<int64_t>(kUploadSize));
    HttpStartRequestInternal(h);

    // The server responds only after it received these bytes, so the
    // transport accepts all of them.
    ASSERT_EQ(WriteBody(&demux, h, payload.data(), kSentBeforeReject), 0);
    ASSERT_EQ(WaitHeaders(&demux, h), 413);

    // The rest of the body is turned away without failing the operation.
    EXPECT_EQ(WriteBody(&demux, h, payload.data() + kSentBeforeReject,
                        kUploadSize - kSentBeforeReject),
              kHttpWriteClosed);
    std::string body;
    ASSERT_TRUE(ReadAllBody(&demux, h, &body));
    EXPECT_EQ(body, "too large");
    EXPECT_EQ(HttpGetErrorClassInternal(h), kHttpErrorNone);
    EXPECT_TRUE(HttpGetErrorInternal(h).empty());
    auto op = FindOperation(h);
    ASSERT_NE(op, nullptr);
    EXPECT_FALSE(op->IsCanceled());
    HttpDestroyRequestInternal(h);
  }

  EXPECT_EQ(connections.load(), kIterations);
}

TEST(HttpTransportCurlTest, EarlyErrorResponseStopsUploadBeforeBodyCompletes) {
  BlockingEventDemux demux;
  demux.DrainStale();

  constexpr size_t kUploadSize = 3 * 1024 * 1024;
  constexpr size_t kSentBeforeReject = 300 * 1024;

  // The server sends the status line and headers of a 429, then holds the
  // response body back until the client's writer has been turned away.
  std::mutex mu;
  std::condition_variable cv;
  bool writer_stopped = false;
  LoopbackHttpServer server(nullptr, [&](SocketFd fd) {
    if (!ReadRequestHeadAndBody(fd, kSentBeforeReject)) {
      ADD_FAILURE() << "Connection closed before the request arrived";
      return;
    }
    SendAll(fd,
            "HTTP/1.1 429 Too Many Requests\r\n"
            "Content-Length: 11\r\n"
            "\r\n");
    {
      std::unique_lock<std::mutex> lock(mu);
      EXPECT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                              [&]() { return writer_stopped; }));
    }
    SendAll(fd, "retry later");
    EXPECT_TRUE(WaitForPeerClose(fd, 5000));
  });

  std::vector<uint8_t> payload(kUploadSize, 0x37);
  int64_t h =
      HttpCreateRequestInternal("POST", server.Url("/early-429").c_str(),
                                "Content-Type\tapplication/octet-stream\n", "",
                                static_cast<int64_t>(kUploadSize));
  HttpStartRequestInternal(h);
  ASSERT_EQ(WriteBody(&demux, h, payload.data(), kSentBeforeReject), 0);
  ASSERT_EQ(WaitHeaders(&demux, h), 429);

  // The writer is turned away while the response body is still outstanding.
  EXPECT_EQ(WriteBody(&demux, h, payload.data() + kSentBeforeReject,
                      kUploadSize - kSentBeforeReject),
            kHttpWriteClosed);
  char probe[32];
  EXPECT_EQ(HttpTryReadResponseBodyInternal(h, probe, sizeof(probe)),
            kHttpReadWouldBlock);
  {
    std::lock_guard<std::mutex> lock(mu);
    writer_stopped = true;
  }
  cv.notify_all();

  std::string body;
  ASSERT_TRUE(ReadAllBody(&demux, h, &body));
  EXPECT_EQ(body, "retry later");
  EXPECT_EQ(HttpGetErrorClassInternal(h), kHttpErrorNone);
  HttpDestroyRequestInternal(h);
}

TEST(HttpTransportCurlTest, WriteAfterResponseCompleteAndAfterCancel) {
  BlockingEventDemux demux;
  demux.DrainStale();

  // 1. After the response completed, a write reports the closed write side.
  LoopbackHttpServer server([](const ParsedRequest& req, SocketFd fd) {
    EXPECT_EQ(req.body, "ping");
    SendAll(fd,
            "HTTP/1.1 200 OK\r\n"
            "Content-Length: 4\r\n"
            "Connection: close\r\n\r\npong");
  });
  const std::string request_body = "ping";
  int64_t h_done =
      HttpCreateRequestInternal("POST", server.Url("/done").c_str(), "", "",
                                static_cast<int64_t>(request_body.size()));
  HttpStartRequestInternal(h_done);
  ASSERT_TRUE(WriteAllBody(
      &demux, h_done, reinterpret_cast<const uint8_t*>(request_body.data()),
      request_body.size()));
  ASSERT_EQ(WaitHeaders(&demux, h_done), 200);
  std::string response_body;
  ASSERT_TRUE(ReadAllBody(&demux, h_done, &response_body));
  EXPECT_EQ(response_body, "pong");

  uint8_t late[8] = {};
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(h_done, late, sizeof(late)),
            kHttpWriteClosed);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(h_done, late, 0), kHttpWriteClosed);
  HttpFinishRequestBodyInternal(h_done);
  EXPECT_EQ(HttpGetErrorClassInternal(h_done), kHttpErrorNone);
  HttpDestroyRequestInternal(h_done);

  // 2. After cancellation of a transfer in flight, a write reports an error.
  std::mutex connect_mu;
  std::condition_variable connect_cv;
  bool server_connected = false;
  LoopbackHttpServer hanging_server(nullptr, [&](SocketFd fd) {
    {
      std::lock_guard<std::mutex> lock(connect_mu);
      server_connected = true;
    }
    connect_cv.notify_all();
    // Never respond; hold the connection until the client drops it.
    (void)WaitForPeerClose(fd, 5000);
  });
  int64_t h_cancel =
      HttpCreateRequestInternal("POST", hanging_server.Url("/cancel").c_str(),
                                "", "", kChunkedRequestContent);
  HttpStartRequestInternal(h_cancel);
  uint8_t early[16] = {};
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(h_cancel, early, sizeof(early)),
            static_cast<int32_t>(sizeof(early)));
  {
    std::unique_lock<std::mutex> lock(connect_mu);
    ASSERT_TRUE(connect_cv.wait_for(lock, std::chrono::seconds(5),
                                    [&]() { return server_connected; }));
  }
  HttpCancelRequestInternal(h_cancel);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(h_cancel, early, sizeof(early)),
            -1);
  EXPECT_EQ(HttpTryWriteRequestBodyInternal(h_cancel, early, 0), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(h_cancel), kHttpErrorCanceled);
  HttpDestroyRequestInternal(h_cancel);
}

TEST(HttpTransportCurlTest, FileBodyUploadFullAndSubrangeAndEarlyError) {
  BlockingEventDemux demux;
  demux.DrainStale();

  constexpr size_t kFileSize = 1536 * 1024;  // 1.5 MiB
  std::string temp_path =
      testing::TempDir() + "firebase_http_curl_file_upload_test.bin";
  std::vector<uint8_t> expected(kFileSize);
  for (size_t i = 0; i < kFileSize; ++i) {
    expected[i] = PatternByte(i);
  }
  {
    std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(expected.data()),
              static_cast<std::streamsize>(expected.size()));
    ASSERT_TRUE(out.good());
  }
  struct Cleanup {
    std::string path;
    ~Cleanup() { std::remove(path.c_str()); }
  } cleanup{temp_path};

  // 1. Full file upload + subrange upload verified byte-for-byte.
  std::mutex rx_mu;
  std::vector<uint8_t> last_received;
  LoopbackHttpServer server([&](const ParsedRequest& req, SocketFd fd) {
    {
      std::lock_guard<std::mutex> lock(rx_mu);
      last_received.assign(req.body.begin(), req.body.end());
    }
    SendAll(fd,
            "HTTP/1.1 200 OK\r\n"
            "Content-Length: 2\r\n"
            "Connection: close\r\n\r\nok");
  });

  int64_t h_full = HttpCreateRequestInternal(
      "POST", server.Url("/upload-full").c_str(),
      "Content-Type\tapplication/octet-stream\n", "",
      static_cast<int64_t>(kFileSize));
  ASSERT_EQ(HttpSetRequestBodyFileInternal(h_full, temp_path.c_str(), 0,
                                           static_cast<int64_t>(kFileSize)),
            1);
  HttpStartRequestInternal(h_full);
  ASSERT_EQ(WaitHeaders(&demux, h_full), 200);
  std::string body;
  ASSERT_TRUE(ReadAllBody(&demux, h_full, &body));
  EXPECT_EQ(body, "ok");
  EXPECT_EQ(HttpGetUploadBytesSentInternal(h_full),
            static_cast<int64_t>(kFileSize));
  {
    std::lock_guard<std::mutex> lock(rx_mu);
    EXPECT_EQ(last_received, expected);
  }
  HttpDestroyRequestInternal(h_full);

  // 2. Subrange resumed upload [offset, offset + length).
  constexpr size_t kOffset = 12345;
  constexpr size_t kSliceLen = 300 * 1024;
  int64_t h_slice = HttpCreateRequestInternal(
      "POST", server.Url("/upload-slice").c_str(),
      "Content-Type\tapplication/octet-stream\n", "",
      static_cast<int64_t>(kSliceLen));
  ASSERT_EQ(HttpSetRequestBodyFileInternal(
                h_slice, temp_path.c_str(), static_cast<int64_t>(kOffset),
                static_cast<int64_t>(kSliceLen)),
            1);
  HttpStartRequestInternal(h_slice);
  ASSERT_EQ(WaitHeaders(&demux, h_slice), 200);
  body.clear();
  ASSERT_TRUE(ReadAllBody(&demux, h_slice, &body));
  EXPECT_EQ(body, "ok");
  EXPECT_EQ(HttpGetUploadBytesSentInternal(h_slice),
            static_cast<int64_t>(kSliceLen));
  {
    std::lock_guard<std::mutex> lock(rx_mu);
    ASSERT_EQ(last_received.size(), kSliceLen);
    EXPECT_TRUE(std::equal(last_received.begin(), last_received.end(),
                           expected.begin() + kOffset));
  }
  HttpDestroyRequestInternal(h_slice);

  // 3. Early 413 response while streaming from file delivers error cleanly.
  LoopbackHttpServer reject_server(nullptr, [&](SocketFd fd) {
    if (!ReadRequestHeadAndBody(fd, 128 * 1024)) {
      ADD_FAILURE() << "Connection closed before initial file bytes arrived";
      return;
    }
    SendAll(fd,
            "HTTP/1.1 413 Payload Too Large\r\n"
            "Content-Length: 9\r\n"
            "Connection: close\r\n\r\ntoo large");
    EXPECT_TRUE(WaitForPeerClose(fd, 5000));
  });
  int64_t h_reject = HttpCreateRequestInternal(
      "POST", reject_server.Url("/reject-file").c_str(),
      "Content-Type\tapplication/octet-stream\n", "",
      static_cast<int64_t>(kFileSize));
  ASSERT_EQ(HttpSetRequestBodyFileInternal(h_reject, temp_path.c_str(), 0,
                                           static_cast<int64_t>(kFileSize)),
            1);
  HttpStartRequestInternal(h_reject);
  ASSERT_EQ(WaitHeaders(&demux, h_reject), 413);
  body.clear();
  ASSERT_TRUE(ReadAllBody(&demux, h_reject, &body));
  EXPECT_EQ(body, "too large");
  EXPECT_EQ(HttpGetErrorClassInternal(h_reject), kHttpErrorNone);
  HttpDestroyRequestInternal(h_reject);

  // 4. Truncated file reports our file_read_error message (not libcurl's
  //    generic "operation aborted by callback").
  std::string trunc_path =
      testing::TempDir() + "firebase_http_curl_trunc_test.bin";
  {
    std::ofstream out(trunc_path, std::ios::binary | std::ios::trunc);
    std::string data(512 * 1024, 'T');
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    ASSERT_TRUE(out.good());
  }
  struct TruncCleanup {
    std::string path;
    ~TruncCleanup() { std::remove(path.c_str()); }
  } trunc_cleanup{trunc_path};
  int64_t h_trunc = HttpCreateRequestInternal(
      "POST", server.Url("/upload-trunc").c_str(),
      "Content-Type\tapplication/octet-stream\n", "", 512 * 1024);
  ASSERT_EQ(HttpSetRequestBodyFileInternal(h_trunc, trunc_path.c_str(), 0,
                                           512 * 1024),
            1);
  // Truncate the file before starting so OnCurlRead hits premature EOF.
  {
    std::ofstream out(trunc_path, std::ios::binary | std::ios::trunc);
    std::string short_data(64, 'S');
    out.write(short_data.data(), static_cast<std::streamsize>(short_data.size()));
    ASSERT_TRUE(out.good());
  }
  HttpStartRequestInternal(h_trunc);
  EXPECT_EQ(WaitHeaders(&demux, h_trunc), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(h_trunc), kHttpErrorOther);
  EXPECT_NE(HttpGetErrorInternal(h_trunc).find("Upload file ended unexpectedly"),
            std::string::npos);
  HttpDestroyRequestInternal(h_trunc);

  // 5. Missing file at Start fails cleanly in BuildTransfer.
  std::string vanished_path =
      testing::TempDir() + "firebase_http_curl_vanished_test.bin";
  {
    std::ofstream out(vanished_path, std::ios::binary | std::ios::trunc);
    out.write("1234", 4);
    ASSERT_TRUE(out.good());
  }
  int64_t h_vanished = HttpCreateRequestInternal(
      "POST", server.Url("/upload-vanished").c_str(), "", "", 4);
  ASSERT_EQ(
      HttpSetRequestBodyFileInternal(h_vanished, vanished_path.c_str(), 0, 4),
      1);
  std::remove(vanished_path.c_str());
  HttpStartRequestInternal(h_vanished);
  EXPECT_EQ(WaitHeaders(&demux, h_vanished), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(h_vanished), kHttpErrorOther);
  EXPECT_NE(HttpGetErrorInternal(h_vanished).find("Failed to open or seek"),
            std::string::npos);
  HttpDestroyRequestInternal(h_vanished);

  // 6. Mid-upload cancellation of a file upload aborts promptly.
  std::mutex cancel_mu;
  std::condition_variable cancel_cv;
  bool cancel_connected = false;
  LoopbackHttpServer slow_server(nullptr, [&](SocketFd fd) {
    {
      std::lock_guard<std::mutex> lock(cancel_mu);
      cancel_connected = true;
    }
    cancel_cv.notify_all();
    (void)WaitForPeerClose(fd, 5000);
  });
  int64_t h_cancel = HttpCreateRequestInternal(
      "POST", slow_server.Url("/upload-cancel").c_str(),
      "Content-Type\tapplication/octet-stream\n", "",
      static_cast<int64_t>(kFileSize));
  ASSERT_EQ(HttpSetRequestBodyFileInternal(h_cancel, temp_path.c_str(), 0,
                                           static_cast<int64_t>(kFileSize)),
            1);
  HttpStartRequestInternal(h_cancel);
  {
    std::unique_lock<std::mutex> lock(cancel_mu);
    ASSERT_TRUE(cancel_cv.wait_for(lock, std::chrono::seconds(5),
                                   [&]() { return cancel_connected; }));
  }
  HttpCancelRequestInternal(h_cancel);
  EXPECT_EQ(WaitHeaders(&demux, h_cancel), -1);
  EXPECT_EQ(HttpGetErrorClassInternal(h_cancel), kHttpErrorCanceled);
  HttpDestroyRequestInternal(h_cancel);
}

}  // namespace
}  // namespace http
}  // namespace firebase
