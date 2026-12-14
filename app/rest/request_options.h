/*
 * Copyright 2017 Google LLC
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

#ifndef FIREBASE_APP_REST_REQUEST_OPTIONS_H_
#define FIREBASE_APP_REST_REQUEST_OPTIONS_H_

#include <stdint.h>

#include <map>
#include <string>

namespace firebase {
namespace rest {

// The request options for making each HTTP/REST request. See the usage in
// transport_interface.h. The actual HTTP transporter could be either library
// Curl or a test mock.
struct RequestOptions {
  // Default connect timeout in milliseconds (DNS + TCP + TLS handshake).
  static constexpr int64_t kDefaultConnectTimeoutMs = 10000;
  // Default total request timeout in milliseconds (0 = no total cap).
  // Same timeout used by Chromium.
  static constexpr int64_t kDefaultTimeoutMs = 300000;

  // The URL to use in the request.
  std::string url;
  // The method to be performed in the request.
  std::string method = "GET";
  // The post fields for POST method.
  // Accessing this directly is deprecated, use Request::ReadBody() or
  // Request::ReadBodyIntoString() instead.
  std::string post_fields;
  // Whether to stream the post fields.
  bool stream_post_fields = false;
  // Stores key-value pairs in header.
  std::map<std::string, std::string> header;
  // Maximum total time in milliseconds for the entire request/response
  // (0 disables the total transfer timeout).
  int64_t timeout_ms = kDefaultTimeoutMs;
  // Maximum time in milliseconds for DNS resolution, TCP connect, and TLS
  // handshake (0 uses libcurl's built-in default).
  int64_t connect_timeout_ms = kDefaultConnectTimeoutMs;
  // Minimum transfer throughput in bytes/second required over
  // low_speed_time_seconds before aborting a stalled transfer (0 disables).
  int64_t low_speed_limit_bytes_per_sec = 0;
  // Duration in seconds a transfer may stay below
  // low_speed_limit_bytes_per_sec before aborting with timeout (0 disables).
  int64_t low_speed_time_seconds = 0;

  // Set true to make the library display more verbose info to help debug. Does
  // not really affect the connection.
  bool verbose = false;
};

}  // namespace rest
}  // namespace firebase

#endif  // FIREBASE_APP_REST_REQUEST_OPTIONS_H_
