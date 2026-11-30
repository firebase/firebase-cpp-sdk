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

#include <mutex>
#include <string>
#include <vector>

#include "curl/curl.h"

struct x509_store_st;  // The TLS library's X509_STORE.

namespace firebase {
namespace http {

// Message for the failure reported when `ApplyAndroidTlsSettings` returns
// `CURLE_SSL_CACERT_BADFILE`.
inline constexpr char kAndroidNoTrustedRootsError[] =
    "No trusted CA certificates could be read from the Android system store.";

// Android only. The libcurl backend calls this for every easy handle, after
// `firebase::rest::curl::ApplyTlsPolicy`, which leaves peer and host name
// verification on. libcurl is linked against a bundled BoringSSL there, which
// knows nothing about Android's trust store, so this applies the process-wide
// `internal::TrustStore` of the system CA certificates, read from
// `/apex/com.android.conscrypt/cacerts` or, when that has no certificates,
// `/system/etc/security/cacerts`.
//
// Returns `CURLE_SSL_CACERT_BADFILE` when no certificate could be loaded; the
// caller must then fail the request rather than connect. Otherwise returns the
// first error from `curl_easy_setopt`, or `CURLE_OK`.
CURLcode ApplyAndroidTlsSettings(CURL* easy);

namespace internal {

// Returns the PEM certificate blocks of every regular file in `directory`,
// concatenated. Anything else in those files (Android appends a text dump of
// each certificate) is dropped. Returns an empty string when the directory
// cannot be read or holds no PEM certificate.
std::string ReadPemCertificatesFromDirectory(const std::string& directory);

// The CA certificates found in a list of directories, parsed once and shared
// by every connection. Thread-safe. Must outlive the easy handles it is applied
// to.
class TrustStore {
 public:
  // `directories` are tried in order; the first one holding certificates is
  // used.
  explicit TrustStore(std::vector<std::string> directories);
  ~TrustStore();
  TrustStore(const TrustStore&) = delete;
  TrustStore& operator=(const TrustStore&) = delete;

  // Makes `easy` verify servers against these certificates, and offer the
  // key-exchange groups `X25519MLKEM768:X25519:P-256:P-384` when built with
  // `FIREBASE_HTTP_BUNDLED_BORINGSSL`. The certificates are loaded by the first
  // call; a load that finds none is repeated by the next call. Returns as
  // `ApplyAndroidTlsSettings` does.
  CURLcode ApplyTo(CURL* easy);

  // How many times the directories have been read and parsed.
  int load_count() const;

 private:
  const std::vector<std::string> directories_;
  mutable std::mutex mutex_;
  // Both are set together by a successful load and never change afterwards.
  x509_store_st* store_ = nullptr;
  std::string pem_;
  int load_count_ = 0;
};

}  // namespace internal

}  // namespace http
}  // namespace firebase

#endif  // FIREBASE_APP_HTTP_HTTP_TRANSPORT_CURL_PLATFORM_H_
