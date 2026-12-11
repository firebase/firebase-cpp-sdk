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

#include <cerrno>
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

// Whether `error`, or an error it wraps, is POSIX EMSGSIZE: what a receive is
// expected to fail with when a message exceeds `maximumMessageSize`.
bool IsMessageTooBigError(NSError* error) {
  for (int depth = 0; error != nil && depth < 6; ++depth) {
    if ([error.domain isEqualToString:NSPOSIXErrorDomain] && error.code == EMSGSIZE) {
      return true;
    }
    error = error.userInfo[NSUnderlyingErrorKey];
  }
  return false;
}

}  // namespace
}  // namespace http
}  // namespace firebase

// Runs one WebSocket on its own NSURLSession. The session's delegate queue is
// serial. Everything that changes after `init` is used only on that queue: by
// the delegate callbacks, by the completion handlers NSURLSession calls there,
// and by the work the five methods below schedule. Those five methods may be
// called from any thread and return at once.
@interface FIRFirebaseHttpWebSocketDelegate : NSObject <NSURLSessionWebSocketDelegate>
- (instancetype)initWithOperation:(std::shared_ptr<firebase::http::WebSocketOperation>)ws
                    configuration:(NSURLSessionConfiguration*)configuration
                          request:(NSURLRequest*)request;
- (void)start;
- (void)outgoingAvailable;
- (void)receiveSpaceAvailable;
- (void)cancel;
- (void)destroyLinger;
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
  // The keepalive ping sent at `_pingSentAt` was not answered yet, by its pong
  // or by a message.
  bool _awaitingPong;
  std::chrono::steady_clock::time_point _pingSentAt;
  bool _opened;
  // A `sendMessage:` or `receiveMessage` completion handler is outstanding.
  bool _sending;
  bool _receiving;
  // `PushReceivedMessage` asked to stop reading.
  bool _receivePaused;
  // A receive failed: NSURLSession has nothing more to deliver.
  bool _receiveEnded;
  // A send or receive failed while no Close frame was known. Unless the peer's
  // Close turns up after all, the connection was lost, for this reason.
  bool _transportErrorSeen;
  std::string _transportErrorMessage;
  firebase::http::HttpErrorClass _transportErrorClass;
  // The caller's Close was taken from `PopOutgoing` and handed to the task.
  // The wait for the peer's answer ends at `_closeReplyDeadline`.
  bool _localCloseSent;
  std::chrono::steady_clock::time_point _closeReplyDeadline;
  // The peer's Close is known. It is reported with `MarkPeerClosed` only after
  // the messages that arrived before it.
  bool _peerCloseReceived;
  int32_t _peerCloseCode;
  std::string _peerCloseReason;
  // `MarkPeerClosed` was called.
  bool _peerCloseReported;
  // The task has ended, with `_completionError` if it failed.
  bool _taskCompleted;
  NSError* _completionError;
  // The handle was destroyed while there was still something to send.
  bool _lingering;
  std::chrono::steady_clock::time_point _lingerDeadline;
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
    // The peer could not be heard while reading was paused, so the wait for a
    // pong starts over.
    self->_pingSentAt = std::chrono::steady_clock::now();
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

- (void)destroyLinger {
  [_queue addOperationWithBlock:^{
    [self startLinger];
  }];
}

- (void)keepaliveTimerFired {
  [_queue addOperationWithBlock:^{
    [self checkKeepalive];
  }];
}

- (void)settleTimerFired {
  [_queue addOperationWithBlock:^{
    [self settleDeadlineReached];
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
  // NSURLSession buffers a whole message before delivering it and fails the
  // receive above `maximumMessageSize`, 1 MiB unless raised. Use the limit
  // every backend enforces.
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
  _completionError = nil;
}

- (void)failWithMessage:(std::string_view)message
             errorClass:(firebase::http::HttpErrorClass)errorClass {
  _ws->MarkFailed(message, errorClass);
  [self teardown];
}

// A message above the limit arrived: report the same failure as the curl
// backend and ask the task to tell the peer why.
- (void)failMessageTooBig {
  [_task cancelWithCloseCode:NSURLSessionWebSocketCloseCodeMessageTooBig
                      reason:[@"Message too big" dataUsingEncoding:NSUTF8StringEncoding]];
  [self failWithMessage:firebase::http::kWebSocketMessageTooBigError
             errorClass:firebase::http::kHttpErrorOther];
}

// The socket is closed once the peer's Close was reported and the task has
// ended. The caller's own Close is not awaited: with the transport gone it
// cannot be sent, and a closed socket refuses further messages instead of
// accepting what it cannot send.
- (void)finishIfClosed {
  if (!_finished && _peerCloseReported && _taskCompleted) {
    _ws->MarkClosed();
    [self teardown];
  }
}

// Notes a send or receive error seen while no Close frame is known. The peer's
// Close or the end of the task normally follows and decides how the socket
// ended; if neither does, `settleDeadlineReached` fails the socket.
- (void)recordTransportError:(NSError*)error {
  if (_transportErrorSeen || _localCloseSent || _peerCloseReceived) {
    return;
  }
  _transportErrorSeen = true;
  _transportErrorClass = firebase::http::kHttpErrorConnect;
  _transportErrorMessage = "WebSocket connection was lost.";
  if (error != nil) {
    _transportErrorClass = firebase::http::ClassifyNSError(error);
    _transportErrorMessage = firebase::http::FromNSString(error.localizedDescription);
  }
  [self scheduleSettleCheckAfter:firebase::http::WebSocketCloseReplyTimeout()];
}

- (void)scheduleSettleCheckAfter:(std::chrono::milliseconds)delay {
  __weak FIRFirebaseHttpWebSocketDelegate* weakSelf = self;
  int64_t delay_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(delay).count();
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay_ns),
                 dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                   [weakSelf settleTimerFired];
                 });
}

// A wait ran out: for the peer's answer to our Close, for the task to end
// after a send or receive error, or for the receive that was outstanding when
// the task ended. Ends the socket with what is known by now.
- (void)settleDeadlineReached {
  if (_finished) {
    return;
  }
  if (_taskCompleted) {
    // The outstanding receive never completed.
    _receiving = false;
    [self finishCompletedTask];
    return;
  }
  if (_lingering && !_localCloseSent) {
    auto now = std::chrono::steady_clock::now();
    if (now < _lingerDeadline) {
      std::chrono::milliseconds remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(_lingerDeadline - now) +
          std::chrono::milliseconds(1);
      [self scheduleSettleCheckAfter:remaining];
      return;
    }
    [self failWithMessage:"WebSocket lingered past destroy deadline."
               errorClass:firebase::http::kHttpErrorTimeout];
    return;
  }
  if (_localCloseSent) {
    auto now = std::chrono::steady_clock::now();
    if (now < _closeReplyDeadline) {
      // This timer was set for another wait: come back when this one ends.
      std::chrono::milliseconds remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(_closeReplyDeadline - now) +
          std::chrono::milliseconds(1);
      [self scheduleSettleCheckAfter:remaining];
      return;
    }
    if (_peerCloseReceived) {
      // Both Close frames were exchanged, but the task did not end by itself.
      [self reportPeerClose];
      _ws->MarkClosed();
      [self teardown];
      return;
    }
  } else if (_peerCloseReceived) {
    // The caller's Close is awaited, for as long as that takes.
    return;
  }
  // The task is still running, but a send or receive failed or the peer did
  // not answer our Close.
  if (_transportErrorSeen) {
    [self failWithMessage:_transportErrorMessage errorClass:_transportErrorClass];
  } else if (_localCloseSent) {
    [self failWithMessage:"WebSocket connection ended without a Close frame from the peer."
               errorClass:firebase::http::kHttpErrorConnect];
  }
}

// The handle was destroyed while a Close or whole messages were still to be
// sent (`on_destroy_linger`). Nobody reads this socket's state any more: what
// `PopOutgoing` returns is sent, the peer gets a short time to answer the
// Close, and the transport is dropped.
- (void)startLinger {
  if (_finished) {
    return;
  }
  if (!_opened) {
    // Nothing can be queued for sending before the socket is open.
    [self failWithMessage:"WebSocket was destroyed before it opened."
               errorClass:firebase::http::kHttpErrorCanceled];
    return;
  }
  _lingering = true;
  auto now = std::chrono::steady_clock::now();
  std::chrono::milliseconds max_linger = firebase::http::WebSocketDestroyLingerTimeout() +
                                         firebase::http::WebSocketCloseReplyTimeout();
  _lingerDeadline = now + max_linger;
  if (_localCloseSent) {
    // Our Close is already out: shorten the wait for the peer's answer.
    std::chrono::milliseconds reply_wait = firebase::http::WebSocketDestroyLingerTimeout();
    auto deadline = now + reply_wait;
    if (deadline < _closeReplyDeadline) {
      _closeReplyDeadline = deadline;
    }
    [self scheduleSettleCheckAfter:reply_wait];
  } else {
    // Bound total linger time even if outgoing messages stall on a dead socket.
    [self scheduleSettleCheckAfter:max_linger];
  }
  // The shared code drops received messages from here on, so reading never
  // has to pause. It goes on so that the peer's Close is seen.
  _receivePaused = false;
  [self receiveNext];
  [self drainOutgoing];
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
  [_task
      receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage* message, NSError* error) {
        [weakSelf didReceiveMessage:message error:error];
      }];
}

- (void)didReceiveMessage:(NSURLSessionWebSocketMessage*)message error:(NSError*)error {
  _receiving = false;
  if (_finished) {
    return;
  }
  if (error != nil || message == nil) {
    // Nothing more to read.
    _receiveEnded = true;
    if (!_peerCloseReceived && firebase::http::IsMessageTooBigError(error)) {
      [self failMessageTooBig];
      return;
    }
    if (_taskCompleted) {
      // The task ended while this receive was outstanding.
      [self finishCompletedTask];
    } else if (_peerCloseReceived) {
      // Every message before the peer's Close is queued now.
      [self reportPeerClose];
    } else {
      // Failing here could turn a clean close into an error: the peer's Close
      // may be reported right after this.
      [self recordTransportError:error];
    }
    return;
  }
  _lastActivity = std::chrono::steady_clock::now();
  _awaitingPong = false;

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
  if (_taskCompleted) {
    // The task ended while this receive was outstanding, so this was the last
    // message.
    [self finishCompletedTask];
    return;
  }
  [self receiveNext];
}

- (void)drainOutgoing {
  // One message at a time: the next is taken when the previous send completes.
  // Nothing is taken once the task has ended: the transport is gone, and the
  // final state that follows makes the shared code drop what is still queued
  // and refuse further messages.
  while (!_finished && !_sending && !_localCloseSent && !_taskCompleted) {
    auto out = _ws->PopOutgoing();
    if (out.kind == firebase::http::WebSocketOperation::Outgoing::kNone) {
      return;
    }
    if (out.kind == firebase::http::WebSocketOperation::Outgoing::kClose) {
      _localCloseSent = true;
      // RFC 6455 section 7.4.1 forbids sending 1005 (No Status Received) on
      // the wire, and NSURLSessionWebSocketTask requires a wire-valid close
      // code. Fall back to Normal Closure (1000) with no reason when the
      // caller did not supply a wire-valid status code.
      NSURLSessionWebSocketCloseCode code = NSURLSessionWebSocketCloseCodeNormalClosure;
      NSData* reason = nil;
      if (out.close_code > 0 && out.close_code != firebase::http::kWebSocketCloseNoStatus) {
        code = static_cast<NSURLSessionWebSocketCloseCode>(out.close_code);
        if (!out.close_reason.empty()) {
          reason = [NSData dataWithBytes:out.close_reason.data() length:out.close_reason.size()];
        }
      }
      [_task cancelWithCloseCode:code reason:reason];
      // The peer gets a limited time to answer with its own Close, less when
      // the handle is already destroyed.
      std::chrono::milliseconds reply_wait = firebase::http::WebSocketCloseReplyTimeout();
      if (_lingering) {
        reply_wait = firebase::http::WebSocketDestroyLingerTimeout();
      }
      _closeReplyDeadline = std::chrono::steady_clock::now() + reply_wait;
      [self scheduleSettleCheckAfter:reply_wait];
      return;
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
  } else {
    // The message was not sent. Unless the peer already closed, the socket
    // must end as failed; normally the task is ending and
    // `didCompleteWithError` reports why.
    [self recordTransportError:error];
  }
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

// Sends a ping when nothing was sent or received for the keepalive interval,
// and fails the socket when neither the pong nor a message arrives in time
// after a ping. One timer is pending at a time; it stops once either side has
// closed.
- (void)checkKeepalive {
  if (_finished || _localCloseSent || _peerCloseReceived || _lingering) {
    return;
  }
  auto now = std::chrono::steady_clock::now();
  if (_awaitingPong) {
    std::chrono::milliseconds timeout = firebase::http::WebSocketPongTimeout();
    if (_receivePaused) {
      // Nothing is read while the receive queue is full, so the silence may be
      // our own doing. `receiveSpaceAvailable` starts the wait over.
      [self scheduleKeepaliveAfter:timeout];
      return;
    }
    auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(now - _pingSentAt);
    if (waited < timeout) {
      [self scheduleKeepaliveAfter:timeout - waited];
      return;
    }
    [self failWithMessage:"WebSocket keepalive ping was not answered in time."
               errorClass:firebase::http::kHttpErrorTimeout];
    return;
  }
  std::chrono::milliseconds interval = firebase::http::WebSocketKeepaliveInterval();
  auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(now - _lastActivity);
  if (idle < interval) {
    [self scheduleKeepaliveAfter:interval - idle];
    return;
  }
  _awaitingPong = true;
  _pingSentAt = now;
  __weak FIRFirebaseHttpWebSocketDelegate* weakSelf = self;
  [_task sendPingWithPongReceiveHandler:^(NSError* error) {
    [weakSelf didReceivePongWithError:error];
  }];
  [self scheduleKeepaliveAfter:firebase::http::WebSocketPongTimeout()];
}

- (void)didReceivePongWithError:(NSError*)error {
  if (_finished) {
    return;
  }
  if (error == nil) {
    _awaitingPong = false;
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
  _completionError = error;
  if (_receiving) {
    // The outstanding receive completes on this queue after this call and may
    // still carry a message that arrived before the end: `didReceiveMessage`
    // finishes the socket after it. The timer covers a completion that never
    // comes.
    [self scheduleSettleCheckAfter:firebase::http::WebSocketCloseReplyTimeout()];
    return;
  }
  [self finishCompletedTask];
}

// Gives the operation its final state after the task has ended. Runs when no
// receive completion is outstanding, so that every message NSURLSession still
// delivers is queued first.
- (void)finishCompletedTask {
  if (_finished) {
    return;
  }
  if (!_peerCloseReceived && _localCloseSent && !_transportErrorSeen) {
    // Only treat task completion without `didCloseWithCode:` as a clean close
    // when NSURLSession either captured the peer's close code (with nil or
    // NSURLErrorCancelled) or completed with no error at all. A transport error
    // (connection reset, network lost, timeout) or cancellation with no peer
    // close code falls through to `failWithMessage:`.
    NSURLSessionWebSocketCloseCode code = _task.closeCode;
    bool has_peer_code = code != NSURLSessionWebSocketCloseCodeInvalid;
    bool is_cancel_error = _completionError != nil &&
                           [_completionError.domain isEqualToString:NSURLErrorDomain] &&
                           _completionError.code == NSURLErrorCancelled;
    if ((_completionError == nil) || (is_cancel_error && has_peer_code)) {
      NSData* reason = has_peer_code ? _task.closeReason : nil;
      [self recordPeerCloseCode:code reason:reason];
    }
  }
  if (_peerCloseReceived) {
    // The peer's Close is known, so however the task ended this is a close,
    // not a failure. Nothing more can be read or sent: report the peer's Close
    // if the receive loop has not.
    [self reportPeerClose];
    [self finishIfClosed];
    return;
  }

  NSInteger handshake_status = 0;
  if (!_opened && [_task.response isKindOfClass:[NSHTTPURLResponse class]]) {
    handshake_status = static_cast<NSHTTPURLResponse*>(_task.response).statusCode;
  }
  if (handshake_status != 0 && handshake_status != 101) {
    std::string message =
        "WebSocket handshake failed with HTTP status " + std::to_string(handshake_status) + ".";
    [self failWithMessage:message errorClass:firebase::http::kHttpErrorOther];
  } else if (_localCloseSent && _transportErrorSeen) {
    // The task ended because of our Close; the earlier error is why the
    // connection was lost.
    [self failWithMessage:_transportErrorMessage errorClass:_transportErrorClass];
  } else if (firebase::http::IsMessageTooBigError(_completionError)) {
    [self failMessageTooBig];
  } else if (_completionError != nil) {
    std::string message = firebase::http::FromNSString(_completionError.localizedDescription);
    [self failWithMessage:message errorClass:firebase::http::ClassifyNSError(_completionError)];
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
    // The HTTP idle timeout does not fit a WebSocket, which may carry no data
    // for a long time; keepalive pings detect a lost connection instead.
    config.timeoutIntervalForRequest = config.timeoutIntervalForResource;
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
        ws->on_destroy_linger = [weak_delegate]() { [weak_delegate destroyLinger]; };
      }
    }
    if (connecting) {
      [delegate start];
    }
  }
}

}  // namespace http
}  // namespace firebase
