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

#import <Foundation/Foundation.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "app/http/http_transport.h"
#include "app/http/http_transport_apple_internal.h"

#if !__has_feature(objc_arc)
#error "http_transport_apple.mm requires Objective-C ARC (-fobjc-arc)."
#endif

@class FIRFirebaseHttpStreamBridge;
@class FIRFirebaseHttpSessionDelegate;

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

std::string ToLowerAscii(std::string_view s) {
  std::string out(s.size(), '\0');
  for (size_t i = 0; i < s.size(); ++i) {
    out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
  }
  return out;
}

bool IsSecureTransportCertError(NSInteger code) {
  // Exact OSStatus codes from <Security/SecBase.h> for server/client
  // certificate and hostname verification failures (excludes TLS protocol,
  // cipher negotiation, and handshake-alert failures which stay Connect).
  switch (code) {
    case -9807:  // errSSLXCertChainInvalid
    case -9808:  // errSSLBadCert
    case -9812:  // errSSLUnknownRootCert
    case -9813:  // errSSLNoRootCert
    case -9814:  // errSSLCertExpired
    case -9815:  // errSSLCertNotYetValid
    case -9825:  // errSSLPeerBadCert
    case -9826:  // errSSLPeerUnsupportedCert
    case -9827:  // errSSLPeerCertRevoked
    case -9828:  // errSSLPeerCertExpired
    case -9829:  // errSSLPeerCertUnknown
    case -9831:  // errSSLPeerUnknownCA
    case -9842:  // errSSLClientCertRequested
    case -9843:  // errSSLHostNameMismatch
      return true;
    default:
      return false;
  }
}

}  // namespace

HttpErrorClass ClassifyNSError(NSError* error) {
  // First walk the full error chain to detect certificate verification failures
  // even when iOS NSURLSession / ATS wraps them inside a top-level
  // NSURLErrorSecureConnectionFailed (-1200).
  NSError* cert_scan = error;
  for (int depth = 0; cert_scan != nil && depth < 6; ++depth) {
    NSString* domain = cert_scan.domain;
    NSInteger code = cert_scan.code;
    if ([domain isEqualToString:NSURLErrorDomain]) {
      switch (code) {
        case NSURLErrorServerCertificateHasBadDate:
        case NSURLErrorServerCertificateUntrusted:
        case NSURLErrorServerCertificateHasUnknownRoot:
        case NSURLErrorServerCertificateNotYetValid:
        case NSURLErrorClientCertificateRejected:
        case NSURLErrorClientCertificateRequired:
          return kHttpErrorCertificate;
        default:
          break;
      }
    } else if ([domain isEqualToString:@"kCFErrorDomainCFNetwork"]) {
      if (code <= -1201 && code >= -1206) {
        return kHttpErrorCertificate;
      }
    } else if ([domain isEqualToString:NSOSStatusErrorDomain] &&
               IsSecureTransportCertError(code)) {
      return kHttpErrorCertificate;
    }

    if (cert_scan.userInfo[NSURLErrorFailingURLPeerTrustErrorKey] != nil) {
      return kHttpErrorCertificate;
    }
    NSNumber* stream_domain = cert_scan.userInfo[@"_kCFStreamErrorDomainKey"];
    NSNumber* stream_code = cert_scan.userInfo[@"_kCFStreamErrorCodeKey"];
    if ([stream_domain isKindOfClass:[NSNumber class]] && stream_domain.integerValue == 3 &&
        [stream_code isKindOfClass:[NSNumber class]] &&
        IsSecureTransportCertError(stream_code.integerValue)) {
      return kHttpErrorCertificate;
    }

    id underlying = cert_scan.userInfo[NSUnderlyingErrorKey];
    if ([underlying isKindOfClass:[NSError class]]) {
      cert_scan = static_cast<NSError*>(underlying);
    } else {
      break;
    }
  }

  NSError* current = error;
  for (int depth = 0; current != nil && depth < 6; ++depth) {
    NSString* domain = current.domain;
    NSInteger code = current.code;
    if ([domain isEqualToString:NSURLErrorDomain]) {
      switch (code) {
        case NSURLErrorCancelled:
          return kHttpErrorCanceled;
        case NSURLErrorTimedOut:
          return kHttpErrorTimeout;
        case NSURLErrorServerCertificateHasBadDate:
        case NSURLErrorServerCertificateUntrusted:
        case NSURLErrorServerCertificateHasUnknownRoot:
        case NSURLErrorServerCertificateNotYetValid:
        case NSURLErrorClientCertificateRejected:
        case NSURLErrorClientCertificateRequired:
          return kHttpErrorCertificate;
        // App Transport Security refused a cleartext URL before any I/O.
        case NSURLErrorAppTransportSecurityRequiresSecureConnection:
          return kHttpErrorInvalidRequest;
        case NSURLErrorSecureConnectionFailed:
        case NSURLErrorCannotFindHost:
        case NSURLErrorCannotConnectToHost:
        case NSURLErrorNetworkConnectionLost:
        case NSURLErrorDNSLookupFailed:
        case NSURLErrorNotConnectedToInternet:
        case NSURLErrorInternationalRoamingOff:
        case NSURLErrorCallIsActive:
        case NSURLErrorDataNotAllowed:
          return kHttpErrorConnect;
        default:
          break;
      }
    } else if ([domain isEqualToString:@"kCFErrorDomainCFNetwork"]) {
      // Same numbering as NSURLError: -1200 is a failed TLS handshake, -1201 to
      // -1206 are the server and client certificate errors.
      if (code == -1200) {
        return kHttpErrorConnect;
      }
      if (code <= -1201 && code >= -1206) {
        return kHttpErrorCertificate;
      }
      if (code == -1001) {
        return kHttpErrorTimeout;
      }
    } else if ([domain isEqualToString:NSPOSIXErrorDomain]) {
      return kHttpErrorConnect;
    }

    id underlying = current.userInfo[NSUnderlyingErrorKey];
    if ([underlying isKindOfClass:[NSError class]]) {
      current = static_cast<NSError*>(underlying);
    } else {
      break;
    }
  }
  return kHttpErrorOther;
}

namespace {

struct AppleSessionSlot {
  NSURLSession* session = nil;
  FIRFirebaseHttpSessionDelegate* delegate = nil;
  bool pooled = false;
};

struct AppleTransferState {
  std::shared_ptr<HttpOperation> op;
  std::shared_ptr<AppleSessionSlot> session_slot;
  NSURLSessionDataTask* task = nil;
  NSOutputStream* body_output_stream = nil;
  FIRFirebaseHttpStreamBridge* stream_bridge = nil;
  bool task_started = false;
  bool task_suspended = false;
  bool body_closed = false;
  bool slot_released = false;
  bool response_started = false;
  // Response body bytes were handed to the operation.
  bool response_body_received = false;
  std::vector<uint8_t> pending_write_chunk;
  size_t pending_write_offset = 0;
  std::mutex state_mutex;
};

void CancelAppleTransferTask(const std::shared_ptr<AppleTransferState>& state);
void ReleaseSessionSlot(const std::shared_ptr<AppleSessionSlot>& slot, bool cancel_now);

}  // namespace
}  // namespace http
}  // namespace firebase

@interface FIRFirebaseHttpStreamBridge : NSObject <NSStreamDelegate>
- (instancetype)initWithState:(std::shared_ptr<firebase::http::AppleTransferState>)state;
- (void)scheduleOutputStream:(NSOutputStream*)outputStream;
- (void)pumpWriteStream;
- (void)closeWriteStream;
@end

@implementation FIRFirebaseHttpStreamBridge {
  // `_state`, `_ownedStream`, and `_selfRetain` are used only on the stream
  // thread once `initWithState:` has returned.
  std::shared_ptr<firebase::http::AppleTransferState> _state;
  NSOutputStream* _ownedStream;
  // NSStream.delegate is an unsafe_unretained (assign) property. Retain `self`
  // explicitly from `openOnStreamThread:` until `closeOnStreamThread` clears
  // `stream.delegate = nil` and removes `stream` from the run loop.
  FIRFirebaseHttpStreamBridge* _selfRetain;
  // Coalesces redundant `performSelector:onThread:` wakes from rapid writes.
  std::atomic<bool> _pumpScheduled;
}

+ (NSThread*)streamThread {
  static NSThread* sThread = nil;
  static dispatch_once_t onceToken;
  dispatch_once(&onceToken, ^{
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    sThread = [[NSThread alloc] initWithTarget:self
                                      selector:@selector(streamThreadMain:)
                                        object:ready];
    sThread.name = @"com.google.firebase.http.stream";
    sThread.qualityOfService = NSQualityOfServiceUserInitiated;
    [sThread start];
    // Wait until `streamThreadMain:` has created its NSRunLoop and attached its
    // keep-alive port so the first `performSelector:onThread:` is never dropped.
    dispatch_semaphore_wait(ready, DISPATCH_TIME_FOREVER);
  });
  return sThread;
}

+ (void)streamThreadMain:(id)readySemaphore {
  @autoreleasepool {
    NSRunLoop* runLoop = [NSRunLoop currentRunLoop];
    [runLoop addPort:[NSMachPort port] forMode:NSDefaultRunLoopMode];
    if (readySemaphore != nil) {
      dispatch_semaphore_t sem = readySemaphore;
      dispatch_semaphore_signal(sem);
    }
    while (true) {
      @autoreleasepool {
        [runLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate distantFuture]];
      }
    }
  }
}

- (instancetype)initWithState:(std::shared_ptr<firebase::http::AppleTransferState>)state {
  self = [super init];
  if (self != nil) {
    _state = std::move(state);
    _pumpScheduled.store(false, std::memory_order_relaxed);
  }
  return self;
}

- (void)scheduleOutputStream:(NSOutputStream*)outputStream {
  // `performSelector:onThread:` retains this object and `outputStream` until
  // `openOnStreamThread:` has run.
  [self performSelector:@selector(openOnStreamThread:)
               onThread:[FIRFirebaseHttpStreamBridge streamThread]
             withObject:outputStream
          waitUntilDone:NO];
}

- (void)openOnStreamThread:(NSOutputStream*)outputStream {
  _ownedStream = outputStream;
  _selfRetain = self;
  auto state = _state;
  if (!state || state->op->IsCanceled()) {
    [self closeOnStreamThread];
    return;
  }
  bool active = false;
  {
    std::lock_guard<std::mutex> lock(state->state_mutex);
    active = !state->body_closed && state->body_output_stream == outputStream;
  }
  if (!active) {
    outputStream.delegate = nil;
    [outputStream close];
    _ownedStream = nil;
    _state.reset();
    _selfRetain = nil;
    return;
  }
  // Bytes taken for an earlier stream but not written to it are dropped: after
  // `needNewBodyStream` this stream sends the body again from byte 0. Only
  // this thread uses the pending chunk.
  state->pending_write_chunk.clear();
  state->pending_write_offset = 0;
  outputStream.delegate = self;
  [outputStream scheduleInRunLoop:[NSRunLoop currentRunLoop] forMode:NSDefaultRunLoopMode];
  [outputStream open];
  [self pumpOnStreamThread];
}

- (void)pumpWriteStream {
  if (_pumpScheduled.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  [self performSelector:@selector(pumpOnStreamThread)
               onThread:[FIRFirebaseHttpStreamBridge streamThread]
             withObject:nil
          waitUntilDone:NO];
}

- (void)closeWriteStream {
  [self performSelector:@selector(closeOnStreamThread)
               onThread:[FIRFirebaseHttpStreamBridge streamThread]
             withObject:nil
          waitUntilDone:NO];
}

- (void)closeOnStreamThread {
  auto state = _state;
  NSOutputStream* stream = _ownedStream;
  _ownedStream = nil;
  bool close_write = false;
  if (state) {
    std::lock_guard<std::mutex> lock(state->state_mutex);
    if (state->stream_bridge == self) {
      state->stream_bridge = nil;
    }
    if (state->body_output_stream == stream) {
      state->body_closed = true;
      state->body_output_stream = nil;
      // After the response has started NSURLSession no longer asks for a new
      // body stream, so the upload is over. Before that the upload pipe stays
      // open, because `needNewBodyStream` may send the body again from the
      // start; `didReceiveResponse` closes the write side when it finds the
      // stream already closed.
      close_write = state->response_started;
    }
  }
  if (close_write) {
    state->op->MarkRequestWriteClosed();
  }
  if (stream != nil) {
    stream.delegate = nil;
    [stream close];
    [stream removeFromRunLoop:[NSRunLoop currentRunLoop] forMode:NSDefaultRunLoopMode];
  }
  _state.reset();
  _selfRetain = nil;
}

- (void)pumpOnStreamThread {
  // Clear before popping so any write arriving concurrently re-schedules a
  // wake if it misses this drain pass.
  _pumpScheduled.store(false, std::memory_order_release);
  auto state = _state;
  if (!state || state->op->IsCanceled()) {
    [self closeOnStreamThread];
    return;
  }

  NSOutputStream* stream = nil;
  {
    std::lock_guard<std::mutex> lock(state->state_mutex);
    if (state->body_closed || state->body_output_stream != _ownedStream || _ownedStream == nil) {
      return;
    }
    stream = _ownedStream;
  }

  constexpr size_t kSliceSize = 256 * 1024;
  while ([stream hasSpaceAvailable]) {
    if (state->pending_write_offset >= state->pending_write_chunk.size()) {
      bool eof = false;
      size_t popped = 0;
      {
        // Pop under `state_mutex` so `needNewBodyStream` either sees these
        // bytes as taken or has already replaced this stream; it must never
        // swap streams while a pop for the old one is in flight.
        std::lock_guard<std::mutex> lock(state->state_mutex);
        if (state->body_output_stream != stream) {
          return;
        }
        state->pending_write_chunk.resize(kSliceSize);
        state->pending_write_offset = 0;
        popped = state->op->PopRequestBytes(state->pending_write_chunk.data(), kSliceSize, &eof);
        state->pending_write_chunk.resize(popped);
      }
      if (popped == 0) {
        if (eof) {
          [self closeOnStreamThread];
        }
        return;
      }
    }

    const uint8_t* ptr = state->pending_write_chunk.data() + state->pending_write_offset;
    NSUInteger rem =
        static_cast<NSUInteger>(state->pending_write_chunk.size() - state->pending_write_offset);
    NSInteger written = [stream write:ptr maxLength:rem];
    if (written > 0) {
      state->pending_write_offset += static_cast<size_t>(written);
    } else if (written < 0) {
      // NSURLSession closes the bound input stream early when the server sends
      // an early final response (such as a 413 or a 3xx), and when it gives up
      // on a connection before asking for a new body stream. Do NOT call
      // MarkFailed or cancel the task here: NSURLSession delivers the valid
      // HTTP response, asks for a new body stream, or reports the real
      // transport NSError via didCompleteWithError. `closeOnStreamThread`
      // closes the upload pipe only once the response has started.
      [self closeOnStreamThread];
      return;
    } else {
      break;
    }
  }
}

- (void)stream:(NSStream*)aStream handleEvent:(NSStreamEvent)eventCode {
  switch (eventCode) {
    case NSStreamEventHasSpaceAvailable:
      [self pumpOnStreamThread];
      break;
    case NSStreamEventErrorOccurred:
    case NSStreamEventEndEncountered:
      // `closeOnStreamThread` changes the transfer only while this stream is
      // still its body stream, so a late event for a stream that
      // `needNewBodyStream` already replaced cannot close the upload pipe of
      // the new stream. Before the response starts it leaves the pipe open.
      [self closeOnStreamThread];
      break;
    default:
      break;
  }
}

@end

@interface FIRFirebaseHttpSessionDelegate : NSObject <NSURLSessionDataDelegate>
- (void)registerState:(std::shared_ptr<firebase::http::AppleTransferState>)state
           forTaskKey:(NSString*)key;
- (std::shared_ptr<firebase::http::AppleTransferState>)takeState:(NSURLSessionTask*)task;
@end

@implementation FIRFirebaseHttpSessionDelegate {
  std::mutex _mapMutex;
  std::unordered_map<std::string, std::shared_ptr<firebase::http::AppleTransferState>> _tasks;
}

- (std::shared_ptr<firebase::http::AppleTransferState>)findState:(NSURLSessionTask*)task {
  NSString* desc = task.taskDescription;
  if (desc == nil) {
    return nullptr;
  }
  std::string key = firebase::http::FromNSString(desc);
  std::lock_guard<std::mutex> lock(_mapMutex);
  auto it = _tasks.find(key);
  return it != _tasks.end() ? it->second : nullptr;
}

- (std::shared_ptr<firebase::http::AppleTransferState>)takeState:(NSURLSessionTask*)task {
  NSString* desc = task.taskDescription;
  if (desc == nil) {
    return nullptr;
  }
  std::string key = firebase::http::FromNSString(desc);
  std::lock_guard<std::mutex> lock(_mapMutex);
  auto it = _tasks.find(key);
  if (it == _tasks.end()) {
    return nullptr;
  }
  auto state = std::move(it->second);
  _tasks.erase(it);
  return state;
}

- (void)registerState:(std::shared_ptr<firebase::http::AppleTransferState>)state
           forTaskKey:(NSString*)key {
  std::string k = firebase::http::FromNSString(key);
  std::lock_guard<std::mutex> lock(_mapMutex);
  _tasks[k] = std::move(state);
}

- (void)URLSession:(NSURLSession*)session
                 task:(NSURLSessionTask*)task
    needNewBodyStream:(void (^)(NSInputStream* _Nullable bodyStream))completionHandler {
  auto state = [self findState:task];
  if (!state || state->op->IsCanceled()) {
    completionHandler(nil);
    return;
  }

  if (!state->op->request_body_file_path.empty()) {
    NSInputStream* file_stream = [NSInputStream
        inputStreamWithFileAtPath:firebase::http::ToNSString(state->op->request_body_file_path)];
    completionHandler(file_stream);
    return;
  }

  // NSURLSession asks for a new body stream when it resends the request (for
  // example after a stale keep-alive connection was reset). The body can start
  // over only while the operation still keeps every byte taken from the upload
  // pipe so far (`TryRewindRequestBody`); the old stream's teardown leaves the
  // pipe open until the response starts (see `closeOnStreamThread`).
  NSInputStream* in_stream = nil;
  NSOutputStream* out_stream = nil;
  [NSStream getBoundStreamsWithBufferSize:firebase::http::kMaxRequestBufferBytes
                              inputStream:&in_stream
                             outputStream:&out_stream];
  FIRFirebaseHttpStreamBridge* old_bridge = nil;
  FIRFirebaseHttpStreamBridge* new_bridge =
      [[FIRFirebaseHttpStreamBridge alloc] initWithState:state];
  bool can_restart = false;
  {
    // `pumpOnStreamThread` takes bytes under `state_mutex`, so the rewind and
    // the stream swap happen together: a pop for the old stream is either
    // undone by the rewind or never happens.
    std::lock_guard<std::mutex> lock(state->state_mutex);
    can_restart = state->op->TryRewindRequestBody();
    if (can_restart) {
      old_bridge = state->stream_bridge;
      state->body_closed = false;
      state->body_output_stream = out_stream;
      state->stream_bridge = new_bridge;
    }
  }
  if (!can_restart) {
    state->op->MarkFailed("Request body cannot be replayed.", firebase::http::kHttpErrorConnect);
    [task cancel];
    completionHandler(nil);
    return;
  }
  if (old_bridge != nil) {
    [old_bridge closeWriteStream];
  }
  [new_bridge scheduleOutputStream:out_stream];
  completionHandler(in_stream);
}

- (void)URLSession:(NSURLSession*)session
                        task:(NSURLSessionTask*)task
             didSendBodyData:(int64_t)bytesSent
              totalBytesSent:(int64_t)totalBytesSent
    totalBytesExpectedToSend:(int64_t)totalBytesExpectedToSend {
  (void)session;
  (void)bytesSent;
  (void)totalBytesExpectedToSend;
  if (totalBytesSent <= 0) {
    return;
  }
  auto state = [self findState:task];
  if (state && state->op) {
    state->op->RecordUploadBytesSent(totalBytesSent);
  }
}

- (void)URLSession:(NSURLSession*)session
                          task:(NSURLSessionTask*)task
    willPerformHTTPRedirection:(NSHTTPURLResponse*)response
                    newRequest:(NSURLRequest*)request
             completionHandler:(void (^)(NSURLRequest* _Nullable))handler {
  // The caller follows redirects. Refusing the redirect makes NSURLSession
  // deliver the 3xx as the final response, with its `Location` header, through
  // `didReceiveResponse`.
  handler(nil);
}

- (void)URLSession:(NSURLSession*)session
              dataTask:(NSURLSessionDataTask*)dataTask
    didReceiveResponse:(NSURLResponse*)response
     completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
  auto state = [self findState:dataTask];
  if (!state || state->op->IsCanceled()) {
    completionHandler(NSURLSessionResponseCancel);
    return;
  }

  if (![response isKindOfClass:[NSHTTPURLResponse class]]) {
    state->op->MarkFailed("Unexpected non-HTTP URLResponse.", firebase::http::kHttpErrorOther);
    completionHandler(NSURLSessionResponseCancel);
    return;
  }

  bool body_already_received = false;
  {
    std::lock_guard<std::mutex> lock(state->state_mutex);
    body_already_received = state->response_body_received;
  }
  if (body_already_received) {
    // NSURLSession may start a data task's request over when the task is
    // resumed after `suspend` (see `didReceiveData`). The operation keeps the
    // headers of the first response, and the body of this one would be
    // appended to the bytes already delivered.
    state->op->MarkFailed("The response started over after part of its body was received.",
                          firebase::http::kHttpErrorConnect);
    completionHandler(NSURLSessionResponseCancel);
    return;
  }

  auto* httpResp = static_cast<NSHTTPURLResponse*>(response);
  int32_t status = static_cast<int32_t>(httpResp.statusCode);
  std::vector<std::pair<std::string, std::string>> headers;
  NSDictionary* fields = httpResp.allHeaderFields;
  for (id rawKey in fields) {
    id rawVal = [fields objectForKey:rawKey];
    if ([rawKey isKindOfClass:[NSString class]] && [rawVal isKindOfClass:[NSString class]]) {
      headers.emplace_back(firebase::http::FromNSString(static_cast<NSString*>(rawKey)),
                           firebase::http::FromNSString(static_cast<NSString*>(rawVal)));
    }
  }

  bool upload_stream_closed = false;
  {
    std::lock_guard<std::mutex> lock(state->state_mutex);
    state->response_started = true;
    upload_stream_closed = state->body_closed;
  }
  // NSHTTPURLResponse does not expose the server's reason phrase. Report none;
  // the caller substitutes its own default.
  state->op->CommitResponseHeaders(status, "", std::move(headers));
  if (upload_stream_closed) {
    // The upload stream ended before the response and left the pipe open in
    // case of a restart (see `closeOnStreamThread`). No restart can follow now.
    state->op->MarkRequestWriteClosed();
  }
  completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)dataTask
    didReceiveData:(NSData*)data {
  auto state = [self findState:dataTask];
  if (!state || state->op->IsCanceled() || data == nil || data.length == 0) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(state->state_mutex);
    state->response_body_received = true;
  }

  // Push incoming bytes in bounded slices and enforce true socket backpressure:
  // `[dataTask suspend]` alone is asynchronous in CFNetwork and can allow tens
  // of MiB to enqueue before taking effect. Because each active task runs on
  // its own serial NSOperationQueue (from AppleSessionPool), suspending the
  // task and waiting on `op->resp_cv` here bounds both `resp_buffered_bytes`
  // and process resident memory without head-of-line blocking other concurrent
  // requests.
  constexpr size_t kSliceBytes = 256 * 1024;
  [data enumerateByteRangesUsingBlock:^(const void* bytes, NSRange byteRange, BOOL* stop) {
    const auto* ptr = static_cast<const uint8_t*>(bytes);
    size_t remaining = static_cast<size_t>(byteRange.length);
    size_t offset = 0;
    while (remaining > 0) {
      if (state->op->IsCanceled()) {
        *stop = YES;
        return;
      }
      size_t take = (std::min)(remaining, kSliceBytes);
      bool over_high_water = state->op->PushResponseBytes(ptr + offset, take);
      offset += take;
      remaining -= take;

      if (over_high_water && !state->op->IsCanceled()) {
        bool did_suspend = false;
        {
          std::lock_guard<std::mutex> slock(state->state_mutex);
          if (!state->task_suspended && !state->op->IsCanceled() && state->task != nil) {
            state->task_suspended = true;
            [state->task suspend];
            did_suspend = true;
          }
        }
        {
          std::unique_lock<std::mutex> op_lock(state->op->mutex);
          state->op->resp_cv.wait(op_lock, [&state]() {
            return state->op->resp_buffered_bytes <= firebase::http::kLowWaterResponseBytes ||
                   state->op->IsCanceled() || state->op->failed;
          });
        }
        if (did_suspend) {
          std::lock_guard<std::mutex> slock(state->state_mutex);
          if (state->task_suspended && state->task != nil) {
            state->task_suspended = false;
            [state->task resume];
          }
        }
      }
    }
  }];
}

- (void)URLSession:(NSURLSession*)session
                    task:(NSURLSessionTask*)task
    didCompleteWithError:(NSError*)error {
  auto state = [self takeState:task];
  if (!state) {
    return;
  }
  FIRFirebaseHttpStreamBridge* bridge = nil;
  std::shared_ptr<firebase::http::AppleSessionSlot> slot_to_release;
  {
    std::lock_guard<std::mutex> lock(state->state_mutex);
    state->task = nil;
    state->task_suspended = false;
    bridge = state->stream_bridge;
    state->stream_bridge = nil;
    if (!state->slot_released) {
      state->slot_released = true;
      slot_to_release = std::move(state->session_slot);
    }
  }
  if (bridge != nil) {
    [bridge closeWriteStream];
  }
  if (slot_to_release) {
    firebase::http::ReleaseSessionSlot(slot_to_release, /*cancel_now=*/false);
  }
  if (state->op->IsCanceled()) {
    return;
  }
  if (error != nil) {
    firebase::http::HttpErrorClass err_class = firebase::http::ClassifyNSError(error);
    state->op->MarkFailed(firebase::http::FromNSString([error localizedDescription]), err_class);
  } else {
    state->op->MarkResponseComplete();
  }
}

@end

namespace firebase {
namespace http {

NSURLSessionConfiguration* MakeBaseSessionConfig() {
  NSURLSessionConfiguration* config = [NSURLSessionConfiguration ephemeralSessionConfiguration];
  config.URLCache = nil;
  config.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
  config.HTTPCookieAcceptPolicy = NSHTTPCookieAcceptPolicyNever;
  config.HTTPShouldSetCookies = NO;
  config.HTTPMaximumConnectionsPerHost = 16;
  // `timeoutIntervalForRequest` is the idle timeout: a task fails with a
  // timeout after this long without new data. A suspended task (download
  // backpressure in `didReceiveData`) is not subject to it. NSURLSession does
  // not expose a separate connect timeout. The resource timeout, which limits
  // the whole transfer, stays long: a transfer that keeps moving is never cut
  // off, and caller CancellationTokens / watchdogs govern request lifetimes.
  config.timeoutIntervalForRequest = std::chrono::duration<double>(HttpIdleTimeout()).count();
  config.timeoutIntervalForResource = 86400.0;
  return config;
}

NSDictionary* MakeProxyDictionary(std::string_view proxy_url) {
  NSURLComponents* proxy = [NSURLComponents componentsWithString:ToNSString(proxy_url)];
  NSString* scheme = proxy.scheme.lowercaseString;
  bool is_https = [scheme isEqualToString:@"https"];
  NSString* host = proxy.host;
  if (host.length >= 2 && [host hasPrefix:@"["] && [host hasSuffix:@"]"]) {
    // IPv6 literal: the proxy dictionary takes the address without brackets.
    host = [host substringWithRange:NSMakeRange(1, host.length - 2)];
  }
  NSInteger port = proxy.port != nil ? proxy.port.integerValue : (is_https ? 443 : 80);
  // Proxy credentials in the URL cannot be passed to NSURLSession this way.
  if ((!is_https && ![scheme isEqualToString:@"http"]) || host.length == 0 ||
      proxy.user != nil || proxy.password != nil || port < 1 || port > 65535) {
    return nil;
  }
  return @{
    @"HTTPEnable" : @YES,
    @"HTTPProxy" : host,
    @"HTTPPort" : @(port),
    @"HTTPSEnable" : @YES,
    @"HTTPSProxy" : host,
    @"HTTPSPort" : @(port),
  };
}

namespace {

std::shared_ptr<AppleSessionSlot> CreateSessionSlot(NSURLSessionConfiguration* config,
                                                    bool pooled) {
  auto slot = std::make_shared<AppleSessionSlot>();
  slot->pooled = pooled;
  slot->delegate = [[FIRFirebaseHttpSessionDelegate alloc] init];
  NSOperationQueue* queue = [[NSOperationQueue alloc] init];
  queue.name = @"com.google.firebase.http.delegate";
  queue.maxConcurrentOperationCount = 1;
  queue.qualityOfService = NSQualityOfServiceUserInitiated;
  slot->session = [NSURLSession sessionWithConfiguration:config
                                                delegate:slot->delegate
                                           delegateQueue:queue];
  return slot;
}

// Pool of reusable NSURLSessions (each with its own serial NSOperationQueue) so
// at most one in-flight task occupies a delegate queue at any time. This gives:
//   - Warm connections for sequential requests: each in-flight request holds
//     its own session, so concurrent requests do not share connections, but an
//     idle pooled session is reused by a later request.
//   - True bounded download memory via blocking in `didReceiveData:` without
//     head-of-line blocking other concurrent transfers or SSE streams.
//   - Zero session leaks when >16 requests overlap (overflow slots are
//     invalidated cleanly on completion).
class AppleSessionPool {
 public:
  static AppleSessionPool& Instance() {
    static auto* pool = new AppleSessionPool();
    return *pool;
  }

  std::shared_ptr<AppleSessionSlot> AcquireDefault() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!idle_.empty()) {
      auto slot = std::move(idle_.back());
      idle_.pop_back();
      return slot;
    }
    if (created_pooled_ < kMaxPooledSessions) {
      ++created_pooled_;
      return CreateSessionSlot(MakeBaseSessionConfig(), /*pooled=*/true);
    }
    return CreateSessionSlot(MakeBaseSessionConfig(), /*pooled=*/false);
  }

  void Release(const std::shared_ptr<AppleSessionSlot>& slot, bool cancel_now) {
    if (!slot) {
      return;
    }
    if (slot->pooled) {
      std::lock_guard<std::mutex> lock(mutex_);
      idle_.push_back(slot);
      return;
    }
    if (slot->session != nil) {
      if (cancel_now) {
        [slot->session invalidateAndCancel];
      } else {
        [slot->session finishTasksAndInvalidate];
      }
      slot->session = nil;
    }
  }

 private:
  static constexpr size_t kMaxPooledSessions = 16;
  std::mutex mutex_;
  std::vector<std::shared_ptr<AppleSessionSlot>> idle_;
  size_t created_pooled_ = 0;
};

void ReleaseSessionSlot(const std::shared_ptr<AppleSessionSlot>& slot, bool cancel_now) {
  AppleSessionPool::Instance().Release(slot, cancel_now);
}

void CancelAppleTransferTask(const std::shared_ptr<AppleTransferState>& state) {
  if (!state) {
    return;
  }
  FIRFirebaseHttpStreamBridge* bridge = nil;
  NSURLSessionDataTask* t = nil;
  FIRFirebaseHttpSessionDelegate* del = nil;
  std::shared_ptr<AppleSessionSlot> unstarted_slot;
  bool was_suspended = false;
  bool was_started = false;
  {
    std::lock_guard<std::mutex> slock(state->state_mutex);
    bridge = state->stream_bridge;
    state->stream_bridge = nil;
    t = state->task;
    was_suspended = state->task_suspended;
    was_started = state->task_started;
    state->task_suspended = false;
    state->task = nil;
    if (state->session_slot) {
      del = state->session_slot->delegate;
      if (!was_started && !state->slot_released) {
        state->slot_released = true;
        unstarted_slot = std::move(state->session_slot);
      }
    }
  }
  if (bridge != nil) {
    [bridge closeWriteStream];
  }
  if (t != nil) {
    if (!was_started && del != nil) {
      // NSURLSession does not fire `didCompleteWithError:` for a task canceled
      // before its initial `resume`; remove from `_tasks` here to avoid a leak.
      [del takeState:t];
    }
    // Balance any active suspend before cancelling; NSURLSession asserts if a
    // task is cancelled or deallocated with suspend > 0.
    if (was_suspended) {
      [t resume];
    }
    [t cancel];
  }
  if (unstarted_slot) {
    ReleaseSessionSlot(unstarted_slot, /*cancel_now=*/true);
  }
}

}  // namespace

void StartPlatformHttpOperation(const std::shared_ptr<HttpOperation>& op) {
  @autoreleasepool {
    if (op->IsCanceled()) {
      return;
    }
    if (!IsHttpOrHttpsUrl(op->url)) {
      op->MarkFailed("Unsupported URI scheme; only http and https are allowed.",
                     kHttpErrorInvalidRequest);
      return;
    }

    bool is_get = AsciiEqualsIgnoreCase(op->method, "GET");
    bool is_head = AsciiEqualsIgnoreCase(op->method, "HEAD");
    if ((is_get || is_head) &&
        (op->content_length > 0 || op->content_length == kChunkedRequestContent)) {
      op->MarkFailed("GET and HEAD requests cannot send a request body.",
                     kHttpErrorInvalidRequest);
      return;
    }

    NSURL* ns_url = [NSURL URLWithString:ToNSString(op->url)];
    if (ns_url == nil) {
      op->MarkFailed("Invalid request URL.", kHttpErrorInvalidRequest);
      return;
    }
    if (ns_url.user != nil || ns_url.password != nil) {
      op->MarkFailed("Request URL must not contain user information.", kHttpErrorInvalidRequest);
      return;
    }

    // Validate proxy URL upfront and never silently fall back to direct.
    std::shared_ptr<AppleSessionSlot> slot;
    if (!op->proxy_url.empty()) {
      NSDictionary* proxy = MakeProxyDictionary(op->proxy_url);
      if (proxy == nil) {
        op->MarkFailed("Invalid or unsupported proxy URL.", kHttpErrorInvalidRequest);
        return;
      }
      NSURLSessionConfiguration* config = MakeBaseSessionConfig();
      config.connectionProxyDictionary = proxy;
      slot = CreateSessionSlot(config, /*pooled=*/false);
    } else {
      slot = AppleSessionPool::Instance().AcquireDefault();
    }

    NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:ns_url];
    req.HTTPMethod = ToNSString(op->method);
    req.cachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    req.HTTPShouldHandleCookies = NO;

    bool has_content_length = false;
    bool has_accept_encoding = false;
    std::unordered_set<std::string> seen_headers;
    for (const auto& kv : op->request_headers) {
      if (AsciiEqualsIgnoreCase(kv.first, "Content-Length")) {
        has_content_length = true;
      } else if (AsciiEqualsIgnoreCase(kv.first, "Accept-Encoding")) {
        has_accept_encoding = true;
      }
      NSString* field = ToNSString(kv.first);
      NSString* value = ToNSString(kv.second);
      if (seen_headers.insert(ToLowerAscii(kv.first)).second) {
        [req setValue:value forHTTPHeaderField:field];
      } else {
        [req addValue:value forHTTPHeaderField:field];
      }
    }
    if (!has_accept_encoding) {
      // Match .NET HttpClientHandler (AutomaticDecompression = None) and
      // Desktop libcurl so NSURLSession does not inject `Accept-Encoding: gzip`,
      // strip Content-Length, buffer SSE frames, or corrupt Range offsets.
      [req setValue:@"identity" forHTTPHeaderField:@"Accept-Encoding"];
    }

    auto state = std::make_shared<AppleTransferState>();
    state->op = op;
    state->session_slot = slot;

    bool use_file_body = !op->request_body_file_path.empty();
    FIRFirebaseHttpStreamBridge* stream_bridge = nil;
    NSOutputStream* out_stream = nil;
    NSURLSessionDataTask* task = nil;
    if (use_file_body) {
      if (!has_content_length) {
        [req setValue:[NSString
                          stringWithFormat:@"%lld", static_cast<long long>(op->content_length)]
            forHTTPHeaderField:@"Content-Length"];
      }
      state->body_closed = true;
      NSURL* file_url = [NSURL fileURLWithPath:ToNSString(op->request_body_file_path)
                                   isDirectory:NO];
      if (file_url == nil) {
        op->MarkFailed("Invalid request body file path.", kHttpErrorInvalidRequest);
        state->session_slot.reset();
        ReleaseSessionSlot(slot, /*cancel_now=*/false);
        return;
      }
      // `NSURLSessionUploadTask` subclasses `NSURLSessionDataTask`. Given the
      // file URL, NSURLSession reads the body from disk itself, in this
      // process (the session is not a background session), so the bytes skip
      // the upload pipe, the stream thread, and the bound `NSStream` pair.
      task = [slot->session uploadTaskWithRequest:req fromFile:file_url];
    } else if (op->content_length == 0 && !is_get && !is_head) {
      req.HTTPBody = [NSData data];
      if (!has_content_length) {
        [req setValue:@"0" forHTTPHeaderField:@"Content-Length"];
      }
      task = [slot->session dataTaskWithRequest:req];
    } else if (op->content_length > 0 || op->content_length == kChunkedRequestContent) {
      NSInputStream* in_stream = nil;
      [NSStream getBoundStreamsWithBufferSize:kMaxRequestBufferBytes
                                  inputStream:&in_stream
                                 outputStream:&out_stream];
      req.HTTPBodyStream = in_stream;
      if (op->content_length > 0 && !has_content_length) {
        [req setValue:[NSString
                          stringWithFormat:@"%lld", static_cast<long long>(op->content_length)]
            forHTTPHeaderField:@"Content-Length"];
      }
      task = [slot->session dataTaskWithRequest:req];
    } else if (!has_content_length && (AsciiEqualsIgnoreCase(op->method, "POST") ||
                                       AsciiEqualsIgnoreCase(op->method, "PUT") ||
                                       AsciiEqualsIgnoreCase(op->method, "PATCH"))) {
      req.HTTPBody = [NSData data];
      [req setValue:@"0" forHTTPHeaderField:@"Content-Length"];
      task = [slot->session dataTaskWithRequest:req];
    } else {
      task = [slot->session dataTaskWithRequest:req];
    }

    if (task == nil) {
      op->MarkFailed("Failed to create NSURLSession task.", kHttpErrorOther);
      state->session_slot.reset();
      ReleaseSessionSlot(slot, /*cancel_now=*/false);
      return;
    }

    if (out_stream != nil) {
      // Attach `stream_bridge` only after `task != nil` so an early return
      // cannot leave a C++ `shared_ptr` <-> ObjC ARC retain cycle.
      stream_bridge = [[FIRFirebaseHttpStreamBridge alloc] initWithState:state];
      state->body_output_stream = out_stream;
      state->stream_bridge = stream_bridge;
    }

    NSString* key = [NSString stringWithFormat:@"%lld", static_cast<long long>(op->id)];
    task.taskDescription = key;
    {
      // Write `state->task` under `state_mutex` before registering or starting
      // the stream thread (P4).
      std::lock_guard<std::mutex> slock(state->state_mutex);
      state->task = task;
    }

    [slot->delegate registerState:state forTaskKey:key];

    bool already_canceled = false;
    {
      std::weak_ptr<AppleTransferState> weak_state = state;
      std::lock_guard<std::mutex> lock(op->mutex);
      if (op->IsCanceled()) {
        already_canceled = true;
      } else {
        if (stream_bridge != nil) {
          op->on_request_data_changed = [weak_state]() {
            auto locked = weak_state.lock();
            if (!locked) {
              return;
            }
            FIRFirebaseHttpStreamBridge* bridge = nil;
            {
              std::lock_guard<std::mutex> slock(locked->state_mutex);
              bridge = locked->stream_bridge;
            }
            if (bridge != nil) {
              [bridge pumpWriteStream];
            }
          };
        }
        op->on_cancel = [weak_state]() { CancelAppleTransferTask(weak_state.lock()); };
      }
    }

    if (already_canceled) {
      [slot->delegate takeState:task];
      std::shared_ptr<AppleSessionSlot> to_release;
      {
        std::lock_guard<std::mutex> slock(state->state_mutex);
        state->stream_bridge = nil;
        state->body_output_stream = nil;
        state->body_closed = true;
        state->task = nil;
        if (!state->slot_released) {
          state->slot_released = true;
          to_release = std::move(state->session_slot);
        }
      }
      [task cancel];
      if (to_release) {
        ReleaseSessionSlot(to_release, /*cancel_now=*/true);
      }
      return;
    }

    // Coordinate initial `[task resume]` with `CancelAppleTransferTask` under
    // `state_mutex` so a cancel racing before `resume` cannot leave a never-
    // resumed task stranded in `_tasks` or leak a session slot.
    bool should_cleanup_unstarted = false;
    bool started_now = false;
    std::shared_ptr<AppleSessionSlot> unstarted_release;
    {
      std::lock_guard<std::mutex> slock(state->state_mutex);
      if (state->task != nil && !op->IsCanceled()) {
        state->task_started = true;
        started_now = true;
        [task resume];
      } else if (state->task != nil) {
        state->task = nil;
        state->stream_bridge = nil;
        state->body_output_stream = nil;
        state->body_closed = true;
        should_cleanup_unstarted = true;
        if (!state->slot_released) {
          state->slot_released = true;
          unstarted_release = std::move(state->session_slot);
        }
      }
    }
    if (started_now && stream_bridge != nil && out_stream != nil) {
      [stream_bridge scheduleOutputStream:out_stream];
    }
    if (should_cleanup_unstarted) {
      [slot->delegate takeState:task];
      [task cancel];
      if (unstarted_release) {
        ReleaseSessionSlot(unstarted_release, /*cancel_now=*/true);
      }
    }
  }
}

bool PlatformSupportsRequestBodyFile(int64_t offset, int64_t length,
                                     int64_t file_size) {
  // `NSURLSession uploadTaskWithRequest:fromFile:` sends the entire file from
  // byte 0; partial resumes fall back to the streaming body pipe.
  return offset == 0 && length > 0 && file_size == length;
}

}  // namespace http
}  // namespace firebase
