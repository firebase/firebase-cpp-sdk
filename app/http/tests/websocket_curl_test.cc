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

// Tests of the libcurl WebSocket backend against a small RFC 6455 server on
// the loopback interface.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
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

#include "app/http/websocket.h"
#include "app/src/base64.h"
#include "gtest/gtest.h"

namespace firebase {
namespace http {
namespace {

// ---- Sockets ---------------------------------------------------------------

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
#if defined(_WIN32)
  closesocket(fd);
#else
  close(fd);
#endif
}

bool WaitForSocket(SocketFd fd, bool for_write, int timeout_ms) {
  fd_set fds;
  FD_ZERO(&fds);
  FD_SET(fd, &fds);
  timeval tv{};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
#if defined(_WIN32)
  int nfds = 0;
#else
  int nfds = fd + 1;
#endif
  return select(nfds, for_write ? nullptr : &fds, for_write ? &fds : nullptr,
                nullptr, &tv) > 0;
}

void SetNonBlocking(SocketFd fd) {
#if defined(_WIN32)
  u_long enabled = 1;
  ioctlsocket(fd, FIONBIO, &enabled);
#else
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
#endif
}

#if !defined(_WIN32) && defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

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
  ssize_t n = send(fd, data, len, kSendFlags);
  if (n < 0) {
    return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
  }
  return static_cast<int>(n);
#endif
}

bool SendAll(SocketFd fd, std::string_view bytes) {
  size_t sent = 0;
  while (sent < bytes.size()) {
#if defined(_WIN32)
    int n =
        send(fd, bytes.data() + sent, static_cast<int>(bytes.size() - sent), 0);
#else
    ssize_t n = send(fd, bytes.data() + sent, bytes.size() - sent, kSendFlags);
#endif
    if (n <= 0) {
      return false;
    }
    sent += static_cast<size_t>(n);
  }
  return true;
}

// Returns a loopback port that nothing listens on.
int ClosedLoopbackPort() {
  EnsureSocketSubsystemInitialized();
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

// ---- RFC 6455 server side --------------------------------------------------

std::string Sha1(std::string_view input) {
  uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u,
                   0xC3D2E1F0u};
  std::string message(input);
  const uint64_t bit_length = static_cast<uint64_t>(message.size()) * 8;
  message.push_back('\x80');
  while (message.size() % 64 != 56) {
    message.push_back('\0');
  }
  for (int shift = 56; shift >= 0; shift -= 8) {
    message.push_back(static_cast<char>((bit_length >> shift) & 0xFF));
  }
  auto rotl = [](uint32_t value, int bits) {
    return (value << bits) | (value >> (32 - bits));
  };
  for (size_t block = 0; block < message.size(); block += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
      const auto* p =
          reinterpret_cast<const uint8_t*>(message.data()) + block + i * 4;
      w[i] = (static_cast<uint32_t>(p[0]) << 24) |
             (static_cast<uint32_t>(p[1]) << 16) |
             (static_cast<uint32_t>(p[2]) << 8) | p[3];
    }
    for (int i = 16; i < 80; ++i) {
      w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      uint32_t f = 0;
      uint32_t k = 0;
      if (i < 20) {
        f = (b & c) | (~b & d);
        k = 0x5A827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCu;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6u;
      }
      uint32_t next = rotl(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rotl(b, 30);
      b = a;
      a = next;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }
  std::string digest;
  for (uint32_t word : h) {
    for (int shift = 24; shift >= 0; shift -= 8) {
      digest.push_back(static_cast<char>((word >> shift) & 0xFF));
    }
  }
  return digest;
}

// The Sec-WebSocket-Accept value for a Sec-WebSocket-Key.
std::string AcceptKey(std::string_view key) {
  std::string accept;
  firebase::internal::Base64EncodeWithPadding(
      Sha1(std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"), &accept);
  return accept;
}

constexpr uint8_t kOpContinuation = 0x0;
constexpr uint8_t kOpText = 0x1;
constexpr uint8_t kOpBinary = 0x2;
constexpr uint8_t kOpClose = 0x8;
constexpr uint8_t kOpPing = 0x9;
constexpr uint8_t kOpPong = 0xA;

struct Frame {
  uint8_t opcode = 0;
  bool fin = true;
  bool masked = false;
  std::string payload;

  // Status code and reason of a Close frame.
  int CloseCode() const {
    if (payload.size() < 2) {
      return 0;
    }
    return (static_cast<uint8_t>(payload[0]) << 8) |
           static_cast<uint8_t>(payload[1]);
  }
  std::string CloseReason() const {
    return payload.size() > 2 ? payload.substr(2) : std::string();
  }
};

// Header of an unmasked (server to client) frame.
std::string FrameHeader(uint8_t opcode, uint64_t payload_length, bool fin) {
  std::string header;
  header.push_back(static_cast<char>((fin ? 0x80 : 0x00) | opcode));
  if (payload_length < 126) {
    header.push_back(static_cast<char>(payload_length));
  } else if (payload_length <= 0xFFFF) {
    header.push_back(126);
    header.push_back(static_cast<char>((payload_length >> 8) & 0xFF));
    header.push_back(static_cast<char>(payload_length & 0xFF));
  } else {
    header.push_back(127);
    for (int shift = 56; shift >= 0; shift -= 8) {
      header.push_back(static_cast<char>((payload_length >> shift) & 0xFF));
    }
  }
  return header;
}

std::string ClosePayload(int code, std::string_view reason) {
  std::string payload;
  payload.push_back(static_cast<char>((code >> 8) & 0xFF));
  payload.push_back(static_cast<char>(code & 0xFF));
  payload.append(reason);
  return payload;
}

// The server end of one accepted connection.
class ServerConnection {
 public:
  explicit ServerConnection(SocketFd fd) : fd_(fd) {}

  SocketFd fd() const { return fd_; }
  const std::string& request_line() const { return request_line_; }

  std::string Header(std::string_view name) const {
    for (const auto& kv : headers_) {
      if (AsciiEqualsIgnoreCase(kv.first, name)) {
        return kv.second;
      }
    }
    return {};
  }

  // Reads the opening request up to the blank line.
  bool ReadRequest() {
    std::string head;
    while (head.find("\r\n\r\n") == std::string::npos) {
      char byte = 0;
      if (!ReadExact(&byte, 1)) {
        return false;
      }
      head.push_back(byte);
    }
    size_t pos = head.find("\r\n");
    request_line_ = head.substr(0, pos);
    pos += 2;
    while (pos < head.size()) {
      size_t end = head.find("\r\n", pos);
      std::string_view line = std::string_view(head).substr(pos, end - pos);
      pos = end + 2;
      size_t colon = line.find(':');
      if (colon != std::string_view::npos) {
        headers_.emplace_back(
            std::string(TrimAsciiWhitespace(line.substr(0, colon))),
            std::string(TrimAsciiWhitespace(line.substr(colon + 1))));
      }
    }
    return true;
  }

  // Answers the request read by `ReadRequest` with 101 Switching Protocols.
  bool Accept(std::string_view subprotocol = {}) {
    std::string response =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " +
        AcceptKey(Header("Sec-WebSocket-Key")) + "\r\n";
    if (!subprotocol.empty()) {
      response +=
          "Sec-WebSocket-Protocol: " + std::string(subprotocol) + "\r\n";
    }
    response += "\r\n";
    return SendAll(fd_, response);
  }

  bool ReadRequestAndAccept() { return ReadRequest() && Accept(); }

  bool SendFrame(uint8_t opcode, std::string_view payload, bool fin = true) {
    return SendAll(
        fd_, FrameHeader(opcode, payload.size(), fin) + std::string(payload));
  }

  bool SendClose(int code, std::string_view reason) {
    return SendFrame(kOpClose, ClosePayload(code, reason));
  }

  // Reads one frame from the client. Returns nullopt when the connection
  // ended or nothing arrived in time.
  std::optional<Frame> ReadFrame(int timeout_ms = 5000) {
    uint8_t head[2];
    if (!ReadExact(reinterpret_cast<char*>(head), 2, timeout_ms)) {
      return std::nullopt;
    }
    Frame frame;
    frame.fin = (head[0] & 0x80) != 0;
    frame.opcode = head[0] & 0x0F;
    frame.masked = (head[1] & 0x80) != 0;
    uint64_t length = head[1] & 0x7F;
    if (length >= 126) {
      uint8_t extended[8];
      size_t extended_size = length == 126 ? 2 : 8;
      if (!ReadExact(reinterpret_cast<char*>(extended), extended_size,
                     timeout_ms)) {
        return std::nullopt;
      }
      length = 0;
      for (size_t i = 0; i < extended_size; ++i) {
        length = (length << 8) | extended[i];
      }
    }
    uint8_t mask[4] = {};
    if (frame.masked &&
        !ReadExact(reinterpret_cast<char*>(mask), 4, timeout_ms)) {
      return std::nullopt;
    }
    frame.payload.resize(static_cast<size_t>(length));
    if (length > 0 &&
        !ReadExact(frame.payload.data(), frame.payload.size(), timeout_ms)) {
      return std::nullopt;
    }
    if (frame.masked) {
      for (size_t i = 0; i < frame.payload.size(); ++i) {
        frame.payload[i] = static_cast<char>(
            static_cast<uint8_t>(frame.payload[i]) ^ mask[i % 4]);
      }
    }
    return frame;
  }

  // Discards input until the client closes the connection.
  bool WaitForPeerClose(int timeout_ms) {
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeout_ms);
    char drain[4096];
    while (true) {
      auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      if (remaining.count() <= 0 ||
          !WaitForSocket(fd_, /*for_write=*/false,
                         static_cast<int>(remaining.count()))) {
        return false;
      }
      auto n = recv(fd_, drain, sizeof(drain), 0);
      if (n == 0) {
        return true;
      }
      if (n < 0) {
#if defined(_WIN32)
        if (WSAGetLastError() == WSAEWOULDBLOCK) continue;
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
#endif
        return true;  // Reset by the client.
      }
    }
  }

 private:
  bool ReadExact(char* dest, size_t size, int timeout_ms = 5000) {
    size_t got = 0;
    while (got < size) {
      if (!WaitForSocket(fd_, /*for_write=*/false, timeout_ms)) {
        return false;
      }
#if defined(_WIN32)
      int n = recv(fd_, dest + got, static_cast<int>(size - got), 0);
#else
      ssize_t n = recv(fd_, dest + got, size - got, 0);
#endif
      if (n <= 0) {
        return false;
      }
      got += static_cast<size_t>(n);
    }
    return true;
  }

  SocketFd fd_;
  std::string request_line_;
  std::vector<std::pair<std::string, std::string>> headers_;
};

// Answers data frames with the same frame, pings with pongs, and a Close with
// the same Close, after which it closes the connection.
void ServeEcho(ServerConnection& connection) {
  while (auto frame = connection.ReadFrame()) {
    switch (frame->opcode) {
      case kOpText:
      case kOpBinary:
        connection.SendFrame(frame->opcode, frame->payload);
        break;
      case kOpPing:
        connection.SendFrame(kOpPong, frame->payload);
        break;
      case kOpClose:
        connection.SendFrame(kOpClose, frame->payload);
        return;
      default:
        break;
    }
  }
}

// Listens on a loopback port and runs `handler` for each connection on its own
// thread. The connection is closed when the handler returns.
class WebSocketTestServer {
 public:
  using Handler = std::function<void(ServerConnection&)>;

  explicit WebSocketTestServer(Handler handler) : handler_(std::move(handler)) {
    EnsureSocketSubsystemInitialized();
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_NE(listen_fd_, kInvalidSocket);
    int reuse = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    EXPECT_EQ(
        bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    EXPECT_EQ(listen(listen_fd_, 64), 0);
    sockaddr_in bound{};
#if defined(_WIN32)
    int bound_len = sizeof(bound);
#else
    socklen_t bound_len = sizeof(bound);
#endif
    EXPECT_EQ(getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&bound),
                          &bound_len),
              0);
    port_ = ntohs(bound.sin_port);
    accept_thread_ = std::thread([this]() { AcceptLoop(); });
  }

  ~WebSocketTestServer() {
    stopped_.store(true);
    accept_thread_.join();
    CloseSocket(listen_fd_);
    for (auto& worker : workers_) {
      worker.join();
    }
  }

  int port() const { return port_; }

  std::string Url(std::string_view path) const {
    return "ws://127.0.0.1:" + std::to_string(port_) + std::string(path);
  }

 private:
  void AcceptLoop() {
    while (!stopped_.load()) {
      if (!WaitForSocket(listen_fd_, /*for_write=*/false, 20)) {
        continue;
      }
      SocketFd client = accept(listen_fd_, nullptr, nullptr);
      if (client == kInvalidSocket) {
        continue;
      }
      int nodelay = 1;
      setsockopt(client, IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
#ifdef SO_NOSIGPIPE
      int nosigpipe = 1;
      setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE,
                 reinterpret_cast<const char*>(&nosigpipe), sizeof(nosigpipe));
#endif
      workers_.emplace_back([this, client]() {
        ServerConnection connection(client);
        handler_(connection);
        CloseSocket(client);
      });
    }
  }

  Handler handler_;
  SocketFd listen_fd_ = kInvalidSocket;
  int port_ = 0;
  std::atomic<bool> stopped_{false};
  std::thread accept_thread_;
  // Only the accept thread adds workers; the destructor reads them after
  // joining it.
  std::vector<std::thread> workers_;
};

// Hands values from a server thread to the test thread.
template <typename T>
class Mailbox {
 public:
  void Put(T value) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      values_.push_back(std::move(value));
    }
    cv_.notify_all();
  }

  // Returns the next value, or nullopt if none arrives in time.
  std::optional<T> Take(int timeout_ms = 5000) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                      [this]() { return !values_.empty(); })) {
      return std::nullopt;
    }
    T value = std::move(values_.front());
    values_.pop_front();
    return value;
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<T> values_;
};

// ---- Client side -----------------------------------------------------------

// Waits for specific events with blocking `HttpWaitNextEventInternal` calls,
// keeping events of other handles for later.
class BlockingEventDemux {
 public:
  void DrainStale() {
    buffered_.clear();
    while (HttpWaitNextEventInternal(0) != 0) {
    }
  }

  bool WaitFor(int64_t handle, HttpEventKind kind, int timeout_ms) {
    auto& queue = buffered_[handle];
    for (auto it = queue.begin(); it != queue.end(); ++it) {
      if (*it == kind) {
        queue.erase(it);
        return true;
      }
    }
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeout_ms);
    while (true) {
      auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      if (remaining.count() <= 0) {
        return false;
      }
      int64_t event =
          HttpWaitNextEventInternal(static_cast<int32_t>(remaining.count()));
      if (event == 0) {
        return false;
      }
      int64_t event_handle = event >> 8;
      auto event_kind = static_cast<HttpEventKind>(event & 0xFF);
      if (event_handle == handle && event_kind == kind) {
        return true;
      }
      buffered_[event_handle].push_back(event_kind);
    }
  }

 private:
  std::unordered_map<int64_t, std::deque<HttpEventKind>> buffered_;
};

int64_t Connect(const std::string& url, const char* headers = "",
                const char* subprotocols = "") {
  int64_t handle =
      WebSocketCreateInternal(url.c_str(), headers, subprotocols, "");
  WebSocketConnectInternal(handle);
  return handle;
}

// Returns true once the socket is open, false if it failed or timed out.
bool WaitOpen(BlockingEventDemux* demux, int64_t handle,
              int timeout_ms = 5000) {
  while (true) {
    int32_t result = WebSocketPollOpenInternal(handle);
    if (result != 0) {
      return result == 1;
    }
    if (!demux->WaitFor(handle, kHttpEventWebSocketOpen, timeout_ms)) {
      ADD_FAILURE() << "Timed out waiting for the socket to open";
      return false;
    }
  }
}

// Sends one message in fragments of at most `fragment_size` bytes.
bool SendMessage(BlockingEventDemux* demux, int64_t handle,
                 WebSocketMessageType type, std::string_view data,
                 size_t fragment_size = static_cast<size_t>(-1)) {
  size_t offset = 0;
  do {
    size_t n = (std::min)(fragment_size, data.size() - offset);
    bool last = offset + n == data.size();
    int32_t result = WebSocketTrySendInternal(
        handle, type, const_cast<char*>(data.data()) + offset,
        static_cast<int32_t>(n), last);
    if (result < 0) {
      return false;
    }
    if (result == 0) {
      if (!demux->WaitFor(handle, kHttpEventWebSocketSendSpace, 5000)) {
        ADD_FAILURE() << "Timed out waiting for send space";
        return false;
      }
      continue;
    }
    offset += n;
  } while (offset < data.size());
  return true;
}

// `status` of `Received` when nothing arrived in time.
constexpr int64_t kReceiveTimedOut = 1;

struct Received {
  // 0 for a message, a negative `WebSocketTryReceiveInternal` result, or
  // `kReceiveTimedOut`.
  int64_t status = 0;
  WebSocketMessageType type = kWebSocketText;
  std::string data;
};

// Receives one whole message, or the reason there is none.
Received ReceiveMessage(BlockingEventDemux* demux, int64_t handle,
                        int timeout_ms = 5000) {
  Received received;
  std::vector<char> buffer(64 * 1024);
  while (true) {
    int64_t result = WebSocketTryReceiveInternal(
        handle, buffer.data(), static_cast<int32_t>(buffer.size()));
    if (result >= 0) {
      received.data.append(buffer.data(), static_cast<size_t>(result >> 8));
      received.type = (result & kWebSocketReceiveBinary) ? kWebSocketBinary
                                                         : kWebSocketText;
      if (result & kWebSocketReceiveEndOfMessage) {
        return received;
      }
      continue;
    }
    if (result != kWebSocketReceiveWouldBlock) {
      received.status = result;
      return received;
    }
    if (!demux->WaitFor(handle, kHttpEventWebSocketReceive, timeout_ms)) {
      received.status = kReceiveTimedOut;
      return received;
    }
  }
}

// Deterministic byte for `offset`; exposes dropped, duplicated, or reordered
// data.
uint8_t PatternByte(size_t offset) {
  return static_cast<uint8_t>((static_cast<uint64_t>(offset) * 2654435761u) >>
                              24);
}

std::string PatternBytes(size_t offset, size_t size) {
  std::string bytes(size, '\0');
  for (size_t i = 0; i < size; ++i) {
    bytes[i] = static_cast<char>(PatternByte(offset + i));
  }
  return bytes;
}

// ---- Tests -----------------------------------------------------------------

TEST(WebSocketCurlTest, TestServerComputesTheRfc6455AcceptKey) {
  // The example of RFC 6455 section 1.3.
  EXPECT_EQ(AcceptKey("dGhlIHNhbXBsZSBub25jZQ=="),
            "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

TEST(WebSocketCurlTest, TextAndBinaryEcho) {
  BlockingEventDemux demux;
  demux.DrainStale();

  struct Request {
    std::string line;
    std::string upgrade;
    std::string version;
    std::string custom;
  };
  Mailbox<Request> requests;
  Mailbox<bool> frames_masked;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequest()) {
      return;
    }
    requests.Put({connection.request_line(), connection.Header("Upgrade"),
                  connection.Header("Sec-WebSocket-Version"),
                  connection.Header("X-Test-Header")});
    connection.Accept();
    while (auto frame = connection.ReadFrame()) {
      frames_masked.Put(frame->masked);
      connection.SendFrame(frame->opcode, frame->payload);
      if (frame->opcode == kOpClose) {
        return;
      }
    }
  });

  int64_t handle = Connect(server.Url("/echo"), "X-Test-Header\tfirebase-ws\n");
  ASSERT_TRUE(WaitOpen(&demux, handle));
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketOpen);
  EXPECT_TRUE(WebSocketGetSubprotocolInternal(handle).empty());

  auto request = requests.Take();
  ASSERT_TRUE(request.has_value());
  EXPECT_EQ(request->line, "GET /echo HTTP/1.1");
  EXPECT_TRUE(AsciiEqualsIgnoreCase(request->upgrade, "websocket"));
  EXPECT_EQ(request->version, "13");
  EXPECT_EQ(request->custom, "firebase-ws");

  ASSERT_TRUE(SendMessage(&demux, handle, kWebSocketText, "hello websocket"));
  Received text = ReceiveMessage(&demux, handle);
  EXPECT_EQ(text.status, 0);
  EXPECT_EQ(text.type, kWebSocketText);
  EXPECT_EQ(text.data, "hello websocket");

  const std::string binary_payload("\x00\x01\xfe\xff", 4);
  ASSERT_TRUE(SendMessage(&demux, handle, kWebSocketBinary, binary_payload));
  Received binary = ReceiveMessage(&demux, handle);
  EXPECT_EQ(binary.status, 0);
  EXPECT_EQ(binary.type, kWebSocketBinary);
  EXPECT_EQ(binary.data, binary_payload);

  // An empty message survives the round trip.
  ASSERT_TRUE(SendMessage(&demux, handle, kWebSocketText, ""));
  Received empty = ReceiveMessage(&demux, handle);
  EXPECT_EQ(empty.status, 0);
  EXPECT_EQ(empty.type, kWebSocketText);
  EXPECT_TRUE(empty.data.empty());

  // Every frame a client sends is masked.
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(frames_masked.Take(), std::optional<bool>(true));
  }
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, FragmentedServerMessageArrivesAsOne) {
  BlockingEventDemux demux;
  demux.DrainStale();

  Mailbox<Frame> client_frames;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    // Three fragments with a ping between them.
    connection.SendFrame(kOpText, "one-", /*fin=*/false);
    connection.SendFrame(kOpPing, "between fragments");
    connection.SendFrame(kOpContinuation, "two-", /*fin=*/false);
    connection.SendFrame(kOpContinuation, "three", /*fin=*/true);
    if (auto frame = connection.ReadFrame()) {
      client_frames.Put(*frame);
    }
    connection.WaitForPeerClose(5000);
  });

  int64_t handle = Connect(server.Url("/fragments"));
  ASSERT_TRUE(WaitOpen(&demux, handle));
  Received message = ReceiveMessage(&demux, handle);
  EXPECT_EQ(message.status, 0);
  EXPECT_EQ(message.type, kWebSocketText);
  EXPECT_EQ(message.data, "one-two-three");

  auto pong = client_frames.Take();
  ASSERT_TRUE(pong.has_value());
  EXPECT_EQ(pong->opcode, kOpPong);
  EXPECT_EQ(pong->payload, "between fragments");
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, OneMebibyteEchoArrivesIntact) {
  BlockingEventDemux demux;
  demux.DrainStale();

  Mailbox<size_t> frame_sizes;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    while (auto frame = connection.ReadFrame()) {
      frame_sizes.Put(frame->payload.size());
      connection.SendFrame(frame->opcode, frame->payload);
    }
  });

  const size_t kSize = 1024 * 1024;
  const std::string payload = PatternBytes(0, kSize);
  int64_t handle = Connect(server.Url("/large"));
  ASSERT_TRUE(WaitOpen(&demux, handle));
  // Written in 100000-byte fragments, sent as one message.
  ASSERT_TRUE(SendMessage(&demux, handle, kWebSocketBinary, payload, 100000));
  EXPECT_EQ(frame_sizes.Take(), std::optional<size_t>(kSize));

  Received echo = ReceiveMessage(&demux, handle, 15000);
  EXPECT_EQ(echo.status, 0);
  EXPECT_EQ(echo.type, kWebSocketBinary);
  ASSERT_EQ(echo.data.size(), kSize);
  EXPECT_TRUE(echo.data == payload);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, ServerMessageLargerThanReceiveQueueStreamsThrough) {
  BlockingEventDemux demux;
  demux.DrainStale();

  // One 12 MiB message: three times the receive queue, under the limit.
  constexpr size_t kSize = 12 * 1024 * 1024;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    if (!SendAll(connection.fd(), FrameHeader(kOpBinary, kSize, true) +
                                      PatternBytes(0, kSize))) {
      return;
    }
    connection.WaitForPeerClose(5000);
  });

  int64_t handle = Connect(server.Url("/huge"));
  ASSERT_TRUE(WaitOpen(&demux, handle));
  auto ws = FindWebSocket(handle);
  ASSERT_NE(ws, nullptr);
  auto buffered_bytes = [&ws]() {
    std::lock_guard<std::mutex> lock(ws->mutex);
    return ws->receive_queue_bytes;
  };

  // Read nothing. The start of the message fills the receive queue and the
  // backend then stops taking bytes from the socket.
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (buffered_bytes() < kMaxWebSocketReceiveQueueBytes &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_GE(buffered_bytes(), kMaxWebSocketReceiveQueueBytes);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  // What arrived with the piece that reached the bound is still queued.
  constexpr size_t kBufferedLimit =
      kMaxWebSocketReceiveQueueBytes + 1024 * 1024;
  EXPECT_LE(buffered_bytes(), kBufferedLimit);

  // Reading resumes the transfer; the whole message arrives intact and never
  // holds more than the bound.
  std::vector<char> buffer(64 * 1024);
  size_t received = 0;
  size_t max_buffered = 0;
  bool intact = true;
  bool ended = false;
  while (!ended) {
    max_buffered = (std::max)(max_buffered, buffered_bytes());
    int64_t result = WebSocketTryReceiveInternal(
        handle, buffer.data(), static_cast<int32_t>(buffer.size()));
    if (result == kWebSocketReceiveWouldBlock) {
      ASSERT_TRUE(demux.WaitFor(handle, kHttpEventWebSocketReceive, 15000))
          << "stalled after " << received << " bytes";
      continue;
    }
    ASSERT_GE(result, 0) << "after " << received << " bytes";
    EXPECT_NE(result & kWebSocketReceiveBinary, 0);
    const size_t count = static_cast<size_t>(result >> 8);
    intact = intact && std::string_view(buffer.data(), count) ==
                           PatternBytes(received, count);
    received += count;
    ended = (result & kWebSocketReceiveEndOfMessage) != 0;
    ASSERT_LE(received, kSize);
  }
  EXPECT_TRUE(intact);
  EXPECT_EQ(received, kSize);
  EXPECT_LE(max_buffered, kBufferedLimit);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, ServerMessageOver16MiBClosesWith1009) {
  BlockingEventDemux demux;
  demux.DrainStale();

  Mailbox<int> close_codes;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    // Announce one byte more than the limit and start sending it.
    SendAll(connection.fd(),
            FrameHeader(kOpBinary, kMaxWebSocketMessageBytes + 1, true) +
                std::string(4096, 'x'));
    while (auto frame = connection.ReadFrame()) {
      if (frame->opcode == kOpClose) {
        close_codes.Put(frame->CloseCode());
        return;
      }
    }
  });

  // The frame can arrive together with the handshake response, so the socket
  // may fail before the caller sees it open. None of the message is handed
  // over.
  int64_t handle = Connect(server.Url("/too-big"));
  Received received = ReceiveMessage(&demux, handle);
  EXPECT_EQ(received.status, kWebSocketReceiveError);
  EXPECT_TRUE(received.data.empty());
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorOther);
  EXPECT_NE(WebSocketGetErrorInternal(handle).find("16 MiB"),
            std::string::npos);

  EXPECT_EQ(close_codes.Take(),
            std::optional<int>(kWebSocketCloseMessageTooBig));
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, ServerInitiatedCloseReportsCodeAndReason) {
  BlockingEventDemux demux;
  demux.DrainStale();

  Mailbox<Frame> client_frames;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    connection.SendFrame(kOpText, "before the close");
    connection.SendClose(4001, "server going away");
    if (auto frame = connection.ReadFrame()) {
      client_frames.Put(*frame);
    }
    // Returning closes the connection, which ends the closing handshake.
  });

  int64_t handle = Connect(server.Url("/server-close"));
  ASSERT_TRUE(WaitOpen(&demux, handle));

  // The message sent before the Close frame is delivered first.
  Received message = ReceiveMessage(&demux, handle);
  EXPECT_EQ(message.status, 0);
  EXPECT_EQ(message.data, "before the close");
  Received closed = ReceiveMessage(&demux, handle);
  EXPECT_EQ(closed.status, kWebSocketReceiveClosed);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketCloseReceived);
  EXPECT_EQ(WebSocketGetCloseCodeInternal(handle), 4001);
  EXPECT_EQ(WebSocketGetCloseReasonInternal(handle), "server going away");

  // The reply goes out when the caller closes.
  WebSocketCloseInternal(handle, 1000, "client ack");
  auto reply = client_frames.Take();
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(reply->opcode, kOpClose);
  EXPECT_EQ(reply->CloseCode(), 1000);
  EXPECT_EQ(reply->CloseReason(), "client ack");

  Received done = ReceiveMessage(&demux, handle);
  EXPECT_EQ(done.status, kWebSocketReceiveClosed);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketClosed);
  EXPECT_EQ(WebSocketGetCloseCodeInternal(handle), 4001);
  EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorNone);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, ClientCloseCompletesTheHandshake) {
  BlockingEventDemux demux;
  demux.DrainStale();

  Mailbox<Frame> client_frames;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    while (auto frame = connection.ReadFrame()) {
      client_frames.Put(*frame);
      if (frame->opcode == kOpClose) {
        connection.SendClose(3005, "server ack");
        return;
      }
    }
  });

  int64_t handle = Connect(server.Url("/client-close"));
  ASSERT_TRUE(WaitOpen(&demux, handle));
  ASSERT_TRUE(SendMessage(&demux, handle, kWebSocketText, "sent before close"));
  WebSocketCloseInternal(handle, 1000, "client done");
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketCloseSent);
  EXPECT_FALSE(SendMessage(&demux, handle, kWebSocketText, "after close"));

  // The queued message is sent before the Close frame.
  auto first = client_frames.Take();
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->opcode, kOpText);
  EXPECT_EQ(first->payload, "sent before close");
  auto second = client_frames.Take();
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(second->opcode, kOpClose);
  EXPECT_EQ(second->CloseCode(), 1000);
  EXPECT_EQ(second->CloseReason(), "client done");

  // Closed is reported with the peer's code and reason.
  Received closed = ReceiveMessage(&demux, handle);
  EXPECT_EQ(closed.status, kWebSocketReceiveClosed);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketClosed);
  EXPECT_EQ(WebSocketGetCloseCodeInternal(handle), 3005);
  EXPECT_EQ(WebSocketGetCloseReasonInternal(handle), "server ack");
  EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorNone);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, CloseCompletesWhenTheServerKeepsTheConnectionOpen) {
  BlockingEventDemux demux;
  demux.DrainStale();

  Mailbox<bool> client_closed_connection;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    auto frame = connection.ReadFrame();
    if (!frame || frame->opcode != kOpClose) {
      return;
    }
    // Answer the Close frame but leave closing the connection to the client.
    connection.SendFrame(kOpClose, "");
    client_closed_connection.Put(connection.WaitForPeerClose(5000));
  });

  int64_t handle = Connect(server.Url("/lazy-close"));
  ASSERT_TRUE(WaitOpen(&demux, handle));
  WebSocketCloseInternal(handle, 1000, "closing");
  Received closed = ReceiveMessage(&demux, handle);
  EXPECT_EQ(closed.status, kWebSocketReceiveClosed);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketClosed);
  // The server's Close frame carried no status code.
  EXPECT_EQ(WebSocketGetCloseCodeInternal(handle), kWebSocketCloseNoStatus);
  EXPECT_TRUE(WebSocketGetCloseReasonInternal(handle).empty());
  EXPECT_EQ(client_closed_connection.Take(), std::optional<bool>(true));
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, ServerPingIsAnswered) {
  BlockingEventDemux demux;
  demux.DrainStale();

  Mailbox<Frame> client_frames;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    connection.SendFrame(kOpPing, "ping payload");
    if (auto frame = connection.ReadFrame()) {
      client_frames.Put(*frame);
    }
    ServeEcho(connection);
  });

  int64_t handle = Connect(server.Url("/ping"));
  ASSERT_TRUE(WaitOpen(&demux, handle));
  auto pong = client_frames.Take();
  ASSERT_TRUE(pong.has_value());
  EXPECT_EQ(pong->opcode, kOpPong);
  EXPECT_EQ(pong->payload, "ping payload");
  EXPECT_TRUE(pong->masked);

  // The ping is not surfaced as a message and the socket keeps working.
  ASSERT_TRUE(SendMessage(&demux, handle, kWebSocketText, "after ping"));
  Received echo = ReceiveMessage(&demux, handle);
  EXPECT_EQ(echo.status, 0);
  EXPECT_EQ(echo.data, "after ping");
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, KeepalivePingIsSentAfterSilence) {
  BlockingEventDemux demux;
  demux.DrainStale();

  struct RestoreKeepalive {
    ~RestoreKeepalive() {
      SetWebSocketKeepaliveIntervalForTesting(
          std::chrono::seconds(kWebSocketKeepaliveSeconds));
    }
  } restore;
  SetWebSocketKeepaliveIntervalForTesting(std::chrono::milliseconds(60));

  Mailbox<Frame> client_frames;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    // Say nothing: the first frame from the client must be its ping.
    if (auto frame = connection.ReadFrame()) {
      client_frames.Put(*frame);
      connection.SendFrame(kOpPong, frame->payload);
    }
    connection.WaitForPeerClose(5000);
  });

  int64_t handle = Connect(server.Url("/keepalive"));
  ASSERT_TRUE(WaitOpen(&demux, handle));
  auto ping = client_frames.Take();
  ASSERT_TRUE(ping.has_value());
  EXPECT_EQ(ping->opcode, kOpPing);
  EXPECT_TRUE(ping->payload.empty());
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketOpen);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, CancelDuringBlockedReceiveReturnsPromptly) {
  BlockingEventDemux demux;
  demux.DrainStale();

  Mailbox<bool> connection_dropped;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    connection_dropped.Put(connection.WaitForPeerClose(5000));
  });

  int64_t handle = Connect(server.Url("/cancel"));
  ASSERT_TRUE(WaitOpen(&demux, handle));
  char byte = 0;
  ASSERT_EQ(WebSocketTryReceiveInternal(handle, &byte, 1),
            kWebSocketReceiveWouldBlock);

  auto start = std::chrono::steady_clock::now();
  WebSocketCancelInternal(handle);
  ASSERT_TRUE(demux.WaitFor(handle, kHttpEventWebSocketReceive, 3000));
  EXPECT_EQ(WebSocketTryReceiveInternal(handle, &byte, 1),
            kWebSocketReceiveError);
  auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start);
  EXPECT_LT(elapsed.count(), 1000);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorCanceled);

  // The connection is dropped by the cancel alone, before the handle is
  // destroyed.
  EXPECT_EQ(connection_dropped.Take(), std::optional<bool>(true));
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, ConnectionRefusedGivesConnect) {
  BlockingEventDemux demux;
  demux.DrainStale();

  std::string url =
      "ws://127.0.0.1:" + std::to_string(ClosedLoopbackPort()) + "/refused";
  int64_t handle = Connect(url);
  EXPECT_FALSE(WaitOpen(&demux, handle));
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorConnect);
  EXPECT_FALSE(WebSocketGetErrorInternal(handle).empty());
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, RefusedUpgradeGivesOtherWithTheStatus) {
  BlockingEventDemux demux;
  demux.DrainStale();

  WebSocketTestServer server([](ServerConnection& connection) {
    if (!connection.ReadRequest()) {
      return;
    }
    SendAll(connection.fd(),
            "HTTP/1.1 404 Not Found\r\n"
            "Content-Length: 0\r\n"
            "Connection: close\r\n"
            "\r\n");
    connection.WaitForPeerClose(5000);
  });

  int64_t handle = Connect(server.Url("/missing"));
  EXPECT_FALSE(WaitOpen(&demux, handle));
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorOther);
  EXPECT_NE(WebSocketGetErrorInternal(handle).find("404"), std::string::npos);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, ConnectionDroppedWithoutCloseFrameGivesConnect) {
  BlockingEventDemux demux;
  demux.DrainStale();

  WebSocketTestServer server([](ServerConnection& connection) {
    // Open the socket, then drop the connection without a Close frame.
    connection.ReadRequestAndAccept();
  });

  int64_t handle = Connect(server.Url("/dropped"));
  Received received = ReceiveMessage(&demux, handle);
  EXPECT_EQ(received.status, kWebSocketReceiveError);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorConnect);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, SubprotocolIsRequestedAndReported) {
  BlockingEventDemux demux;
  demux.DrainStale();

  Mailbox<std::string> requested;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequest()) {
      return;
    }
    requested.Put(connection.Header("Sec-WebSocket-Protocol"));
    // "/other" answers with a subprotocol the client did not ask for.
    connection.Accept(connection.request_line() == "GET /other HTTP/1.1"
                          ? "not.requested"
                          : "chat.v2");
    ServeEcho(connection);
  });

  int64_t handle = Connect(server.Url("/chat"), "", "chat.v1, chat.v2");
  ASSERT_TRUE(WaitOpen(&demux, handle));
  EXPECT_EQ(requested.Take(), std::optional<std::string>("chat.v1, chat.v2"));
  EXPECT_EQ(WebSocketGetSubprotocolInternal(handle), "chat.v2");
  WebSocketDestroyInternal(handle);

  int64_t rejected = Connect(server.Url("/other"), "", "chat.v3");
  Received received = ReceiveMessage(&demux, rejected);
  EXPECT_EQ(received.status, kWebSocketReceiveError);
  EXPECT_EQ(WebSocketGetStateInternal(rejected), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(rejected), kHttpErrorOther);
  EXPECT_NE(WebSocketGetErrorInternal(rejected).find("subprotocol"),
            std::string::npos);
  WebSocketDestroyInternal(rejected);
}

TEST(WebSocketCurlTest, ReceiveBackpressureBoundsBufferedBytes) {
  BlockingEventDemux demux;
  demux.DrainStale();

  // 64 MiB in 1 MiB messages: far more than the 4 MiB receive queue plus what
  // the socket buffers of both ends can hold.
  constexpr size_t kMessageSize = 1024 * 1024;
  constexpr size_t kMessageCount = 64;
  // How long the server waits for socket space before reporting a stall.
  constexpr int kStallMs = 500;

  enum class ServerEvent { kStalled, kFinished };
  Mailbox<ServerEvent> server_events;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    // Send without blocking so the server can tell when the client stopped
    // taking bytes.
    SetNonBlocking(connection.fd());
    bool reported_stall = false;
    int stalls = 0;
    for (size_t i = 0; i < kMessageCount; ++i) {
      std::string frame = FrameHeader(kOpBinary, kMessageSize, true) +
                          PatternBytes(i * kMessageSize, kMessageSize);
      size_t sent = 0;
      while (sent < frame.size()) {
        if (!WaitForSocket(connection.fd(), /*for_write=*/true, kStallMs)) {
          if (!reported_stall) {
            reported_stall = true;
            server_events.Put(ServerEvent::kStalled);
          }
          // Give up after 30 s without progress so a broken client cannot
          // hang the test.
          if (++stalls >= 30000 / kStallMs) {
            return;
          }
          continue;
        }
        stalls = 0;
        int n =
            SendSome(connection.fd(), frame.data() + sent, frame.size() - sent);
        if (n < 0) {
          return;
        }
        sent += static_cast<size_t>(n);
      }
    }
    server_events.Put(ServerEvent::kFinished);
    connection.WaitForPeerClose(5000);
  });

  int64_t handle = Connect(server.Url("/flood"));
  ASSERT_TRUE(WaitOpen(&demux, handle));

  // Read nothing. The backend must stop taking bytes from the socket once the
  // receive queue is full, which the server sees as being unable to send.
  auto first_event = server_events.Take(30000);
  ASSERT_TRUE(first_event.has_value());
  EXPECT_EQ(*first_event, ServerEvent::kStalled)
      << "The server sent everything although nothing was read";

  auto ws = FindWebSocket(handle);
  ASSERT_NE(ws, nullptr);
  auto buffered_bytes = [&ws]() {
    std::lock_guard<std::mutex> lock(ws->mutex);
    return ws->receive_queue_bytes;
  };
  // What arrived with the piece that reached the bound is still queued.
  constexpr size_t kBufferedLimit =
      kMaxWebSocketReceiveQueueBytes + kMessageSize;
  EXPECT_LE(buffered_bytes(), kBufferedLimit);

  // Reading resumes the transfer and every message arrives intact, in order.
  size_t max_buffered = 0;
  for (size_t i = 0; i < kMessageCount; ++i) {
    max_buffered = (std::max)(max_buffered, buffered_bytes());
    Received message = ReceiveMessage(&demux, handle, 15000);
    ASSERT_EQ(message.status, 0) << "message " << i;
    EXPECT_EQ(message.type, kWebSocketBinary);
    ASSERT_EQ(message.data.size(), kMessageSize) << "message " << i;
    ASSERT_TRUE(message.data == PatternBytes(i * kMessageSize, kMessageSize))
        << "message " << i;
  }
  EXPECT_LE(max_buffered, kBufferedLimit);
  EXPECT_EQ(server_events.Take(),
            std::optional<ServerEvent>(ServerEvent::kFinished));
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, TwentySocketsAtOnce) {
  BlockingEventDemux demux;
  demux.DrainStale();

  WebSocketTestServer server([](ServerConnection& connection) {
    if (connection.ReadRequestAndAccept()) {
      ServeEcho(connection);
    }
  });

  constexpr int kSockets = 20;
  std::vector<int64_t> handles;
  for (int i = 0; i < kSockets; ++i) {
    handles.push_back(Connect(server.Url("/many/" + std::to_string(i))));
  }
  for (int i = 0; i < kSockets; ++i) {
    SCOPED_TRACE(i);
    ASSERT_TRUE(WaitOpen(&demux, handles[i]));
    ASSERT_TRUE(SendMessage(&demux, handles[i], kWebSocketText,
                            "socket-" + std::to_string(i)));
  }
  for (int i = 0; i < kSockets; ++i) {
    SCOPED_TRACE(i);
    Received echo = ReceiveMessage(&demux, handles[i]);
    EXPECT_EQ(echo.status, 0);
    EXPECT_EQ(echo.data, "socket-" + std::to_string(i));
  }
  for (int64_t handle : handles) {
    WebSocketDestroyInternal(handle);
  }
}

TEST(WebSocketCurlTest, SlowHandshakeDoesNotStallOtherSockets) {
  BlockingEventDemux demux;
  demux.DrainStale();

  // "/stuck" never gets an answer to its opening request.
  WebSocketTestServer server([](ServerConnection& connection) {
    if (!connection.ReadRequest()) {
      return;
    }
    if (connection.request_line() == "GET /stuck HTTP/1.1") {
      connection.WaitForPeerClose(5000);
      return;
    }
    connection.Accept();
    ServeEcho(connection);
  });

  int64_t stuck = Connect(server.Url("/stuck"));
  int64_t working = Connect(server.Url("/working"));
  ASSERT_TRUE(WaitOpen(&demux, working));
  ASSERT_TRUE(SendMessage(&demux, working, kWebSocketText, "not stalled"));
  Received echo = ReceiveMessage(&demux, working);
  EXPECT_EQ(echo.status, 0);
  EXPECT_EQ(echo.data, "not stalled");
  EXPECT_EQ(WebSocketGetStateInternal(stuck), kWebSocketConnecting);

  WebSocketDestroyInternal(working);
  WebSocketDestroyInternal(stuck);
}

TEST(WebSocketCurlTest, DestroyAfterCloseStillDeliversMessageAndClose) {
  BlockingEventDemux demux;
  demux.DrainStale();

  Mailbox<Frame> received_frames;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    while (auto frame = connection.ReadFrame()) {
      received_frames.Put(*frame);
      if (frame->opcode == kOpClose) {
        connection.SendClose(1000, "ack");
        return;
      }
    }
  });

  // Case 1: Close then immediate Destroy.
  int64_t h1 = Connect(server.Url("/close-destroy"));
  ASSERT_TRUE(WaitOpen(&demux, h1));
  WebSocketCloseInternal(h1, 1000, "bye-now");
  WebSocketDestroyInternal(h1);
  auto f1 = received_frames.Take();
  ASSERT_TRUE(f1.has_value());
  EXPECT_EQ(f1->opcode, kOpClose);
  EXPECT_EQ(f1->CloseCode(), 1000);
  EXPECT_EQ(f1->CloseReason(), "bye-now");

  // Case 2: Send(last) then Close then immediate Destroy.
  int64_t h2 = Connect(server.Url("/send-close-destroy"));
  ASSERT_TRUE(WaitOpen(&demux, h2));
  ASSERT_TRUE(SendMessage(&demux, h2, kWebSocketText, "final payload"));
  WebSocketCloseInternal(h2, 1001, "leaving");
  WebSocketDestroyInternal(h2);
  auto msg = received_frames.Take();
  ASSERT_TRUE(msg.has_value());
  EXPECT_EQ(msg->opcode, kOpText);
  EXPECT_EQ(msg->payload, "final payload");
  auto cls = received_frames.Take();
  ASSERT_TRUE(cls.has_value());
  EXPECT_EQ(cls->opcode, kOpClose);
  EXPECT_EQ(cls->CloseCode(), 1001);
  EXPECT_EQ(cls->CloseReason(), "leaving");
}

TEST(WebSocketCurlTest, FailurePreservesAlreadyReceivedMessages) {
  BlockingEventDemux demux;
  demux.DrainStale();

  WebSocketTestServer server([](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    // Send two messages then drop TCP without a Close frame.
    connection.SendFrame(kOpText, "first-before-drop");
    connection.SendFrame(kOpText, "second-before-drop");
  });

  int64_t handle = Connect(server.Url("/drop-after-send"));
  ASSERT_TRUE(WaitOpen(&demux, handle));

  // Wait until the transport notices the drop (state becomes Aborted) before
  // reading, so both messages are sitting in the queue when MarkFailed runs.
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (WebSocketGetStateInternal(handle) != kWebSocketAborted &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);

  Received first = ReceiveMessage(&demux, handle);
  EXPECT_EQ(first.status, 0);
  EXPECT_EQ(first.data, "first-before-drop");
  Received second = ReceiveMessage(&demux, handle);
  EXPECT_EQ(second.status, 0);
  EXPECT_EQ(second.data, "second-before-drop");
  Received err = ReceiveMessage(&demux, handle);
  EXPECT_EQ(err.status, kWebSocketReceiveError);
  EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorConnect);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, TwentyMebibyteSendArrivesIntact) {
  BlockingEventDemux demux;
  demux.DrainStale();

  constexpr size_t kSize = 20 * 1024 * 1024;
  Mailbox<bool> verified;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    auto frame = connection.ReadFrame(15000);
    bool ok =
        frame.has_value() && frame->opcode == kOpBinary &&
        frame->payload.size() == kSize &&
        frame->payload.front() == static_cast<char>(PatternByte(0)) &&
        frame->payload[kSize / 2] ==
            static_cast<char>(PatternByte(kSize / 2)) &&
        frame->payload.back() == static_cast<char>(PatternByte(kSize - 1));
    verified.Put(ok);
    connection.SendClose(1000, "got-20m");
  });

  const std::string payload = PatternBytes(0, kSize);
  int64_t handle = Connect(server.Url("/send-20m"));
  ASSERT_TRUE(WaitOpen(&demux, handle));
  ASSERT_TRUE(
      SendMessage(&demux, handle, kWebSocketBinary, payload, 512 * 1024));
  EXPECT_EQ(verified.Take(15000), std::optional<bool>(true));
  Received closed = ReceiveMessage(&demux, handle, 15000);
  EXPECT_EQ(closed.status, kWebSocketReceiveClosed);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, UnansweredKeepalivePingTimesOut) {
  BlockingEventDemux demux;
  demux.DrainStale();

  struct RestoreTimeouts {
    ~RestoreTimeouts() {
      SetWebSocketKeepaliveIntervalForTesting(
          std::chrono::seconds(kWebSocketKeepaliveSeconds));
      SetWebSocketPongTimeoutForTesting(
          std::chrono::seconds(kWebSocketPongTimeoutSeconds));
    }
  } restore;
  SetWebSocketKeepaliveIntervalForTesting(std::chrono::milliseconds(50));
  SetWebSocketPongTimeoutForTesting(std::chrono::milliseconds(100));

  Mailbox<Frame> client_frames;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    // Read the client's ping and intentionally never answer it.
    if (auto frame = connection.ReadFrame()) {
      client_frames.Put(*frame);
    }
    connection.WaitForPeerClose(5000);
  });

  int64_t handle = Connect(server.Url("/silent-pong"));
  ASSERT_TRUE(WaitOpen(&demux, handle));
  auto ping = client_frames.Take();
  ASSERT_TRUE(ping.has_value());
  EXPECT_EQ(ping->opcode, kOpPing);

  Received err = ReceiveMessage(&demux, handle, 3000);
  EXPECT_EQ(err.status, kWebSocketReceiveError);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorTimeout);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, UnansweredLocalCloseEndsAfterCloseReplyTimeout) {
  BlockingEventDemux demux;
  demux.DrainStale();

  struct RestoreCloseTimeout {
    ~RestoreCloseTimeout() {
      SetWebSocketCloseReplyTimeoutForTesting(
          std::chrono::seconds(kWebSocketCloseReplyTimeoutSeconds));
    }
  } restore;
  SetWebSocketCloseReplyTimeoutForTesting(std::chrono::milliseconds(120));

  Mailbox<bool> client_dropped;
  WebSocketTestServer server([&](ServerConnection& connection) {
    if (!connection.ReadRequestAndAccept()) {
      return;
    }
    // Read the client's Close and never reply or close TCP.
    auto frame = connection.ReadFrame();
    if (!frame || frame->opcode != kOpClose) {
      return;
    }
    client_dropped.Put(connection.WaitForPeerClose(5000));
  });

  int64_t handle = Connect(server.Url("/silent-close"));
  ASSERT_TRUE(WaitOpen(&demux, handle));
  WebSocketCloseInternal(handle, 1000, "waiting");

  Received err = ReceiveMessage(&demux, handle, 3000);
  EXPECT_EQ(err.status, kWebSocketReceiveError);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorConnect);
  EXPECT_EQ(client_dropped.Take(), std::optional<bool>(true));
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCurlTest, InvalidOrMissingSecWebSocketAcceptFailsHandshake) {
  BlockingEventDemux demux;
  demux.DrainStale();

  WebSocketTestServer server([](ServerConnection& connection) {
    if (!connection.ReadRequest()) {
      return;
    }
    if (connection.request_line() == "GET /bad-accept HTTP/1.1") {
      SendAll(connection.fd(),
              "HTTP/1.1 101 Switching Protocols\r\n"
              "Upgrade: websocket\r\n"
              "Connection: Upgrade\r\n"
              "Sec-WebSocket-Accept: AAAAAAAAAAAAAAAAAAAAAAAAAAA=\r\n"
              "\r\n");
    } else {
      SendAll(connection.fd(),
              "HTTP/1.1 101 Switching Protocols\r\n"
              "Upgrade: websocket\r\n"
              "Connection: Upgrade\r\n"
              "\r\n");
    }
    connection.WaitForPeerClose(5000);
  });

  for (const char* path : {"/bad-accept", "/missing-accept"}) {
    SCOPED_TRACE(path);
    int64_t handle = Connect(server.Url(path));
    EXPECT_FALSE(WaitOpen(&demux, handle));
    EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);
    EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorOther);
    EXPECT_NE(WebSocketGetErrorInternal(handle).find("Sec-WebSocket-Accept"),
              std::string::npos);
    WebSocketDestroyInternal(handle);
  }
}

}  // namespace
}  // namespace http
}  // namespace firebase
