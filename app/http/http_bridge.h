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

// Flat handle-based C++/SWIG bridge for the cross-platform streaming HTTP
// transport (`firebase_http_transport`).
//
// Deliberately keeps its header surface restricted to primitive types and
// `std::string` so language bindings (such as Unity C# SWIG) can include it
// directly without exposing C++17 STL containers or native-to-managed reverse
// function-pointer callbacks.

#ifndef FIREBASE_APP_HTTP_HTTP_BRIDGE_H_
#define FIREBASE_APP_HTTP_HTTP_BRIDGE_H_

#include <stdint.h>

#include <string>

namespace firebase {

// Creates a new HTTP operation handle without starting it.
// `headers_packed` encodes headers as `Name\tValue\n` lines.
// `content_length` uses `-2` for no request content, `-1` for unknown-length
// chunked streaming content, or `>= 0` for a known fixed byte length.
int64_t HttpCreateRequestInternal(const char* method, const char* url,
                                  const char* headers_packed,
                                  const char* proxy_url,
                                  int64_t content_length);

// Configures `handle` (before `HttpStartRequestInternal`) to stream its
// request body directly from the local file at UTF-8 `file_path`, starting at
// `offset` bytes for `length` bytes (`offset >= 0`, `length > 0`, matching
// `content_length` passed to `HttpCreateRequestInternal`). Returns `1` on
// success or `0` if the operation cannot use direct file streaming (already
// started, invalid arguments, unsupported subrange on the active backend, or
// unreadable/short file). Returning `0` leaves `handle` unchanged so the
// caller may fall back to `HttpTryWriteRequestBodyInternal`.
int32_t HttpSetRequestBodyFileInternal(int64_t handle, const char* file_path,
                                       int64_t offset, int64_t length);

// Returns the monotonic number of request body bytes sent by the native
// transport so far for `handle` (`>= 0`), or `-1` if `handle` is unknown.
int64_t HttpGetUploadBytesSentInternal(int64_t handle);

// Starts the platform-native HTTP operation for `handle`.
void HttpStartRequestInternal(int64_t handle);

// Non-blocking write of up to `length` request body bytes into the bounded
// upload pipe. Returns:
//   `> 0` bytes accepted.
//   `0`   the pipe is full (arming a request-space event).
//   `-1`  the operation failed or was canceled, the handle is unknown, or the
//         arguments are invalid.
//   `-2`  the transport stopped consuming the request body because the server
//         responded early or the response already completed. This is not an
//         error: stop writing and wait for the response headers.
int32_t HttpTryWriteRequestBodyInternal(int64_t handle, void* data,
                                        int32_t length);

// Marks the end of the request body stream for `handle`. Does nothing once
// the transport stopped consuming the request body.
void HttpFinishRequestBodyInternal(int64_t handle);

// Polls response header readiness. Returns HTTP status code (`> 0`) once
// headers are committed, `0` if still pending (arming a headers-ready event),
// or `-1` on transport error or cancellation.
int32_t HttpPollResponseHeadersInternal(int64_t handle);

// Returns the committed response reason phrase and headers packed as:
//   `<reason_phrase>\n<Name>\t<Value>\n...`
std::string HttpGetResponseHeadersInternal(int64_t handle);

// Non-blocking read of up to `max_length` response body bytes. Returns bytes
// copied (`> 0`), `0` on clean EOF, `-2` if no bytes are buffered yet (arming
// a body-available event), or `-1` on invalid arguments, transport error, or
// cancellation.
int32_t HttpTryReadResponseBodyInternal(int64_t handle, void* dest,
                                        int32_t max_length);

// Coalesced blocking read of up to `max_length` response body bytes. Waits up
// to `timeout_ms` (`>= 0`) for `min(max_length, kLowWaterResponseBytes)` bytes
// to accumulate, clean EOF, transport error, or cancellation, then copies
// whatever is buffered. Returns bytes copied (`> 0`), `0` on clean EOF, `-2`
// if nothing arrived within `timeout_ms` (without arming the event pump), or
// `-1` on invalid arguments, transport error, or cancellation.
int32_t HttpReadResponseBodyWaitInternal(int64_t handle, void* dest,
                                         int32_t max_length,
                                         int32_t timeout_ms);

// Returns the terminal transport error message for `handle`, if any.
std::string HttpGetErrorInternal(int64_t handle);

// Returns the structured error class for `handle`:
//   0 = None
//   1 = Canceled
//   2 = Connect (DNS, refused, reset, unreachable, TLS handshake or record
//       failure, connection dropped mid-transfer)
//   3 = Certificate (peer certificate or host name verification failed)
//   4 = Timeout (connect or transfer timeout)
//   5 = Other (protocol error, unknown)
//   6 = InvalidRequest (rejected before any network I/O: bad header, method,
//       URL scheme, content length, or proxy URL)
int32_t HttpGetErrorClassInternal(int64_t handle);

// Cancels an in-flight HTTP operation immediately and wakes any armed waiters.
void HttpCancelRequestInternal(int64_t handle);

// Cancels (if active) and removes `handle` from the operation registry.
void HttpDestroyRequestInternal(int64_t handle);

// Cancels and removes all active HTTP operations from the registry and wakes
// the event pump (for example on Editor domain reload or shutdown).
void HttpCancelAllRequestsInternal();

// Waits up to `timeout_ms` (`< 0` for infinite, `0` for non-blocking poll) for
// the next completion event. Returns `(handle << 8) | event_kind`, or `0` on
// timeout / explicit wake.
int64_t HttpWaitNextEventInternal(int32_t timeout_ms);

// Wakes a thread blocked in `HttpWaitNextEventInternal` (e.g. on shutdown or
// domain unload).
void HttpWakeEventPumpInternal();

// ---- WebSockets -----------------------------------------------------------
//
// WebSocket handles come from the same id space as HTTP operation handles and
// their events arrive through `HttpWaitNextEventInternal`:
//   4 = WebSocketOpen (the socket opened or failed)
//   5 = WebSocketReceive (a message, a close, or a failure is available)
//   6 = WebSocketSendSpace (the send queue has room again)
// An event is posted only after the call that reported "pending", "nothing
// buffered", or "queue full" armed it, and at most once per arming.
// `HttpCancelAllRequestsInternal` also aborts every WebSocket.

// Creates a WebSocket handle without connecting. `url` must use `ws://` or
// `wss://`. `headers_packed` uses the `Name\tValue\n` form of
// `HttpCreateRequestInternal`. `subprotocols` is a comma separated list, empty
// for none. A handle is always returned; invalid arguments give a handle that
// has already failed with error class InvalidRequest.
int64_t WebSocketCreateInternal(const char* url, const char* headers_packed,
                                const char* subprotocols,
                                const char* proxy_url);

// Starts connecting `handle`. Later calls do nothing.
void WebSocketConnectInternal(int64_t handle);

// Returns `1` once the socket has opened, `0` while connecting (arming a
// WebSocketOpen event), or `-1` if it failed, was canceled, or is closed.
int32_t WebSocketPollOpenInternal(int64_t handle);

// Returns the subprotocol the server selected, or an empty string.
std::string WebSocketGetSubprotocolInternal(int64_t handle);

// Adds one fragment of a message; the message is sent once a fragment with
// `end_of_message` arrives. `message_type` is `1` for text or `2` for binary
// and is taken from the first fragment. Returns:
//   `1`   accepted.
//   `0`   the send queue is full (arming a WebSocketSendSpace event).
//   `-1`  the socket is not open, a close was already requested, or the
//         arguments are invalid. Outgoing messages have no size cap.
int32_t WebSocketTrySendInternal(int64_t handle, int32_t message_type,
                                 void* data, int32_t length,
                                 bool end_of_message);

// Copies up to `max_length` bytes of the oldest received message. Data of a
// message can be returned before the rest of the message has arrived. Returns:
//   `>= 0`  `(bytes_copied << 8) | flags`; flag bit 0 = this was the end of
//           the message, bit 1 = the message is binary (otherwise text). An
//           empty message gives zero bytes with bit 0 set.
//   `-2`    nothing is buffered (arming a WebSocketReceive event).
//   `-3`    the socket closed cleanly; the close code and reason are
//           available. Messages received before the close are returned first.
//           Before `WebSocketCloseInternal` was called this is returned as
//           soon as the peer's Close frame arrived; afterwards it is returned
//           once the state is `4`.
//   `-1`    the socket failed (after already-received messages have been
//           returned) or was canceled (which drops buffered messages at once),
//           or the arguments are invalid.
int64_t WebSocketTryReceiveInternal(int64_t handle, void* dest,
                                    int32_t max_length);

// Starts the closing handshake: the Close frame is sent after the messages
// already queued, and no further message is accepted. When the peer closed
// first this sends the reply; the transport does not reply on its own. `code`
// `0` sends a Close frame without a status code. `reason` is cut to at most
// 123 bytes on a UTF-8 character boundary. Calling it again does nothing. On a
// socket that is still connecting
// it cancels the socket.
void WebSocketCloseInternal(int64_t handle, int32_t code, const char* reason);

// Returns `0` connecting, `1` open, `2` close requested locally, `3` close
// received from the peer, `4` closed (handshake finished and connection
// gone), or `5` failed or canceled (also for an unknown handle).
int32_t WebSocketGetStateInternal(int64_t handle);

// Return the status code and reason of the peer's Close frame: `0` and empty
// until it arrives, `1005` if it carried no status code.
int32_t WebSocketGetCloseCodeInternal(int64_t handle);
std::string WebSocketGetCloseReasonInternal(int64_t handle);

// Return the failure message and the error class (same values as
// `HttpGetErrorClassInternal`) for `handle`.
std::string WebSocketGetErrorInternal(int64_t handle);
int32_t WebSocketGetErrorClassInternal(int64_t handle);

// Drops the connection at once without a closing handshake and wakes every
// armed waiter.
void WebSocketCancelInternal(int64_t handle);

// Forgets `handle`. If a Close was requested or whole messages are still
// queued on an open socket, the backend finishes sending them and a Close
// (code 1001 if the caller requested none), waits up to 2 s for the peer's
// Close, and then drops the connection; otherwise the connection is dropped
// at once. Safe on a handle that is already closed, failed, or canceled.
void WebSocketDestroyInternal(int64_t handle);

}  // namespace firebase

#endif  // FIREBASE_APP_HTTP_HTTP_BRIDGE_H_
