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

// What the Android libcurl backend decides from Android's answers. Nothing
// here touches JNI or the TLS library, so it also builds and is tested on
// desktop.

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/http/http_transport.h"
#include "app/http/http_transport_curl_internal.h"
#include "app/http/http_transport_curl_platform.h"

namespace firebase {
namespace http {
namespace internal {
namespace {

bool IsAsciiDigit(char c) { return c >= '0' && c <= '9'; }

bool IsAsciiLetter(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// Whether a URL with `scheme` is carried over TLS. Any other scheme counts as
// cleartext.
bool IsTlsScheme(std::string_view scheme) {
  return scheme == "https" || scheme == "wss";
}

// Whether `host` consists only of characters a host name or an IP address
// literal is written with, so that it cannot change the meaning of a URL it
// is placed in.
bool IsPlainHost(std::string_view host) {
  if (host.empty()) {
    return false;
  }
  for (char c : host) {
    if (!IsAsciiLetter(c) && !IsAsciiDigit(c) && c != '.' && c != '-' &&
        c != '_' && c != ':') {
      return false;
    }
  }
  return true;
}

// Returns `host` as the authority of a URL spells it: an IPv6 literal goes in
// brackets.
std::string HostForUrl(std::string_view host) {
  if (host.find(':') == std::string_view::npos) {
    return std::string(host);
  }
  return "[" + std::string(host) + "]";
}

}  // namespace

std::string NormalizeHost(std::string_view host) {
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
    host = host.substr(1, host.size() - 2);
  }
  if (!host.empty() && host.back() == '.') {
    host.remove_suffix(1);
  }
  std::string normalized(host);
  for (char& c : normalized) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return normalized;
}

bool MayBeIpLiteral(std::string_view host) {
  if (host.empty()) {
    return false;
  }
  if (host.find(':') != std::string_view::npos) {
    return true;
  }
  // The only IPv4 spelling libcurl treats as a literal is dotted decimal.
  for (char c : host) {
    if (!IsAsciiDigit(c) && c != '.') {
      return false;
    }
  }
  return true;
}

std::optional<CurlSetupError> CheckCleartextPolicy(AndroidPlatform& platform,
                                                   const UrlParts& url) {
  if (IsTlsScheme(url.scheme)) {
    return std::nullopt;
  }
  std::optional<bool> permitted = platform.IsCleartextPermitted(url.host);
  if (!permitted.has_value()) {
    return CurlSetupError{kHttpErrorCertificate,
                          kAndroidPlatformUnavailableError};
  }
  if (!*permitted) {
    return CurlSetupError{
        kHttpErrorInvalidRequest,
        "Cleartext traffic to " + url.host +
            " is not permitted by the app's Network Security Config."};
  }
  return std::nullopt;
}

std::optional<CurlSetupError> CheckRequestedProxy(const UrlParts& proxy) {
  // libcurl sends no server name to a TLS peer named by IP address, and the
  // server name is how `IsTlsPeerTrusted` knows which peer it is judging.
  if (proxy.scheme == "https" && MayBeIpLiteral(proxy.host)) {
    return CurlSetupError{
        kHttpErrorInvalidRequest,
        "An HTTPS proxy must be named by host name, not by IP address."};
  }
  return std::nullopt;
}

std::optional<std::string> SystemProxyForCurl(AndroidPlatform& platform,
                                              const UrlParts& url) {
  // Android keys its proxy settings by the http and https schemes.
  std::string lookup = IsTlsScheme(url.scheme) ? "https://" : "http://";
  lookup += HostForUrl(url.host);
  if (!url.port.empty()) {
    lookup += ":" + url.port;
  }
  std::optional<SystemProxy> proxy = platform.SelectProxy(lookup);
  if (!proxy.has_value()) {
    return std::nullopt;
  }
  if (proxy->type == "DIRECT") {
    return std::string();
  }
  std::string proxy_url;
  if (proxy->type == "HTTP") {
    proxy_url = "http://";
  } else if (proxy->type == "SOCKS") {
    // Like Android's HTTP stack, leave resolving the server's name to the
    // SOCKS proxy.
    proxy_url = "socks5h://";
  } else {
    return std::nullopt;
  }
  if (!IsPlainHost(proxy->host) || proxy->port < 1 || proxy->port > 65535) {
    return std::nullopt;
  }
  proxy_url += HostForUrl(proxy->host) + ":" + std::to_string(proxy->port);
  return proxy_url;
}

bool IsTlsPeerTrusted(AndroidPlatform& platform,
                      const std::vector<std::string_view>& der_chain,
                      std::string_view key_exchange,
                      std::string_view server_name, std::string_view url_host) {
  if (der_chain.empty() || key_exchange.empty()) {
    return false;
  }
  for (std::string_view certificate : der_chain) {
    if (certificate.empty()) {
      return false;
    }
  }
  // libcurl sends a server name exactly when it names the peer of this TLS
  // connection by host name, and that is the name it then checks the
  // certificate against. Without one the peer is named by IP address, which
  // only the server can be: `CheckRequestedProxy` refuses such an HTTPS proxy.
  std::string_view host = server_name;
  if (host.empty()) {
    if (!MayBeIpLiteral(url_host)) {
      return false;
    }
    host = url_host;
  }
  return platform.IsServerTrusted(der_chain, std::string(key_exchange),
                                  std::string(host));
}

}  // namespace internal
}  // namespace http
}  // namespace firebase
