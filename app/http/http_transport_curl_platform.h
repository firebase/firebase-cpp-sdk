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

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/http/http_transport_curl_internal.h"
#include "curl/curl.h"

namespace firebase {
namespace http {

// Message of the failure reported when Android could not be asked about a
// connection.
inline constexpr char kAndroidPlatformUnavailableError[] =
    "Android's network security settings could not be read, so the connection "
    "was not attempted.";

// Android only. The libcurl backend calls this for every easy handle, after
// `firebase::rest::curl::ApplyTlsPolicy`, which leaves peer and host name
// verification on. It leaves three decisions about the connection to Android,
// as the platform's own HTTP stack does:
//
// * Cleartext. A `url` that is not `https` or `wss` is refused with
//   `kHttpErrorInvalidRequest` unless
//   `NetworkSecurityPolicy.isCleartextTrafficPermitted(host)` allows it.
// * Proxy. When `proxy_url` is empty, `CURLOPT_PROXY` is set to the first
//   proxy `ProxySelector.getDefault().select()` names for `url`, which covers
//   manual, PAC and VPN proxies, or to "" (connect directly) when it names
//   none. A non-empty `proxy_url` is left for the caller to apply; one that
//   names an HTTPS proxy by IP address is refused with
//   `kHttpErrorInvalidRequest`.
// * Trust. libcurl's bundled BoringSSL performs the TLS handshake, offering
//   the key-exchange groups `X25519MLKEM768:X25519:P-256:P-384`, but whether
//   the peer's certificate chain is trusted is the verdict of
//   `X509TrustManagerExtensions.checkServerTrusted` on the default trust
//   manager, which applies the app's Network Security Config and the device's
//   system and user certificate stores. This holds for the server and for an
//   HTTPS proxy, and for resumed sessions. libcurl checks the host name.
//
// Returns the failure when the connection must not be attempted. When Android
// cannot be asked (no `firebase::App` has been created to supply the Java VM,
// or a JNI call fails), that is `kHttpErrorCertificate` with
// `kAndroidPlatformUnavailableError` here, and a failed certificate
// verification during the handshake.
std::optional<CurlSetupError> ApplyAndroidConnectionSettings(
    CURL* easy, const std::string& url, const std::string& proxy_url);

namespace internal {

// One entry of the list `java.net.ProxySelector.select()` returns.
struct SystemProxy {
  // The name of its `java.net.Proxy.Type`: "DIRECT", "HTTP" or "SOCKS".
  std::string type;
  // The host and port of its address. Not used for "DIRECT".
  std::string host;
  int port = 0;
};

// The questions the Android backend asks the platform. The implementation in
// `http_transport_curl_android.cc` asks over JNI; tests supply their own.
class AndroidPlatform {
 public:
  virtual ~AndroidPlatform() = default;

  // `NetworkSecurityPolicy.isCleartextTrafficPermitted(host)`, or nullopt when
  // Android could not be asked.
  virtual std::optional<bool> IsCleartextPermitted(const std::string& host) = 0;

  // The first proxy `ProxySelector.getDefault().select(url)` names, a "DIRECT"
  // one when it names none, or nullopt when Android could not be asked.
  virtual std::optional<SystemProxy> SelectProxy(const std::string& url) = 0;

  // Whether `X509TrustManagerExtensions.checkServerTrusted(chain, auth_type,
  // host)` accepted `der_chain`, the peer's DER certificates, leaf first.
  // False when it threw or Android could not be asked.
  virtual bool IsServerTrusted(const std::vector<std::string_view>& der_chain,
                               const std::string& auth_type,
                               const std::string& host) = 0;
};

// The scheme, host and port of a URL as libcurl parsed it.
struct UrlParts {
  // Lower case. Empty when the URL names no scheme.
  std::string scheme;
  // In the form `NormalizeHost` returns.
  std::string host;
  // Empty when the URL names no port.
  std::string port;
};

// Returns `host` in the form libcurl names a TLS peer by, which is also the
// form Android is asked about: lower case, without the brackets of an IPv6
// literal and without a trailing dot.
std::string NormalizeHost(std::string_view host);

// Whether `host`, in the form `NormalizeHost` returns, may be an IP address
// literal. True for every host libcurl treats as one, which are the TLS peers
// it sends no server name to, and also for any other host written with digits
// and dots alone.
bool MayBeIpLiteral(std::string_view host);

// Returns the failure for a request to `url` that must not be sent in
// cleartext, or nullopt when `url` is `https` or `wss` or Android permits
// cleartext traffic to its host.
std::optional<CurlSetupError> CheckCleartextPolicy(AndroidPlatform& platform,
                                                   const UrlParts& url);

// Returns the failure for a caller-supplied `proxy` whose TLS connection
// `IsTlsPeerTrusted` could not tell from the one to the server: an HTTPS proxy
// named by IP address.
std::optional<CurlSetupError> CheckRequestedProxy(const UrlParts& proxy);

// Returns the `CURLOPT_PROXY` value for a request to `url` whose caller named
// no proxy: the proxy Android selects, or "" to connect directly. Returns
// nullopt when Android could not be asked or selects a proxy that libcurl
// cannot be told about.
std::optional<std::string> SystemProxyForCurl(AndroidPlatform& platform,
                                              const UrlParts& url);

// Whether Android trusts the TLS peer that presented `der_chain` (DER
// certificates, leaf first) in a handshake that negotiated `key_exchange`
// (BoringSSL's `SSL_CIPHER_get_kx_name`). `server_name` is the server name
// libcurl sent in the handshake, or empty when it sent none; `url_host` is the
// host of the request URL. False when anything needed to ask is missing.
bool IsTlsPeerTrusted(AndroidPlatform& platform,
                      const std::vector<std::string_view>& der_chain,
                      std::string_view key_exchange,
                      std::string_view server_name, std::string_view url_host);

}  // namespace internal

}  // namespace http
}  // namespace firebase

#endif  // FIREBASE_APP_HTTP_HTTP_TRANSPORT_CURL_PLATFORM_H_
