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

#include <dirent.h>
#include <sys/stat.h>

#include <cstddef>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "app/http/http_transport_curl_platform.h"
#include "app/rest/curl/curl_handles.h"
#include "curl/curl.h"

namespace firebase {
namespace http {
namespace {

using ::firebase::rest::curl::ApplyOpt;

// Where Android keeps the system CA certificates, one file per certificate,
// most preferred first. Android 14 and later ship them in the updatable
// Conscrypt module; older releases only have the system partition copy.
constexpr const char* kSystemCaDirectories[] = {
    "/apex/com.android.conscrypt/cacerts",
    "/system/etc/security/cacerts",
};

#ifdef FIREBASE_HTTP_BUNDLED_BORINGSSL
// Key-exchange groups offered in the TLS handshake, most preferred first: the
// post-quantum hybrid, then the classical groups for servers without it.
constexpr char kKeyExchangeGroups[] = "X25519MLKEM768:X25519:P-256:P-384";
#endif  // FIREBASE_HTTP_BUNDLED_BORINGSSL

constexpr std::string_view kPemCertificateBegin = "-----BEGIN CERTIFICATE-----";
constexpr std::string_view kPemCertificateEnd = "-----END CERTIFICATE-----";

// Returns the contents of the regular file at `path`, or an empty string.
std::string ReadRegularFile(const std::string& path) {
  std::string contents;
  struct stat st;
  if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    return contents;
  }
  FILE* file = fopen(path.c_str(), "rbe");
  if (file == nullptr) {
    return contents;
  }
  char buffer[4096];
  size_t read = 0;
  while ((read = fread(buffer, 1, sizeof(buffer), file)) > 0) {
    contents.append(buffer, read);
  }
  fclose(file);
  return contents;
}

// Returns every PEM certificate block in `contents`, each followed by a
// newline.
std::string ExtractPemCertificates(std::string_view contents) {
  std::string pem;
  size_t position = 0;
  while (true) {
    size_t begin = contents.find(kPemCertificateBegin, position);
    if (begin == std::string_view::npos) {
      break;
    }
    size_t end =
        contents.find(kPemCertificateEnd, begin + kPemCertificateBegin.size());
    if (end == std::string_view::npos) {
      break;
    }
    end += kPemCertificateEnd.size();
    pem.append(contents.substr(begin, end - begin));
    pem.push_back('\n');
    position = end;
  }
  return pem;
}

// Returns the system CA certificates as one PEM bundle, or nullptr when none
// could be read. A successful read is kept for the life of the process, so
// libcurl can reference it without copying; a failed one is retried by the
// next request.
const std::string* SystemRootsPem() {
  static std::mutex* const mutex = new std::mutex();
  static const std::string* roots = nullptr;
  std::lock_guard<std::mutex> lock(*mutex);
  if (roots == nullptr) {
    for (const char* directory : kSystemCaDirectories) {
      std::string pem = internal::ReadPemCertificatesFromDirectory(directory);
      if (!pem.empty()) {
        roots = new std::string(std::move(pem));
        break;
      }
    }
  }
  return roots;
}

}  // namespace

CURLcode ApplyAndroidTlsSettings(CURL* easy) {
  CURLcode first_error = CURLE_OK;
#ifdef FIREBASE_HTTP_BUNDLED_BORINGSSL
  ApplyOpt(easy, CURLOPT_SSL_EC_CURVES, kKeyExchangeGroups, &first_error);
#endif  // FIREBASE_HTTP_BUNDLED_BORINGSSL

  const std::string* roots = SystemRootsPem();
  if (roots == nullptr) {
    return CURLE_SSL_CACERT_BADFILE;
  }
  curl_blob blob;
  blob.data = const_cast<char*>(roots->data());
  blob.len = roots->size();
  blob.flags = CURL_BLOB_NOCOPY;
  ApplyOpt(easy, CURLOPT_CAINFO_BLOB, &blob, &first_error);
  ApplyOpt(easy, CURLOPT_PROXY_CAINFO_BLOB, &blob, &first_error);
  return first_error;
}

namespace internal {

std::string ReadPemCertificatesFromDirectory(const std::string& directory) {
  std::string pem;
  DIR* dir = opendir(directory.c_str());
  if (dir == nullptr) {
    return pem;
  }
  while (const dirent* entry = readdir(dir)) {
    pem.append(ExtractPemCertificates(
        ReadRegularFile(directory + "/" + entry->d_name)));
  }
  closedir(dir);
  return pem;
}

}  // namespace internal

}  // namespace http
}  // namespace firebase
