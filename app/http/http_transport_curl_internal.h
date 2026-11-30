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

// Pieces of the libcurl HTTP backend that the libcurl WebSocket backend
// shares. Not for use outside `app/http`.

#ifndef FIREBASE_APP_HTTP_HTTP_TRANSPORT_CURL_INTERNAL_H_
#define FIREBASE_APP_HTTP_HTTP_TRANSPORT_CURL_INTERNAL_H_

#include <optional>
#include <string>

#include "app/http/http_transport.h"
#include "curl/curl.h"

namespace firebase {
namespace http {

struct CurlSetupError {
  HttpErrorClass error_class = kHttpErrorOther;
  std::string message;
};

// Applies the options every connection of this transport needs, for HTTP and
// WebSocket alike: the allowed protocols, the SDK TLS policy, the proxy, the
// connect timeout, no signals, no credentials taken from the URL, and no
// redirect following. This is the only place for connection-level setup.
//
// `protocols` is the `CURLOPT_PROTOCOLS_STR` value. An empty `proxy_url` sets
// no proxy option. Returns the failure, or nullopt on success.
std::optional<CurlSetupError> ApplyCurlConnectionOptions(
    CURL* easy, const char* protocols, const std::string& proxy_url);

// Maps a libcurl result to the error class reported through the bridge.
HttpErrorClass ClassifyCurlError(CURLcode code, bool canceled);

}  // namespace http
}  // namespace firebase

#endif  // FIREBASE_APP_HTTP_HTTP_TRANSPORT_CURL_INTERNAL_H_
