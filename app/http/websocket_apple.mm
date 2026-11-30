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

// WebSocket backend for iOS and tvOS on `NSURLSessionWebSocketTask`.

#import <Foundation/Foundation.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/http/http_transport.h"
#include "app/http/http_transport_apple_internal.h"
#include "app/http/websocket.h"

#if !__has_feature(objc_arc)
#error "websocket_apple.mm requires Objective-C ARC (-fobjc-arc)."
#endif

namespace firebase {
namespace http {
namespace {

NSString* ToNSString(std::string_view s) {
  NSString* ns = [[NSString alloc] initWithBytes:s.data()
                                          length:s.size()
                                        encoding:NSUTF8StringEncoding];
  if (ns == nil) {
    ns = [[NSString alloc] initWithBytes:s.data()
                                  length:s.size()
                                encoding:NSISOLatin1StringEncoding];
  }
  return ns != nil ? ns : @"";
}

std::string FromNSString(NSString* ns) {
  if (ns == nil) {
    return std::string();
  }
  const char* utf8 = [ns UTF8String];
  return utf8 != nullptr ? std::string(utf8) : std::string();
}

}  // namespace
}  // namespace http
}  // namespace firebase

// Runs one WebSocket on its own NSURLSession. The session's delegate queue is
// serial. Everything that changes after `init` is used only on that queue: by
// the delegate callbacks, by the completion handlers NSURLSession calls there,
// and by the work the four methods below schedule. Those four methods may be
// called from any thread and return at once.
@interface FIRFirebaseHttpWebSocketDelegate : NSObject <NSURLSessionWebSocketDelegate>
- (instancetype)initWithOperation:(std::shared_ptr<firebase::http::WebSocketOperation>)ws
                    configuration:(NSURLSessionConfiguration*)configuration
                          request:(NSURLRequest*)request;
- (void)start;
- (void)outgoingAvailable;
- (void)receiveSpaceAvailable;
- (void)cancel;
@end

@implementation FIRFirebaseHttpWebSocketDelegate {
  std::shared_ptr<firebase::http::WebSocketOperation> _ws;
  NSOperationQueue* _queue;
  NSURLSessionConfiguration* _configuration;
  NSURLRequest* _request;
  // The session retains this object until it is invalidated, which `teardown`
  // does on every path that ends the socket.
  NSURLSession* _session;
  NSURLSessionWebSocketTask* _task;
  // Last traffic in either direction, for the keepalive ping.
  std::chrono::steady_clock::time_point _lastActivity;
  bool _opened;
  // A `sendMessage:` or `receiveMessage` completion handler is outstanding.
  bool _sending;
  bool _receiving;
  // `PushReceivedMessage` asked to stop reading.
  bool _receivePaused;
  // A receive failed: NSURLSession has nothing more to deliver.
  bool _receiveEnded;
  // The caller's Close was taken from `PopOutgoing`.
  bool _localCloseSent;
  // The peer's Close is known. It is reported with `MarkPeerClosed` only after
  // the messages that arrived before it.
  bool _peerCloseReceived;
  int32_t _peerCloseCode;
  std::string _peerCloseReason;
  // `MarkPeerClosed` was called.
  bool _peerCloseReported;
  bool _taskCompleted;
  // The operation has its final state and the session is invalidated.
  bool _finished;
}

- (instancetype)initWithOperation:(std::shared_ptr<firebase::http::WebSocketOperation>)ws
                    configuration:(NSURLSessionConfiguration*)configuration
                          request:(NSURLRequest*)request {
  self = [super init];
  if (self != nil) {
    _ws = std::move(ws);
    _configuration = configuration;
    _request = [request copy];
    _queue = [[NSOperationQueue alloc] init];
    _queue.name = @"com.google.firebase.http.websocket";
    _queue.maxConcurrentOperationCount = 1;
    _queue.qualityOfService = NSQualityOfServiceUserInitiated;
  }
  return self;
}

// Entry points. Any thread; each only schedules work on the delegate queue.

- (void)start {
  [_queue addOperationWithBlock:^{
    [self startOnQueue];
  }];
}

- (void)outgoingAvailable {
  [_queue addOperationWithBlock:^{
    [self drainOutgoing];
  }];
}

- (void)receiveSpaceAvailable {
  [_queue addOperationWithBlock:^{
    self->_receivePaused = false;
    [self receiveNext];
  }];
}

- (void)cancel {
  [_queue addOperationWithBlock:^{
    if (!self->_finished) {
      [self teardown];
    }
  }];
}

- (void)keepaliveTimerFired {
  [_queue addOperationWithBlock:^{
    [self checkKeepalive];
  }];
}

// Everything below runs on the delegate queue.

- (void)startOnQueue {
  if (_finished) {
    return;  // Canceled before the session was created.
  }
  _session = [NSURLSession sessionWithConfiguration:_configuration
                                           delegate:self
                                      delegateQueue:_queue];
  _task = [_session webSocketTaskWithRequest:_request];
  _task.maximumMessageSize = static_cast<NSInteger>(firebase::http::kMaxWebSocketMessageBytes);
  [_task resume];
}

// Drops the transport. The caller has already given the operation its final
// state, so every later callback returns on `_finished`.
- (void)teardown {
  _finished = true;
  [_session invalidateAndCancel];
  _session = nil;
  _task = nil;
}

- (void)failWithMessage:(std::string_view)message
             errorClass:(firebase::http::HttpErrorClass)errorClass {
  _ws->MarkFailed(message, errorClass);
  [self teardown];
}

// The socket is closed once both Close frames were exchanged and the task
// has ended.
- (void)finishIfClosed {
  if (!_finished && _peerCloseReported && _localCloseSent && _taskCompleted) {
    _ws->MarkClosed();
    [self teardown];
  }
}

- (void)recordPeerCloseCode:(NSURLSessionWebSocketCloseCode)code reason:(NSData*)reason {
  _peerCloseReceived = true;
  _peerCloseCode = code > 0 ? static_cast<int32_t>(code) : firebase::http::kWebSocketCloseNoStatus;
  _peerCloseReason.clear();
  if (reason.length > 0) {
    _peerCloseReason.assign(static_cast<const char*>(reason.bytes), reason.length);
  }
}

// Reports the recorded Close once. Shared code drops messages pushed after
// this, so it is called only when no more can arrive.
- (void)reportPeerClose {
  if (_finished || _peerCloseReported) {
    return;
  }
  _peerCloseReported = true;
  _ws->MarkPeerClosed(_peerCloseCode, _peerCloseReason);
  [self finishIfClosed];
}

- (void)receiveNext {
  if (_finished || _receiving || _receivePaused || _receiveEnded || _taskCompleted) {
    return;
  }
  _receiving = true;
  __weak FIRFirebaseHttpWebSocketDelegate* weakSelf = self;
  [_task receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage* message,
                                               NSError* error) {
    [weakSelf didReceiveMessage:message error:error];
  }];
}

- (void)didReceiveMessage:(NSURLSessionWebSocketMessage*)message error:(NSError*)error {
  _receiving = false;
  if (_finished) {
    return;
  }
  if (error != nil || message == nil) {
    // Nothing more to read. If the peer closed, every message before its
    // Close is queued now. Otherwise the task is ending and
    // `didCompleteWithError` reports why; failing here could turn a clean
    // close into an error.
    _receiveEnded = true;
    if (_peerCloseReceived) {
      [self reportPeerClose];
    }
    return;
  }
  _lastActivity = std::chrono::steady_clock::now();

  firebase::http::WebSocketMessageType type = firebase::http::kWebSocketBinary;
  NSData* payload = message.data;
  if (message.type == NSURLSessionWebSocketMessageTypeString) {
    type = firebase::http::kWebSocketText;
    payload = [message.string dataUsingEncoding:NSUTF8StringEncoding];
  }
  std::vector<uint8_t> bytes;
  if (payload.length > 0) {
    const auto* first = static_cast<const uint8_t*>(payload.bytes);
    bytes.assign(first, first + payload.length);
  }

  // Ask for the next message only after this one is queued, and not at all
  // while the receive queue is full: `receiveSpaceAvailable` resumes.
  _receivePaused = _ws->PushReceivedMessage(type, std::move(bytes));
  [self receiveNext];
}

- (void)drainOutgoing {
  // One message at a time: the next is taken when the previous send completes.
  while (!_finished && !_sending && !_localCloseSent) {
    auto out = _ws->PopOutgoing();
    if (out.kind == firebase::http::WebSocketOperation::Outgoing::kNone) {
      return;
    }
    if (out.kind == firebase::http::WebSocketOperation::Outgoing::kClose) {
      _localCloseSent = true;
      if (!_taskCompleted) {
        // RFC 6455 section 7.4.1 forbids sending 1005 (No Status Received) on
        // the wire, and NSURLSessionWebSocketTask requires a wire-valid close
        // code. Fall back to Normal Closure (1000) with no reason when the
        // caller did not supply a wire-valid status code.
        NSURLSessionWebSocketCloseCode code = NSURLSessionWebSocketCloseCodeNormalClosure;
        NSData* reason = nil;
        if (out.close_code > 0 && out.close_code != firebase::http::kWebSocketCloseNoStatus) {
          code = static_cast<NSURLSessionWebSocketCloseCode>(out.close_code);
          if (!out.close_reason.empty()) {
            reason = [NSData dataWithBytes:out.close_reason.data()
                                    length:out.close_reason.size()];
          }
        }
        [_task cancelWithCloseCode:code reason:reason];
      }
      [self finishIfClosed];
      return;
    }
    if (_taskCompleted) {
      // The peer closed and the transport is gone: only the caller's Close is
      // still awaited.
      continue;
    }

    const std::vector<uint8_t>& data = out.message.data;
    NSURLSessionWebSocketMessage* message = nil;
    if (out.message.type == firebase::http::kWebSocketText) {
      NSString* text = @"";
      if (!data.empty()) {
        text = [[NSString alloc] initWithBytes:data.data()
                                        length:data.size()
                                      encoding:NSUTF8StringEncoding];
      }
      if (text == nil) {
        [self failWithMessage:"WebSocket text message is not valid UTF-8."
                   errorClass:firebase::http::kHttpErrorOther];
        return;
      }
      message = [[NSURLSessionWebSocketMessage alloc] initWithString:text];
    } else {
      NSData* binary = [NSData data];
      if (!data.empty()) {
        binary = [NSData dataWithBytes:data.data() length:data.size()];
      }
      message = [[NSURLSessionWebSocketMessage alloc] initWithData:binary];
    }
    _sending = true;
    __weak FIRFirebaseHttpWebSocketDelegate* weakSelf = self;
    [_task sendMessage:message
        completionHandler:^(NSError* error) {
          [weakSelf didSendWithError:error];
        }];
  }
}

- (void)didSendWithError:(NSError*)error {
  _sending = false;
  if (_finished) {
    return;
  }
  if (error == nil) {
    _lastActivity = std::chrono::steady_clock::now();
  }
  // After an error the task is ending and `didCompleteWithError` reports why.
  // Keep draining so that the caller's Close is still taken.
  [self drainOutgoing];
}

- (void)scheduleKeepaliveAfter:(std::chrono::milliseconds)delay {
  __weak FIRFirebaseHttpWebSocketDelegate* weakSelf = self;
  int64_t delay_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(delay).count();
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay_ns),
                 dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                   [weakSelf keepaliveTimerFired];
                 });
}

// Sends a ping when nothing was sent or received for the keepalive interval.
// One timer is pending at a time; it stops once either side has closed.
- (void)checkKeepalive {
  if (_finished || _localCloseSent || _peerCloseReceived) {
    return;
  }
  std::chrono::milliseconds interval = firebase::http::WebSocketKeepaliveInterval();
  auto now = std::chrono::steady_clock::now();
  auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(now - _lastActivity);
  if (idle < interval) {
    [self scheduleKeepaliveAfter:interval - idle];
    return;
  }
  _lastActivity = now;
  __weak FIRFirebaseHttpWebSocketDelegate* weakSelf = self;
  [_task sendPingWithPongReceiveHandler:^(NSError* error) {
    [weakSelf didReceivePongWithError:error];
  }];
  [self scheduleKeepaliveAfter:interval];
}

- (void)didReceivePongWithError:(NSError*)error {
  if (_finished) {
    return;
  }
  if (error == nil) {
    _lastActivity = std::chrono::steady_clock::now();
    return;
  }
  // A ping also fails when the socket is closing; that is not a lost
  // connection.
  if (_localCloseSent || _peerCloseReceived ||
      _task.closeCode != NSURLSessionWebSocketCloseCodeInvalid) {
    return;
  }
  std::string message = "WebSocket keepalive ping failed: " +
                        firebase::http::FromNSString(error.localizedDescription);
  [self failWithMessage:message errorClass:firebase::http::kHttpErrorConnect];
}

- (void)URLSession:(NSURLSession*)session
          webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
    didOpenWithProtocol:(NSString*)subprotocol {
  if (_finished) {
    return;
  }
  _opened = true;
  _lastActivity = std::chrono::steady_clock::now();
  _ws->MarkOpen(firebase::http::FromNSString(subprotocol));
  [self receiveNext];
  [self scheduleKeepaliveAfter:firebase::http::WebSocketKeepaliveInterval()];
}

- (void)URLSession:(NSURLSession*)session
       webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
    didCloseWithCode:(NSURLSessionWebSocketCloseCode)closeCode
              reason:(NSData*)reason {
  if (_finished || _peerCloseReceived) {
    return;
  }
  [self recordPeerCloseCode:closeCode reason:reason];
  // Messages that arrived before the Close may still be unread. Report the
  // Close when the receive loop finds nothing more: when the outstanding
  // receive fails, when the one started here fails, or, if the loop is paused,
  // when the one started on resume fails. Task completion is the fallback.
  if (_receiveEnded) {
    [self reportPeerClose];
  } else {
    [self receiveNext];
  }
}

- (void)URLSession:(NSURLSession*)session
                          task:(NSURLSessionTask*)task
    willPerformHTTPRedirection:(NSHTTPURLResponse*)response
                    newRequest:(NSURLRequest*)request
             completionHandler:(void (^)(NSURLRequest* _Nullable))handler {
  // No backend follows redirects. Refusing makes the 3xx the handshake
  // response, which fails the handshake below.
  handler(nil);
}

- (void)URLSession:(NSURLSession*)session
                    task:(NSURLSessionTask*)task
    didCompleteWithError:(NSError*)error {
  if (_finished) {
    return;
  }
  _taskCompleted = true;
  if (!_peerCloseReceived && _localCloseSent) {
    // NSURLSession does not always report the peer's Close after ours was
    // sent. The task ending after our Close is a clean close; take the code
    // and reason from the task when it has them.
    NSURLSessionWebSocketCloseCode code = _task.closeCode;
    NSData* reason = code != NSURLSessionWebSocketCloseCodeInvalid ? _task.closeReason : nil;
    [self recordPeerCloseCode:code reason:reason];
  }
  if (_peerCloseReceived) {
    // A Close was exchanged, so however the task ended this is a close, not a
    // failure. Nothing more can be read or sent: report the peer's Close if
    // the receive loop has not, and take what the caller queued, up to its
    // Close.
    [self reportPeerClose];
    _sending = false;
    [self drainOutgoing];
    [self finishIfClosed];
    return;
  }

  NSInteger handshake_status = 0;
  if (!_opened && [task.response isKindOfClass:[NSHTTPURLResponse class]]) {
    handshake_status = static_cast<NSHTTPURLResponse*>(task.response).statusCode;
  }
  if (handshake_status != 0 && handshake_status != 101) {
    std::string message = "WebSocket handshake failed with HTTP status " +
                          std::to_string(handshake_status) + ".";
    [self failWithMessage:message errorClass:firebase::http::kHttpErrorOther];
  } else if (error != nil) {
    std::string message = firebase::http::FromNSString(error.localizedDescription);
    [self failWithMessage:message errorClass:firebase::http::ClassifyNSError(error)];
  } else {
    [self failWithMessage:"WebSocket connection ended without a Close frame from the peer."
               errorClass:firebase::http::kHttpErrorConnect];
  }
}

@end

namespace firebase {
namespace http {

void StartPlatformWebSocket(const std::shared_ptr<WebSocketOperation>& ws) {
  @autoreleasepool {
    NSURL* url = [NSURL URLWithString:ToNSString(ws->url)];
    NSString* scheme = url.scheme.lowercaseString;
    if (![scheme isEqualToString:@"ws"] && ![scheme isEqualToString:@"wss"]) {
      ws->MarkFailed("Unsupported URI scheme; only ws and wss are allowed.",
                     kHttpErrorInvalidRequest);
      return;
    }
    if (url.user != nil || url.password != nil) {
      ws->MarkFailed("Request URL must not contain user information.", kHttpErrorInvalidRequest);
      return;
    }

    NSURLSessionConfiguration* config = MakeBaseSessionConfig();
    if (!ws->proxy_url.empty()) {
      NSDictionary* proxy = MakeProxyDictionary(ws->proxy_url);
      if (proxy == nil) {
        ws->MarkFailed("Invalid or unsupported proxy URL.", kHttpErrorInvalidRequest);
        return;
      }
      config.connectionProxyDictionary = proxy;
    }

    NSMutableURLRequest* request = [NSMutableURLRequest requestWithURL:url];
    for (const auto& header : ws->request_headers) {
      // A new request has no fields, so this keeps repeated names as a list.
      [request addValue:ToNSString(header.second) forHTTPHeaderField:ToNSString(header.first)];
    }
    if (!ws->subprotocols.empty()) {
      std::string offered;
      for (const std::string& subprotocol : ws->subprotocols) {
        if (!offered.empty()) {
          offered += ", ";
        }
        offered += subprotocol;
      }
      [request setValue:ToNSString(offered) forHTTPHeaderField:@"Sec-WebSocket-Protocol"];
    }

    FIRFirebaseHttpWebSocketDelegate* delegate =
        [[FIRFirebaseHttpWebSocketDelegate alloc] initWithOperation:ws
                                                      configuration:config
                                                            request:request];
    // The hooks hold the delegate weakly: the operation is owned by the
    // delegate, so a strong reference would be a cycle.
    __weak FIRFirebaseHttpWebSocketDelegate* weak_delegate = delegate;
    bool connecting = false;
    {
      // Checked under `mutex` so that a cancel either finds `on_cancel` or
      // prevents the start.
      std::lock_guard<std::mutex> lock(ws->mutex);
      connecting = ws->state == kWebSocketConnecting;
      if (connecting) {
        ws->on_outgoing_available = [weak_delegate]() { [weak_delegate outgoingAvailable]; };
        ws->on_receive_space_available = [weak_delegate]() {
          [weak_delegate receiveSpaceAvailable];
        };
        ws->on_cancel = [weak_delegate]() { [weak_delegate cancel]; };
      }
    }
    if (connecting) {
      [delegate start];
    }
  }
}

}  // namespace http
}  // namespace firebase
