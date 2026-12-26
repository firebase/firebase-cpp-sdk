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

// Helpers shared by the Apple backends (`http_transport_apple.mm` and
// `websocket_apple.mm`). Defined in `http_transport_apple.mm`.

#ifndef FIREBASE_APP_HTTP_HTTP_TRANSPORT_APPLE_INTERNAL_H_
#define FIREBASE_APP_HTTP_HTTP_TRANSPORT_APPLE_INTERNAL_H_

#import <Foundation/Foundation.h>

#include <string_view>

#include "app/http/http_transport.h"

namespace firebase {
namespace http {

// Maps an NSURLSession error, or one of its underlying errors, to an error
// class.
HttpErrorClass ClassifyNSError(NSError* error);

// Returns a new ephemeral session configuration without cache or cookies.
NSURLSessionConfiguration* MakeBaseSessionConfig();

// Returns the `connectionProxyDictionary` for an `http` or `https` proxy URL,
// or nil when `proxy_url` cannot be used. The port defaults to 80 for `http`
// and 443 for `https`.
NSDictionary* MakeProxyDictionary(std::string_view proxy_url);

}  // namespace http
}  // namespace firebase

#endif  // FIREBASE_APP_HTTP_HTTP_TRANSPORT_APPLE_INTERNAL_H_
