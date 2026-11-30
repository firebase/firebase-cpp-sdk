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
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/http/http_transport_curl_platform.h"
#include "app/rest/curl/curl_handles.h"
#include "curl/curl.h"
#include "openssl/bio.h"
#include "openssl/err.h"
#include "openssl/pem.h"
#include "openssl/ssl.h"
#include "openssl/x509.h"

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

// Parses the certificates in `pem` into a new store. Returns nullptr when none
// could be parsed.
X509_STORE* NewStoreFromPem(const std::string& pem) {
  BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
  X509_STORE* store = X509_STORE_new();
  int added = 0;
  if (bio != nullptr && store != nullptr) {
    // A block that does not parse is skipped rather than ending the load. The
    // loop ends when the buffer is used up, or when a read consumes nothing.
    size_t remaining = BIO_pending(bio);
    while (remaining > 0) {
      X509* certificate = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
      if (certificate != nullptr) {
        added += X509_STORE_add_cert(store, certificate);
        X509_free(certificate);
      }
      size_t left = BIO_pending(bio);
      if (left >= remaining) {
        break;
      }
      remaining = left;
    }
  }
  BIO_free(bio);
  // Reaching the end of the buffer, or a bad block, queues errors on this
  // thread that must not be mistaken for a later TLS failure.
  ERR_clear_error();
  if (added == 0) {
    X509_STORE_free(store);
    return nullptr;
  }
  return store;
}

// CURLOPT_SSL_CTX_FUNCTION callback. libcurl calls it for each new TLS
// connection once it has finished setting up `ssl_ctx`, so nothing libcurl
// does afterwards replaces `store`, which is then the only store the peer's
// chain is verified against. An error return aborts the connection.
CURLcode UseTrustStore(CURL* /*easy*/, void* ssl_ctx, void* store) {
  return SSL_CTX_set1_verify_cert_store(static_cast<SSL_CTX*>(ssl_ctx),
                                        static_cast<X509_STORE*>(store)) == 1
             ? CURLE_OK
             : CURLE_SSL_CACERT_BADFILE;
}

}  // namespace

CURLcode ApplyAndroidTlsSettings(CURL* easy) {
  // Never destroyed: easy handles keep pointing into it.
  static internal::TrustStore* const system_roots =
      new internal::TrustStore(std::vector<std::string>(
          std::begin(kSystemCaDirectories), std::end(kSystemCaDirectories)));
  return system_roots->ApplyTo(easy);
}

namespace internal {

TrustStore::TrustStore(std::vector<std::string> directories)
    : directories_(std::move(directories)) {}

TrustStore::~TrustStore() { X509_STORE_free(store_); }

CURLcode TrustStore::ApplyTo(CURL* easy) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (store_ == nullptr) {
    ++load_count_;
    for (const std::string& directory : directories_) {
      std::string pem = ReadPemCertificatesFromDirectory(directory);
      X509_STORE* store = pem.empty() ? nullptr : NewStoreFromPem(pem);
      if (store != nullptr) {
        store_ = store;
        pem_ = std::move(pem);
        break;
      }
    }
    if (store_ == nullptr) {
      return CURLE_SSL_CACERT_BADFILE;
    }
  }

  CURLcode first_error = CURLE_OK;
#ifdef FIREBASE_HTTP_BUNDLED_BORINGSSL
  ApplyOpt(easy, CURLOPT_SSL_EC_CURVES, kKeyExchangeGroups, &first_error);
#endif  // FIREBASE_HTTP_BUNDLED_BORINGSSL

  // The connection to the server gets the parsed store rather than
  // CURLOPT_CAINFO_BLOB: libcurl parses a CA blob again for every new
  // connection (it only reuses the store it builds from a CA file or
  // directory), which here would mean every system certificate each time.
  // Clear any default CA path/bundle so libcurl relies solely on UseTrustStore.
  ApplyOpt(easy, CURLOPT_CAINFO, static_cast<const char*>(nullptr),
           &first_error);
  ApplyOpt(easy, CURLOPT_CAPATH, static_cast<const char*>(nullptr),
           &first_error);
  ApplyOpt(easy, CURLOPT_SSL_CTX_FUNCTION, UseTrustStore, &first_error);
  ApplyOpt(easy, CURLOPT_SSL_CTX_DATA, store_, &first_error);

  // The TLS leg to an HTTPS proxy is rare enough to keep the blob.
  curl_blob blob;
  blob.data = const_cast<char*>(pem_.data());
  blob.len = pem_.size();
  blob.flags = CURL_BLOB_NOCOPY;
  ApplyOpt(easy, CURLOPT_PROXY_CAINFO_BLOB, &blob, &first_error);
  return first_error;
}

int TrustStore::load_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return load_count_;
}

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
