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

// Platform-specific pieces of the libcurl backend (`http_transport_curl.cc`).
// Internal to `firebase_http_transport`.

#ifndef FIREBASE_APP_HTTP_HTTP_TRANSPORT_CURL_PLATFORM_H_
#define FIREBASE_APP_HTTP_HTTP_TRANSPORT_CURL_PLATFORM_H_

#include <string>

#include "curl/curl.h"

namespace firebase {
namespace http {

// Message for the failure reported when `ApplyAndroidTlsSettings` returns
// `CURLE_SSL_CACERT_BADFILE`.
inline constexpr char kAndroidNoTrustedRootsError[] =
    "No trusted CA certificates could be read from the Android system store.";

// Android only. The libcurl backend calls this for every easy handle, after
// `firebase::rest::curl::ApplyTlsPolicy`, which leaves peer and host name
// verification on. libcurl is linked against a bundled BoringSSL there, which
// knows nothing about Android's trust store, so this:
//   - offers the key-exchange groups `X25519MLKEM768:X25519:P-256:P-384`
//     (when built with `FIREBASE_HTTP_BUNDLED_BORINGSSL`), and
//   - hands libcurl the system CA certificates as an in-memory PEM bundle
//     (`CURLOPT_CAINFO_BLOB`, and the same for the TLS leg to an HTTPS proxy).
//     The bundle is read once per process, from
//     `/apex/com.android.conscrypt/cacerts` or, when that has no certificates,
//     `/system/etc/security/cacerts`.
//
// Returns `CURLE_SSL_CACERT_BADFILE` when no certificate could be read; the
// caller must then fail the request rather than connect. Otherwise returns the
// first error from `curl_easy_setopt`, or `CURLE_OK`.
CURLcode ApplyAndroidTlsSettings(CURL* easy);

namespace internal {

// Returns the PEM certificate blocks of every regular file in `directory`,
// concatenated. Anything else in those files (Android appends a text dump of
// each certificate) is dropped. Returns an empty string when the directory
// cannot be read or holds no PEM certificate.
std::string ReadPemCertificatesFromDirectory(const std::string& directory);

}  // namespace internal

}  // namespace http
}  // namespace firebase

#endif  // FIREBASE_APP_HTTP_HTTP_TRANSPORT_CURL_PLATFORM_H_
