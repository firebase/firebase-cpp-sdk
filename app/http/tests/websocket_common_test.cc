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

// Tests of the shared WebSocket queueing code. No connection is made: each
// test plays the backend by calling the `WebSocketOperation` methods.

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "app/http/websocket.h"
#include "gtest/gtest.h"

namespace firebase {
namespace http {
namespace {

void DrainEvents() {
  while (HttpWaitNextEventInternal(0) != 0) {
  }
}

void ExpectEvent(int64_t handle, HttpEventKind kind) {
  int64_t event = HttpWaitNextEventInternal(1000);
  EXPECT_EQ(event >> 8, handle);
  EXPECT_EQ(static_cast<HttpEventKind>(event & 0xFF), kind);
}

void ExpectNoEvent() { EXPECT_EQ(HttpWaitNextEventInternal(0), 0); }

// Creates a socket and plays a backend that opened it.
int64_t CreateOpenSocket(const char* url) {
  int64_t handle = WebSocketCreateInternal(url, "", "", "");
  auto ws = FindWebSocket(handle);
  EXPECT_NE(ws, nullptr);
  if (ws) {
    ws->MarkOpen("");
  }
  return handle;
}

int32_t SendText(int64_t handle, std::string text, bool end_of_message) {
  return WebSocketTrySendInternal(handle, kWebSocketText, text.data(),
                                  static_cast<int32_t>(text.size()),
                                  end_of_message);
}

std::vector<uint8_t> Bytes(const std::string& text) {
  return std::vector<uint8_t>(text.begin(), text.end());
}

std::string Text(const std::vector<uint8_t>& bytes) {
  return std::string(bytes.begin(), bytes.end());
}

// Receives into a buffer of `max_length` bytes and appends them to `out`.
int64_t Receive(int64_t handle, int32_t max_length, std::string* out) {
  std::string buffer(static_cast<size_t>(max_length), '\0');
  int64_t result =
      WebSocketTryReceiveInternal(handle, buffer.data(), max_length);
  if (result >= 0) {
    out->append(buffer.data(), static_cast<size_t>(result >> 8));
  }
  return result;
}

TEST(WebSocketCommonTest, CreateValidatesUrlHeadersAndSubprotocols) {
  DrainEvents();
  struct Case {
    const char* name;
    const char* url;
    const char* headers;
    const char* subprotocols;
  };
  const Case invalid[] = {
      {"http scheme", "http://127.0.0.1:9/a", "", ""},
      {"no scheme", "127.0.0.1:9/b", "", ""},
      {"scheme only", "ws://", "", ""},
      {"whitespace in URL", "ws://127.0.0.1:9/c d", "", ""},
      {"header name with a space", "ws://127.0.0.1:9/e", "Bad Name\tv\n", ""},
      {"header value with CR", "ws://127.0.0.1:9/f", "X-A\tv\rX-B: 1\n", ""},
      {"header in colon form", "ws://127.0.0.1:9/g", "X-A: v\n", ""},
      {"subprotocol with a space", "ws://127.0.0.1:9/h", "", "chat, bad one"},
      {"empty subprotocol entry", "ws://127.0.0.1:9/i", "", "chat,,other"},
      {"trailing comma", "ws://127.0.0.1:9/j", "", "chat,"},
  };
  for (const Case& c : invalid) {
    SCOPED_TRACE(c.name);
    int64_t handle =
        WebSocketCreateInternal(c.url, c.headers, c.subprotocols, "");
    ASSERT_GT(handle, 0);
    EXPECT_EQ(WebSocketPollOpenInternal(handle), -1);
    EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);
    EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorInvalidRequest);
    EXPECT_FALSE(WebSocketGetErrorInternal(handle).empty());
    // Connecting a failed socket does nothing.
    WebSocketConnectInternal(handle);
    EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorInvalidRequest);
    WebSocketDestroyInternal(handle);
  }
  ExpectNoEvent();

  int64_t handle = WebSocketCreateInternal(
      "WSS://Example.com/socket", "X-First\tone\nX-Second\ttwo\n",
      " chat.v1 , chat.v2 ", "http://127.0.0.1:3128");
  auto ws = FindWebSocket(handle);
  ASSERT_NE(ws, nullptr);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketConnecting);
  EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorNone);
  EXPECT_EQ(ws->url, "WSS://Example.com/socket");
  EXPECT_EQ(ws->proxy_url, "http://127.0.0.1:3128");
  EXPECT_EQ(ws->subprotocols, (std::vector<std::string>{"chat.v1", "chat.v2"}));
  ASSERT_EQ(ws->request_headers.size(), 2u);
  EXPECT_EQ(ws->request_headers[0],
            std::make_pair(std::string("X-First"), std::string("one")));
  EXPECT_EQ(ws->request_headers[1],
            std::make_pair(std::string("X-Second"), std::string("two")));
  WebSocketDestroyInternal(handle);
  EXPECT_EQ(FindWebSocket(handle), nullptr);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);
}

TEST(WebSocketCommonTest, HandlesShareTheHttpIdSpace) {
  int64_t http_before = HttpCreateRequestInternal(
      "GET", "http://127.0.0.1:9/before", "", "", kNoRequestContent);
  int64_t socket = WebSocketCreateInternal("ws://127.0.0.1:9/ids", "", "", "");
  int64_t http_after = HttpCreateRequestInternal(
      "GET", "http://127.0.0.1:9/after", "", "", kNoRequestContent);
  EXPECT_EQ(socket, http_before + 1);
  EXPECT_EQ(http_after, socket + 1);
  EXPECT_EQ(FindOperation(socket), nullptr);
  EXPECT_EQ(FindWebSocket(http_before), nullptr);
  HttpDestroyRequestInternal(http_before);
  HttpDestroyRequestInternal(http_after);
  WebSocketDestroyInternal(socket);
}

TEST(WebSocketCommonTest, PollOpenArmsTheOpenEvent) {
  DrainEvents();

  int64_t opened = WebSocketCreateInternal("ws://127.0.0.1:9/open", "", "", "");
  EXPECT_EQ(WebSocketPollOpenInternal(opened), 0);
  ExpectNoEvent();
  FindWebSocket(opened)->MarkOpen("chat.v2");
  ExpectEvent(opened, kHttpEventWebSocketOpen);
  EXPECT_EQ(WebSocketPollOpenInternal(opened), 1);
  EXPECT_EQ(WebSocketGetStateInternal(opened), kWebSocketOpen);
  EXPECT_EQ(WebSocketGetSubprotocolInternal(opened), "chat.v2");

  int64_t refused =
      WebSocketCreateInternal("ws://127.0.0.1:9/refused", "", "", "");
  EXPECT_EQ(WebSocketPollOpenInternal(refused), 0);
  FindWebSocket(refused)->MarkFailed("connection refused", kHttpErrorConnect);
  ExpectEvent(refused, kHttpEventWebSocketOpen);
  EXPECT_EQ(WebSocketPollOpenInternal(refused), -1);
  EXPECT_EQ(WebSocketGetStateInternal(refused), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(refused), kHttpErrorConnect);
  EXPECT_EQ(WebSocketGetErrorInternal(refused), "connection refused");

  // Without a poll nothing is armed, so nothing is posted.
  int64_t quiet = WebSocketCreateInternal("ws://127.0.0.1:9/quiet", "", "", "");
  FindWebSocket(quiet)->MarkOpen("");
  ExpectNoEvent();

  WebSocketDestroyInternal(opened);
  WebSocketDestroyInternal(refused);
  WebSocketDestroyInternal(quiet);
}

TEST(WebSocketCommonTest, SendCollectsFragmentsIntoOneMessage) {
  int64_t connecting =
      WebSocketCreateInternal("ws://127.0.0.1:9/early", "", "", "");
  EXPECT_EQ(SendText(connecting, "too early", true), -1);
  WebSocketDestroyInternal(connecting);

  int64_t handle = CreateOpenSocket("ws://127.0.0.1:9/fragments");
  auto ws = FindWebSocket(handle);
  ASSERT_NE(ws, nullptr);
  int notifications = 0;
  {
    std::lock_guard<std::mutex> lock(ws->mutex);
    ws->on_outgoing_available = [&notifications]() { ++notifications; };
  }

  // Nothing is handed to the backend before the last fragment.
  EXPECT_EQ(SendText(handle, "he", false), 1);
  EXPECT_EQ(notifications, 0);
  EXPECT_EQ(ws->PopOutgoing().kind, WebSocketOperation::Outgoing::kNone);

  // The type of the first fragment applies to the whole message.
  std::string tail = "llo";
  EXPECT_EQ(
      WebSocketTrySendInternal(handle, kWebSocketBinary, tail.data(), 3, true),
      1);
  EXPECT_EQ(notifications, 1);
  WebSocketOperation::Outgoing first = ws->PopOutgoing();
  ASSERT_EQ(first.kind, WebSocketOperation::Outgoing::kMessage);
  EXPECT_EQ(first.message.type, kWebSocketText);
  EXPECT_EQ(Text(first.message.data), "hello");

  // An empty message needs no buffer, and a buffer with length 0 is fine.
  char unused = 'u';
  for (void* data :
       {static_cast<void*>(nullptr), static_cast<void*>(&unused)}) {
    EXPECT_EQ(WebSocketTrySendInternal(handle, kWebSocketBinary, data, 0, true),
              1);
    WebSocketOperation::Outgoing empty = ws->PopOutgoing();
    ASSERT_EQ(empty.kind, WebSocketOperation::Outgoing::kMessage);
    EXPECT_EQ(empty.message.type, kWebSocketBinary);
    EXPECT_TRUE(empty.message.data.empty());
  }
  EXPECT_EQ(notifications, 3);

  // An empty last fragment ends the message.
  EXPECT_EQ(SendText(handle, "whole", false), 1);
  EXPECT_EQ(WebSocketTrySendInternal(handle, kWebSocketText, &unused, 0, true),
            1);
  EXPECT_EQ(notifications, 4);
  WebSocketOperation::Outgoing ended = ws->PopOutgoing();
  ASSERT_EQ(ended.kind, WebSocketOperation::Outgoing::kMessage);
  EXPECT_EQ(Text(ended.message.data), "whole");
  EXPECT_EQ(ws->PopOutgoing().kind, WebSocketOperation::Outgoing::kNone);

  // Invalid arguments.
  char byte = 'x';
  EXPECT_EQ(WebSocketTrySendInternal(handle, 3, &byte, 1, true), -1);
  EXPECT_EQ(WebSocketTrySendInternal(handle, kWebSocketText, &byte, -1, true),
            -1);
  EXPECT_EQ(WebSocketTrySendInternal(handle, kWebSocketText, nullptr, 1, true),
            -1);
  EXPECT_EQ(
      WebSocketTrySendInternal(handle + 1000, kWebSocketText, &byte, 1, true),
      -1);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketOpen);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCommonTest, SendQueueBoundArmsTheSendSpaceEvent) {
  DrainEvents();
  int64_t handle = CreateOpenSocket("ws://127.0.0.1:9/send-bound");
  auto ws = FindWebSocket(handle);
  ASSERT_NE(ws, nullptr);

  // A message being collected is not held back by the bound: with an empty
  // queue, fragments beyond 1 MiB are still accepted.
  std::vector<uint8_t> fragment(700 * 1024, 0x11);
  for (bool last : {false, true}) {
    EXPECT_EQ(
        WebSocketTrySendInternal(handle, kWebSocketBinary, fragment.data(),
                                 static_cast<int32_t>(fragment.size()), last),
        1);
  }

  // The queue now holds 1.4 MiB, so the next fragment is refused.
  EXPECT_EQ(SendText(handle, "blocked", true), 0);
  ExpectNoEvent();

  WebSocketOperation::Outgoing big = ws->PopOutgoing();
  ASSERT_EQ(big.kind, WebSocketOperation::Outgoing::kMessage);
  EXPECT_EQ(big.message.data.size(), 2 * fragment.size());
  ExpectEvent(handle, kHttpEventWebSocketSendSpace);
  ExpectNoEvent();

  EXPECT_EQ(SendText(handle, "accepted", true), 1);
  WebSocketOperation::Outgoing small = ws->PopOutgoing();
  ASSERT_EQ(small.kind, WebSocketOperation::Outgoing::kMessage);
  EXPECT_EQ(Text(small.message.data), "accepted");
  ExpectNoEvent();
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCommonTest, LargeSendAbove16MiBIsAccepted) {
  int64_t handle = CreateOpenSocket("ws://127.0.0.1:9/large-send");
  auto ws = FindWebSocket(handle);
  ASSERT_NE(ws, nullptr);

  // Outgoing messages have no per-message size cap (K7): send 20 MiB in two
  // 10 MiB fragments.
  constexpr size_t kHalf = 10 * 1024 * 1024;
  std::vector<uint8_t> half(kHalf, 0x22);
  ASSERT_EQ(WebSocketTrySendInternal(handle, kWebSocketBinary, half.data(),
                                     static_cast<int32_t>(half.size()), false),
            1);
  half.assign(kHalf, 0x33);
  ASSERT_EQ(WebSocketTrySendInternal(handle, kWebSocketBinary, half.data(),
                                     static_cast<int32_t>(half.size()), true),
            1);

  WebSocketOperation::Outgoing out = ws->PopOutgoing();
  ASSERT_EQ(out.kind, WebSocketOperation::Outgoing::kMessage);
  EXPECT_EQ(out.message.type, kWebSocketBinary);
  ASSERT_EQ(out.message.data.size(), 2 * kHalf);
  EXPECT_EQ(out.message.data.front(), 0x22);
  EXPECT_EQ(out.message.data.back(), 0x33);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketOpen);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCommonTest, ReceiveHandsOutMessagesInPiecesWithFlags) {
  DrainEvents();
  int64_t handle = CreateOpenSocket("ws://127.0.0.1:9/receive");
  auto ws = FindWebSocket(handle);
  ASSERT_NE(ws, nullptr);

  // Nothing buffered arms the event; the next message posts it once.
  std::string got;
  EXPECT_EQ(Receive(handle, 8, &got), kWebSocketReceiveWouldBlock);
  ExpectNoEvent();
  EXPECT_FALSE(ws->PushReceivedMessage(kWebSocketText, Bytes("hello world")));
  ExpectEvent(handle, kHttpEventWebSocketReceive);
  EXPECT_FALSE(
      ws->PushReceivedMessage(kWebSocketBinary, Bytes("\x01\x02\x03")));
  EXPECT_FALSE(ws->PushReceivedMessage(kWebSocketText, {}));
  EXPECT_FALSE(ws->PushReceivedMessage(kWebSocketBinary, {}));
  ExpectNoEvent();

  // A text message read 4 bytes at a time: the last piece carries bit 0.
  EXPECT_EQ(Receive(handle, 4, &got), 4 << 8);
  EXPECT_EQ(Receive(handle, 4, &got), 4 << 8);
  EXPECT_EQ(Receive(handle, 4, &got), (3 << 8) | kWebSocketReceiveEndOfMessage);
  EXPECT_EQ(got, "hello world");

  // A binary message that fits carries both bits.
  std::string binary;
  EXPECT_EQ(Receive(handle, 16, &binary),
            (3 << 8) | kWebSocketReceiveEndOfMessage | kWebSocketReceiveBinary);
  EXPECT_EQ(binary, "\x01\x02\x03");

  // Empty messages are delivered as zero bytes with the end flag.
  std::string none;
  EXPECT_EQ(Receive(handle, 16, &none), kWebSocketReceiveEndOfMessage);
  EXPECT_EQ(WebSocketTryReceiveInternal(handle, nullptr, 0),
            kWebSocketReceiveEndOfMessage | kWebSocketReceiveBinary);
  EXPECT_TRUE(none.empty());
  EXPECT_EQ(Receive(handle, 16, &none), kWebSocketReceiveWouldBlock);

  // Invalid arguments.
  char byte = 0;
  EXPECT_EQ(WebSocketTryReceiveInternal(handle, &byte, -1),
            kWebSocketReceiveError);
  EXPECT_EQ(WebSocketTryReceiveInternal(handle, nullptr, 1),
            kWebSocketReceiveError);
  EXPECT_EQ(WebSocketTryReceiveInternal(handle + 1000, &byte, 1),
            kWebSocketReceiveError);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCommonTest, ZeroLengthReceivePeeksAtTheHeadMessage) {
  int64_t handle = CreateOpenSocket("ws://127.0.0.1:9/peek");
  auto ws = FindWebSocket(handle);
  ASSERT_NE(ws, nullptr);

  // Nothing buffered.
  EXPECT_EQ(WebSocketTryReceiveInternal(handle, nullptr, 0),
            kWebSocketReceiveWouldBlock);

  // A message with content is described but not consumed.
  EXPECT_FALSE(ws->PushReceivedMessage(kWebSocketBinary, Bytes("abc")));
  char unused = 0;
  EXPECT_EQ(WebSocketTryReceiveInternal(handle, nullptr, 0),
            kWebSocketReceiveBinary);
  EXPECT_EQ(WebSocketTryReceiveInternal(handle, &unused, 0),
            kWebSocketReceiveBinary);
  std::string got;
  EXPECT_EQ(Receive(handle, 8, &got),
            (3 << 8) | kWebSocketReceiveEndOfMessage | kWebSocketReceiveBinary);
  EXPECT_EQ(got, "abc");

  // An empty message is consumed, because that is all there is of it.
  EXPECT_FALSE(ws->PushReceivedMessage(kWebSocketText, {}));
  EXPECT_EQ(WebSocketTryReceiveInternal(handle, nullptr, 0),
            kWebSocketReceiveEndOfMessage);
  EXPECT_EQ(WebSocketTryReceiveInternal(handle, nullptr, 0),
            kWebSocketReceiveWouldBlock);

  // Closed by the peer.
  ws->MarkPeerClosed(1000, "done");
  EXPECT_EQ(WebSocketTryReceiveInternal(handle, nullptr, 0),
            kWebSocketReceiveClosed);
  EXPECT_EQ(WebSocketGetCloseCodeInternal(handle), 1000);
  EXPECT_EQ(WebSocketGetCloseReasonInternal(handle), "done");
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCommonTest, ReceiveQueueBoundPausesAndResumesTheBackend) {
  int64_t handle = CreateOpenSocket("ws://127.0.0.1:9/receive-bound");
  auto ws = FindWebSocket(handle);
  ASSERT_NE(ws, nullptr);
  int resumes = 0;
  {
    std::lock_guard<std::mutex> lock(ws->mutex);
    ws->on_receive_space_available = [&resumes]() { ++resumes; };
  }

  // The fourth 1 MiB message reaches the 4 MiB bound.
  const size_t kMessage = 1024 * 1024;
  for (int i = 0; i < 3; ++i) {
    EXPECT_FALSE(ws->PushReceivedMessage(
        kWebSocketBinary, std::vector<uint8_t>(kMessage, 0x40 + i)));
  }
  EXPECT_TRUE(ws->PushReceivedMessage(kWebSocketBinary,
                                      std::vector<uint8_t>(kMessage, 0x43)));

  // The backend is resumed once, when the queue is down to 2 MiB.
  std::string message;
  int64_t whole_message = (static_cast<int64_t>(kMessage) << 8) |
                          kWebSocketReceiveEndOfMessage |
                          kWebSocketReceiveBinary;
  EXPECT_EQ(Receive(handle, static_cast<int32_t>(kMessage), &message),
            whole_message);
  EXPECT_EQ(resumes, 0);
  EXPECT_EQ(Receive(handle, static_cast<int32_t>(kMessage), &message),
            whole_message);
  EXPECT_EQ(resumes, 1);
  EXPECT_EQ(Receive(handle, static_cast<int32_t>(kMessage), &message),
            whole_message);
  EXPECT_EQ(Receive(handle, static_cast<int32_t>(kMessage), &message),
            whole_message);
  EXPECT_EQ(resumes, 1);
  ASSERT_EQ(message.size(), 4 * kMessage);
  EXPECT_EQ(message.front(), 0x40);
  EXPECT_EQ(message.back(), 0x43);
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCommonTest, ReceivedDataIsReadableBeforeTheMessageEnds) {
  DrainEvents();
  int64_t handle = CreateOpenSocket("ws://127.0.0.1:9/receive-stream");
  auto ws = FindWebSocket(handle);
  ASSERT_NE(ws, nullptr);
  auto push = [&ws](const std::string& text, bool end_of_message) {
    return ws->PushReceivedData(kWebSocketBinary,
                                reinterpret_cast<const uint8_t*>(text.data()),
                                text.size(), end_of_message);
  };
  const int64_t kBinary = kWebSocketReceiveBinary;
  const int64_t kEnd = kWebSocketReceiveEndOfMessage;

  // The first piece is readable although the message has not ended.
  std::string got;
  EXPECT_EQ(Receive(handle, 8, &got), kWebSocketReceiveWouldBlock);
  EXPECT_FALSE(push("abc", false));
  ExpectEvent(handle, kHttpEventWebSocketReceive);
  EXPECT_EQ(Receive(handle, 8, &got), (int64_t{3} << 8) | kBinary);
  EXPECT_EQ(got, "abc");

  // An empty piece that does not end the message adds nothing.
  EXPECT_EQ(Receive(handle, 8, &got), kWebSocketReceiveWouldBlock);
  EXPECT_FALSE(push("", false));
  ExpectNoEvent();

  // One read takes consecutive pieces of a message and stops at its end.
  EXPECT_FALSE(push("defgh", false));
  ExpectEvent(handle, kHttpEventWebSocketReceive);
  EXPECT_FALSE(push("ij", true));
  EXPECT_FALSE(push("next", true));
  EXPECT_EQ(Receive(handle, 6, &got), (int64_t{6} << 8) | kBinary);
  EXPECT_EQ(Receive(handle, 6, &got), (int64_t{1} << 8) | kBinary | kEnd);
  EXPECT_EQ(got, "abcdefghij");
  got.clear();
  EXPECT_EQ(Receive(handle, 6, &got), (int64_t{4} << 8) | kBinary | kEnd);
  EXPECT_EQ(got, "next");

  // An empty last piece ends the message.
  got.clear();
  EXPECT_FALSE(push("tail", false));
  EXPECT_FALSE(push("", true));
  EXPECT_EQ(Receive(handle, 4, &got), (int64_t{4} << 8) | kBinary);
  EXPECT_EQ(Receive(handle, 4, &got), kBinary | kEnd);
  EXPECT_EQ(got, "tail");
  EXPECT_EQ(Receive(handle, 4, &got), kWebSocketReceiveWouldBlock);

  // Pieces of one unfinished message count toward the queue bound.
  const std::string half(kMaxWebSocketReceiveQueueBytes / 2, 'x');
  EXPECT_FALSE(push(half, false));
  EXPECT_TRUE(push(half, false));
  WebSocketDestroyInternal(handle);
}

TEST(WebSocketCommonTest, PeerCloseIsReportedAfterQueuedMessages) {
  DrainEvents();
  int64_t handle = CreateOpenSocket("ws://127.0.0.1:9/peer-close");
  auto ws = FindWebSocket(handle);
  ASSERT_NE(ws, nullptr);

  // An armed reader is told about the message and, armed again, about the
  // peer's close.
  std::string none;
  EXPECT_EQ(Receive(handle, 32, &none), kWebSocketReceiveWouldBlock);
  EXPECT_FALSE(ws->PushReceivedMessage(kWebSocketText, Bytes("last words")));
  ExpectEvent(handle, kHttpEventWebSocketReceive);
  EXPECT_EQ(WebSocketTryReceiveInternal(handle, nullptr, 0), 0);
  EXPECT_EQ(WebSocketGetCloseCodeInternal(handle), 0);
  ws->MarkPeerClosed(4001, "server shutting down");
  ExpectNoEvent();
  // Anything after the peer's Close frame is dropped.
  EXPECT_FALSE(ws->PushReceivedMessage(kWebSocketText, Bytes("too late")));
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketCloseReceived);
  EXPECT_EQ(WebSocketPollOpenInternal(handle), 1);

  std::string got;
  EXPECT_EQ(Receive(handle, 32, &got),
            (10 << 8) | kWebSocketReceiveEndOfMessage);
  EXPECT_EQ(got, "last words");
  // The code and reason are readable as soon as "closed" is returned.
  EXPECT_EQ(Receive(handle, 32, &got), kWebSocketReceiveClosed);
  EXPECT_EQ(WebSocketGetCloseCodeInternal(handle), 4001);
  EXPECT_EQ(WebSocketGetCloseReasonInternal(handle), "server shutting down");
  EXPECT_EQ(Receive(handle, 32, &got), kWebSocketReceiveClosed);

  // The reply is sent only when the caller closes. Until the transport is
  // gone the socket then reports "nothing buffered" instead of "closed".
  EXPECT_EQ(ws->PopOutgoing().kind, WebSocketOperation::Outgoing::kNone);
  WebSocketCloseInternal(handle, 1000, "acknowledged");
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketCloseReceived);
  WebSocketOperation::Outgoing reply = ws->PopOutgoing();
  ASSERT_EQ(reply.kind, WebSocketOperation::Outgoing::kClose);
  EXPECT_EQ(reply.close_code, 1000);
  EXPECT_EQ(reply.close_reason, "acknowledged");
  EXPECT_EQ(ws->PopOutgoing().kind, WebSocketOperation::Outgoing::kNone);
  EXPECT_EQ(Receive(handle, 32, &got), kWebSocketReceiveWouldBlock);

  ws->MarkClosed();
  ExpectEvent(handle, kHttpEventWebSocketReceive);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketClosed);
  EXPECT_EQ(WebSocketPollOpenInternal(handle), -1);
  EXPECT_EQ(Receive(handle, 32, &got), kWebSocketReceiveClosed);
  EXPECT_EQ(WebSocketGetCloseCodeInternal(handle), 4001);
  EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorNone);
  WebSocketDestroyInternal(handle);

  // A Close frame without a status code is reported as 1005. A reader that
  // is waiting when it arrives gets the receive event.
  int64_t no_status = CreateOpenSocket("ws://127.0.0.1:9/no-status");
  EXPECT_EQ(Receive(no_status, 32, &none), kWebSocketReceiveWouldBlock);
  FindWebSocket(no_status)->MarkPeerClosed(kWebSocketCloseNoStatus, "");
  ExpectEvent(no_status, kHttpEventWebSocketReceive);
  EXPECT_EQ(Receive(no_status, 32, &none), kWebSocketReceiveClosed);
  EXPECT_EQ(WebSocketGetCloseCodeInternal(no_status), 1005);
  EXPECT_TRUE(WebSocketGetCloseReasonInternal(no_status).empty());
  WebSocketDestroyInternal(no_status);
}

TEST(WebSocketCommonTest, LocalCloseFollowsQueuedMessages) {
  DrainEvents();
  int64_t handle = CreateOpenSocket("ws://127.0.0.1:9/local-close");
  auto ws = FindWebSocket(handle);
  ASSERT_NE(ws, nullptr);
  int notifications = 0;
  {
    std::lock_guard<std::mutex> lock(ws->mutex);
    ws->on_outgoing_available = [&notifications]() { ++notifications; };
  }

  EXPECT_EQ(SendText(handle, "queued first", true), 1);
  EXPECT_EQ(SendText(handle, "never finished", false), 1);
  const std::string long_reason(130, 'r');
  WebSocketCloseInternal(handle, 1001, long_reason.c_str());
  EXPECT_EQ(notifications, 2);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketCloseSent);
  EXPECT_EQ(SendText(handle, "after close", true), -1);

  // Closing again changes nothing.
  WebSocketCloseInternal(handle, 1002, "second call");
  EXPECT_EQ(notifications, 2);

  // The queued message goes out, then one Close; the unfinished message is
  // dropped and the reason is cut to what fits a Close frame.
  WebSocketOperation::Outgoing message = ws->PopOutgoing();
  ASSERT_EQ(message.kind, WebSocketOperation::Outgoing::kMessage);
  EXPECT_EQ(Text(message.message.data), "queued first");
  WebSocketOperation::Outgoing close = ws->PopOutgoing();
  ASSERT_EQ(close.kind, WebSocketOperation::Outgoing::kClose);
  EXPECT_EQ(close.close_code, 1001);
  EXPECT_EQ(close.close_reason,
            std::string(kMaxWebSocketCloseReasonBytes, 'r'));
  EXPECT_EQ(ws->PopOutgoing().kind, WebSocketOperation::Outgoing::kNone);

  // The peer may still send messages before its own Close frame.
  std::string got;
  EXPECT_EQ(Receive(handle, 32, &got), kWebSocketReceiveWouldBlock);
  EXPECT_FALSE(ws->PushReceivedMessage(kWebSocketText, Bytes("still coming")));
  ExpectEvent(handle, kHttpEventWebSocketReceive);
  EXPECT_EQ(Receive(handle, 32, &got),
            (12 << 8) | kWebSocketReceiveEndOfMessage);
  EXPECT_EQ(got, "still coming");

  // The peer's Close frame posts the receive event to a waiting reader.
  // "Closed" is reported once the transport is gone, with the peer's code.
  EXPECT_EQ(Receive(handle, 32, &got), kWebSocketReceiveWouldBlock);
  ws->MarkPeerClosed(1000, "peer reason");
  ExpectEvent(handle, kHttpEventWebSocketReceive);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketCloseSent);
  EXPECT_EQ(Receive(handle, 32, &got), kWebSocketReceiveWouldBlock);
  ws->MarkClosed();
  ExpectEvent(handle, kHttpEventWebSocketReceive);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketClosed);
  EXPECT_EQ(Receive(handle, 32, &got), kWebSocketReceiveClosed);
  EXPECT_EQ(WebSocketGetCloseCodeInternal(handle), 1000);
  EXPECT_EQ(WebSocketGetCloseReasonInternal(handle), "peer reason");
  WebSocketDestroyInternal(handle);

  // Code 0 asks for a Close frame without a status code.
  int64_t bare = CreateOpenSocket("ws://127.0.0.1:9/bare-close");
  WebSocketCloseInternal(bare, 0, nullptr);
  WebSocketOperation::Outgoing bare_close = FindWebSocket(bare)->PopOutgoing();
  ASSERT_EQ(bare_close.kind, WebSocketOperation::Outgoing::kClose);
  EXPECT_EQ(bare_close.close_code, 0);
  EXPECT_TRUE(bare_close.close_reason.empty());
  WebSocketDestroyInternal(bare);

  // Truncation at 123 bytes never splits a multi-byte UTF-8 sequence.
  int64_t utf8 = CreateOpenSocket("ws://127.0.0.1:9/utf8-close");
  std::string utf8_reason(121, 'a');
  utf8_reason.append("\xE2\x82\xAC");  // 3-byte Euro sign at bytes 121..123.
  WebSocketCloseInternal(utf8, 1000, utf8_reason.c_str());
  WebSocketOperation::Outgoing utf8_close = FindWebSocket(utf8)->PopOutgoing();
  ASSERT_EQ(utf8_close.kind, WebSocketOperation::Outgoing::kClose);
  EXPECT_EQ(utf8_close.close_reason, std::string(121, 'a'));
  WebSocketDestroyInternal(utf8);

  // A 3-byte character that fits exactly in 123 bytes is kept whole.
  int64_t utf8_fit = CreateOpenSocket("ws://127.0.0.1:9/utf8-close-fit");
  std::string fit_reason(120, 'b');
  fit_reason.append("\xE2\x82\xAC");  // Ends cleanly at byte 123.
  fit_reason.push_back('z');
  WebSocketCloseInternal(utf8_fit, 1000, fit_reason.c_str());
  WebSocketOperation::Outgoing fit_close =
      FindWebSocket(utf8_fit)->PopOutgoing();
  ASSERT_EQ(fit_close.kind, WebSocketOperation::Outgoing::kClose);
  EXPECT_EQ(fit_close.close_reason, std::string(120, 'b') + "\xE2\x82\xAC");
  WebSocketDestroyInternal(utf8_fit);
}

TEST(WebSocketCommonTest, FailureAfterLocalCloseWakesTheReader) {
  DrainEvents();
  std::string got;

  // The transport fails before the peer answers the Close.
  int64_t unanswered = CreateOpenSocket("ws://127.0.0.1:9/close-unanswered");
  WebSocketCloseInternal(unanswered, 1000, "bye");
  EXPECT_EQ(Receive(unanswered, 32, &got), kWebSocketReceiveWouldBlock);
  FindWebSocket(unanswered)->MarkFailed("connection reset", kHttpErrorConnect);
  ExpectEvent(unanswered, kHttpEventWebSocketReceive);
  EXPECT_EQ(Receive(unanswered, 32, &got), kWebSocketReceiveError);
  EXPECT_EQ(WebSocketGetStateInternal(unanswered), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(unanswered), kHttpErrorConnect);
  WebSocketDestroyInternal(unanswered);

  // The transport fails after the peer's Close frame, with the reader armed
  // again in between.
  int64_t answered = CreateOpenSocket("ws://127.0.0.1:9/close-answered");
  auto ws = FindWebSocket(answered);
  ASSERT_NE(ws, nullptr);
  WebSocketCloseInternal(answered, 1001, "leaving");
  EXPECT_EQ(Receive(answered, 32, &got), kWebSocketReceiveWouldBlock);
  ws->MarkPeerClosed(1011, "peer error");
  ExpectEvent(answered, kHttpEventWebSocketReceive);
  EXPECT_EQ(Receive(answered, 32, &got), kWebSocketReceiveWouldBlock);
  ws->MarkFailed("timed out", kHttpErrorTimeout);
  ExpectEvent(answered, kHttpEventWebSocketReceive);
  EXPECT_EQ(Receive(answered, 32, &got), kWebSocketReceiveError);
  EXPECT_EQ(WebSocketGetStateInternal(answered), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(answered), kHttpErrorTimeout);
  ExpectNoEvent();
  WebSocketDestroyInternal(answered);
}

TEST(WebSocketCommonTest, FailureKeepsQueuedReceivedMessages) {
  DrainEvents();
  int64_t handle = CreateOpenSocket("ws://127.0.0.1:9/failure");
  auto ws = FindWebSocket(handle);
  ASSERT_NE(ws, nullptr);

  EXPECT_FALSE(ws->PushReceivedMessage(kWebSocketText, Bytes("unread")));
  EXPECT_EQ(SendText(handle, "unsent", true), 1);
  ws->MarkFailed("connection reset", kHttpErrorConnect);

  // Outgoing messages are dropped, while already-received messages stay
  // readable before the error is returned (K6).
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);
  std::string got;
  EXPECT_EQ(Receive(handle, 32, &got),
            (6 << 8) | kWebSocketReceiveEndOfMessage);
  EXPECT_EQ(got, "unread");
  EXPECT_EQ(Receive(handle, 32, &got), kWebSocketReceiveError);
  EXPECT_EQ(SendText(handle, "after failure", true), -1);
  EXPECT_EQ(ws->PopOutgoing().kind, WebSocketOperation::Outgoing::kNone);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(handle), kHttpErrorConnect);
  EXPECT_EQ(WebSocketGetErrorInternal(handle), "connection reset");

  // Later reports from the backend do not change the outcome.
  ws->MarkClosed();
  ws->MarkFailed("second failure", kHttpErrorTimeout);
  EXPECT_EQ(WebSocketGetStateInternal(handle), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorInternal(handle), "connection reset");
  ExpectNoEvent();
  WebSocketDestroyInternal(handle);

  // A failure wakes a blocked reader and a blocked writer.
  int64_t blocked = CreateOpenSocket("ws://127.0.0.1:9/failure-blocked");
  EXPECT_EQ(Receive(blocked, 32, &got), kWebSocketReceiveWouldBlock);
  std::vector<uint8_t> filler(kMaxWebSocketSendQueueBytes, 0x66);
  EXPECT_EQ(WebSocketTrySendInternal(blocked, kWebSocketBinary, filler.data(),
                                     static_cast<int32_t>(filler.size()), true),
            1);
  EXPECT_EQ(SendText(blocked, "blocked", true), 0);
  FindWebSocket(blocked)->MarkFailed("timed out", kHttpErrorTimeout);
  ExpectEvent(blocked, kHttpEventWebSocketReceive);
  ExpectEvent(blocked, kHttpEventWebSocketSendSpace);
  ExpectNoEvent();
  EXPECT_EQ(SendText(blocked, "after failure", true), -1);
  EXPECT_EQ(WebSocketGetErrorClassInternal(blocked), kHttpErrorTimeout);
  WebSocketDestroyInternal(blocked);
}

TEST(WebSocketCommonTest, DestroyLingersForQueuedCloseAndMessages) {
  DrainEvents();

  // Destroying a socket with a queued Close asks the backend to linger rather
  // than canceling, so the Close frame stays poppable (K5).
  int64_t closing = CreateOpenSocket("ws://127.0.0.1:9/destroy-closing");
  auto closing_ws = FindWebSocket(closing);
  ASSERT_NE(closing_ws, nullptr);
  int cancels = 0;
  int lingers = 0;
  {
    std::lock_guard<std::mutex> lock(closing_ws->mutex);
    closing_ws->on_cancel = [&cancels]() { ++cancels; };
    closing_ws->on_destroy_linger = [&lingers]() { ++lingers; };
  }
  WebSocketCloseInternal(closing, 1000, "goodbye");
  WebSocketDestroyInternal(closing);
  EXPECT_EQ(cancels, 0);
  EXPECT_EQ(lingers, 1);
  EXPECT_EQ(FindWebSocket(closing), nullptr);
  // Incoming messages after destroy are dropped without pausing.
  EXPECT_FALSE(closing_ws->PushReceivedMessage(kWebSocketText, Bytes("drop")));
  WebSocketOperation::Outgoing close_out = closing_ws->PopOutgoing();
  ASSERT_EQ(close_out.kind, WebSocketOperation::Outgoing::kClose);
  EXPECT_EQ(close_out.close_code, 1000);
  EXPECT_EQ(close_out.close_reason, "goodbye");

  // Destroying a socket with a whole message queued (and no Close requested)
  // queues a 1001 Close after it and lingers.
  int64_t sending = CreateOpenSocket("ws://127.0.0.1:9/destroy-sending");
  auto sending_ws = FindWebSocket(sending);
  ASSERT_NE(sending_ws, nullptr);
  int send_cancels = 0;
  int send_lingers = 0;
  {
    std::lock_guard<std::mutex> lock(sending_ws->mutex);
    sending_ws->on_cancel = [&send_cancels]() { ++send_cancels; };
    sending_ws->on_destroy_linger = [&send_lingers]() { ++send_lingers; };
  }
  EXPECT_EQ(SendText(sending, "last message", true), 1);
  WebSocketDestroyInternal(sending);
  EXPECT_EQ(send_cancels, 0);
  EXPECT_EQ(send_lingers, 1);
  WebSocketOperation::Outgoing msg_out = sending_ws->PopOutgoing();
  ASSERT_EQ(msg_out.kind, WebSocketOperation::Outgoing::kMessage);
  EXPECT_EQ(Text(msg_out.message.data), "last message");
  WebSocketOperation::Outgoing auto_close = sending_ws->PopOutgoing();
  ASSERT_EQ(auto_close.kind, WebSocketOperation::Outgoing::kClose);
  EXPECT_EQ(auto_close.close_code, 1001);

  // Destroying an idle open socket with nothing queued cancels immediately.
  int64_t idle = CreateOpenSocket("ws://127.0.0.1:9/destroy-idle");
  auto idle_ws = FindWebSocket(idle);
  ASSERT_NE(idle_ws, nullptr);
  int idle_cancels = 0;
  int idle_lingers = 0;
  {
    std::lock_guard<std::mutex> lock(idle_ws->mutex);
    idle_ws->on_cancel = [&idle_cancels]() { ++idle_cancels; };
    idle_ws->on_destroy_linger = [&idle_lingers]() { ++idle_lingers; };
  }
  WebSocketDestroyInternal(idle);
  EXPECT_EQ(idle_cancels, 1);
  EXPECT_EQ(idle_lingers, 0);
  {
    std::lock_guard<std::mutex> lock(idle_ws->mutex);
    EXPECT_EQ(idle_ws->state, kWebSocketAborted);
  }

  // Cancel and destroy on a closed socket leave it closed.
  int64_t closed = CreateOpenSocket("ws://127.0.0.1:9/destroy-closed");
  auto closed_ws = FindWebSocket(closed);
  ASSERT_NE(closed_ws, nullptr);
  closed_ws->MarkPeerClosed(1000, "bye");
  closed_ws->MarkClosed();
  WebSocketCancelInternal(closed);
  EXPECT_EQ(WebSocketGetStateInternal(closed), kWebSocketClosed);
  EXPECT_EQ(WebSocketGetErrorClassInternal(closed), kHttpErrorNone);
  WebSocketDestroyInternal(closed);
  WebSocketDestroyInternal(closed);
  {
    std::lock_guard<std::mutex> lock(closed_ws->mutex);
    EXPECT_EQ(closed_ws->state, kWebSocketClosed);
  }
  ExpectNoEvent();
}

TEST(WebSocketCommonTest, CancelWakesEveryWaiter) {
  DrainEvents();

  // A connecting socket waiting to open.
  int64_t connecting =
      WebSocketCreateInternal("ws://127.0.0.1:9/cancel-connecting", "", "", "");
  EXPECT_EQ(WebSocketPollOpenInternal(connecting), 0);
  WebSocketCancelInternal(connecting);
  ExpectEvent(connecting, kHttpEventWebSocketOpen);
  EXPECT_EQ(WebSocketPollOpenInternal(connecting), -1);
  EXPECT_EQ(WebSocketGetStateInternal(connecting), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(connecting), kHttpErrorCanceled);

  // An open socket with a blocked reader and a blocked writer.
  int64_t open = CreateOpenSocket("ws://127.0.0.1:9/cancel-open");
  auto ws = FindWebSocket(open);
  ASSERT_NE(ws, nullptr);
  int cancels = 0;
  {
    std::lock_guard<std::mutex> lock(ws->mutex);
    ws->on_cancel = [&cancels]() { ++cancels; };
  }
  std::string got;
  EXPECT_EQ(Receive(open, 8, &got), kWebSocketReceiveWouldBlock);
  std::vector<uint8_t> filler(kMaxWebSocketSendQueueBytes, 0x55);
  EXPECT_EQ(WebSocketTrySendInternal(open, kWebSocketBinary, filler.data(),
                                     static_cast<int32_t>(filler.size()), true),
            1);
  EXPECT_EQ(SendText(open, "blocked", true), 0);
  ExpectNoEvent();

  WebSocketCancelInternal(open);
  EXPECT_EQ(cancels, 1);
  ExpectEvent(open, kHttpEventWebSocketReceive);
  ExpectEvent(open, kHttpEventWebSocketSendSpace);
  ExpectNoEvent();
  EXPECT_EQ(Receive(open, 8, &got), kWebSocketReceiveError);
  EXPECT_EQ(SendText(open, "after cancel", true), -1);
  EXPECT_EQ(WebSocketGetStateInternal(open), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(open), kHttpErrorCanceled);

  // Canceling again, or a late report from the backend, changes nothing.
  WebSocketCancelInternal(open);
  ws->MarkFailed("late failure", kHttpErrorConnect);
  EXPECT_EQ(cancels, 1);
  EXPECT_EQ(WebSocketGetErrorClassInternal(open), kHttpErrorCanceled);

  // Closing a socket that never opened cancels it.
  int64_t closed_early =
      WebSocketCreateInternal("ws://127.0.0.1:9/close-early", "", "", "");
  WebSocketCloseInternal(closed_early, 1000, "never opened");
  EXPECT_EQ(WebSocketGetStateInternal(closed_early), kWebSocketAborted);
  EXPECT_EQ(WebSocketGetErrorClassInternal(closed_early), kHttpErrorCanceled);

  WebSocketDestroyInternal(connecting);
  WebSocketDestroyInternal(open);
  WebSocketDestroyInternal(closed_early);
}

TEST(WebSocketCommonTest, CancelAllRequestsAbortsWebSockets) {
  DrainEvents();
  int64_t connecting =
      WebSocketCreateInternal("ws://127.0.0.1:9/all-connecting", "", "", "");
  int64_t open = CreateOpenSocket("ws://127.0.0.1:9/all-open");
  auto connecting_ws = FindWebSocket(connecting);
  auto open_ws = FindWebSocket(open);
  ASSERT_NE(connecting_ws, nullptr);
  ASSERT_NE(open_ws, nullptr);
  std::string got;
  EXPECT_EQ(Receive(open, 8, &got), kWebSocketReceiveWouldBlock);

  HttpCancelAllRequestsInternal();

  EXPECT_EQ(FindWebSocket(connecting), nullptr);
  EXPECT_EQ(FindWebSocket(open), nullptr);
  for (const auto& ws : {connecting_ws, open_ws}) {
    std::lock_guard<std::mutex> lock(ws->mutex);
    EXPECT_EQ(ws->state, kWebSocketAborted);
    EXPECT_EQ(ws->error_class, kHttpErrorCanceled);
  }
  // The armed reader is told, then the pump wake-up reports "no event".
  ExpectEvent(open, kHttpEventWebSocketReceive);
  ExpectNoEvent();
}

TEST(WebSocketCommonTest, KeepaliveAndCloseTimeoutsHaveExpectedDefaults) {
  EXPECT_EQ(WebSocketKeepaliveInterval(), std::chrono::seconds(45));
  SetWebSocketKeepaliveIntervalForTesting(std::chrono::milliseconds(70));
  EXPECT_EQ(WebSocketKeepaliveInterval(), std::chrono::milliseconds(70));
  SetWebSocketKeepaliveIntervalForTesting(
      std::chrono::seconds(kWebSocketKeepaliveSeconds));

  EXPECT_EQ(WebSocketPongTimeout(), std::chrono::seconds(20));
  SetWebSocketPongTimeoutForTesting(std::chrono::milliseconds(85));
  EXPECT_EQ(WebSocketPongTimeout(), std::chrono::milliseconds(85));
  SetWebSocketPongTimeoutForTesting(
      std::chrono::seconds(kWebSocketPongTimeoutSeconds));

  EXPECT_EQ(WebSocketCloseReplyTimeout(), std::chrono::seconds(5));
  SetWebSocketCloseReplyTimeoutForTesting(std::chrono::milliseconds(95));
  EXPECT_EQ(WebSocketCloseReplyTimeout(), std::chrono::milliseconds(95));
  SetWebSocketCloseReplyTimeoutForTesting(
      std::chrono::seconds(kWebSocketCloseReplyTimeoutSeconds));

  EXPECT_EQ(WebSocketDestroyLingerTimeout(), std::chrono::seconds(2));
  SetWebSocketDestroyLingerTimeoutForTesting(std::chrono::milliseconds(105));
  EXPECT_EQ(WebSocketDestroyLingerTimeout(), std::chrono::milliseconds(105));
  SetWebSocketDestroyLingerTimeoutForTesting(
      std::chrono::seconds(kWebSocketDestroyLingerSeconds));
}

TEST(WebSocketCommonTest, BridgeReturnsPeerTextAsValidUtf8) {
  int64_t closed =
      WebSocketCreateInternal("ws://127.0.0.1:9/latin1", "", "", "");
  auto ws = FindWebSocket(closed);
  ASSERT_NE(ws, nullptr);
  ws->MarkOpen("chat\xE9");
  EXPECT_EQ(WebSocketGetSubprotocolInternal(closed), "chat\xC3\xA9");
  ws->MarkPeerClosed(1000, "au revoir \xE0 tous");
  EXPECT_EQ(WebSocketGetCloseReasonInternal(closed), "au revoir \xC3\xA0 tous");
  WebSocketDestroyInternal(closed);

  int64_t failed = CreateOpenSocket("ws://127.0.0.1:9/latin1-error");
  FindWebSocket(failed)->MarkFailed("reset by \xFF", kHttpErrorConnect);
  EXPECT_EQ(WebSocketGetErrorInternal(failed), "reset by \xC3\xBF");
  WebSocketDestroyInternal(failed);
}

}  // namespace
}  // namespace http
}  // namespace firebase
