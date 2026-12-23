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

#include <jni.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/http/http_transport.h"
#include "app/http/http_transport_curl_internal.h"
#include "app/http/http_transport_curl_platform.h"
#include "app/rest/curl/curl_handles.h"
#include "app/src/util_android.h"
#include "curl/curl.h"
#include "openssl/ex_data.h"
#include "openssl/pool.h"
#include "openssl/ssl.h"

namespace firebase {
namespace http {
namespace {

using ::firebase::rest::curl::ApplyOpt;

#ifdef FIREBASE_HTTP_BUNDLED_BORINGSSL
// Key-exchange groups offered in the TLS handshake, most preferred first: the
// post-quantum hybrid, then the classical groups for servers without it.
constexpr char kKeyExchangeGroups[] = "X25519MLKEM768:X25519:P-256:P-384";
#endif  // FIREBASE_HTTP_BUNDLED_BORINGSSL

// The flags libcurl parses a request URL and a proxy URL with, and reads their
// hosts with. Using the same ones means every check here is made on the host
// libcurl goes on to connect to.
constexpr unsigned int kRequestUrlFlags =
    CURLU_GUESS_SCHEME | CURLU_NON_SUPPORT_SCHEME | CURLU_DISALLOW_USER;
constexpr unsigned int kRequestHostFlags = 0;
constexpr unsigned int kProxyUrlFlags =
    CURLU_GUESS_SCHEME | CURLU_NON_SUPPORT_SCHEME;
constexpr unsigned int kProxyHostFlags = CURLU_URLDECODE;

// The process's Java VM, known once a `firebase::App` has supplied it.
std::atomic<JavaVM*> g_java_vm{nullptr};

// Returns the JNI environment of the calling thread, first attaching the
// thread to the Java VM if it is a native one; it is detached again when it
// exits. Returns nullptr when no `firebase::App` has been created yet, which
// is where the VM comes from, or when the thread cannot be attached.
JNIEnv* GetJniEnv() {
  JavaVM* java_vm = g_java_vm.load();
  if (java_vm != nullptr) {
    return util::GetThreadsafeJNIEnv(java_vm);
  }
  JNIEnv* env = util::GetJNIEnvFromApp();
  if (env != nullptr && env->GetJavaVM(&java_vm) == JNI_OK) {
    g_java_vm.store(java_vm);
  }
  return env;
}

// A JNI local reference frame: the local references created while it exists
// are released with it. The worker threads never return to Java, so nothing
// else would release them.
class LocalFrame {
 public:
  explicit LocalFrame(JNIEnv* env)
      : env_(env), pushed_(env->PushLocalFrame(kCapacity) == 0) {
    if (!pushed_) {
      util::CheckAndClearJniExceptions(env_);
    }
  }
  ~LocalFrame() {
    if (pushed_) {
      env_->PopLocalFrame(nullptr);
    }
  }
  LocalFrame(const LocalFrame&) = delete;
  LocalFrame& operator=(const LocalFrame&) = delete;

  bool ok() const { return pushed_; }

 private:
  static constexpr jint kCapacity = 64;

  JNIEnv* const env_;
  const bool pushed_;
};

// Looks up the classes, methods and objects of `JniCache`. Once a lookup has
// failed or thrown, `ok()` is false and every later lookup returns null. The
// global references it made are released again unless `Keep()` is called.
class JniLookup {
 public:
  explicit JniLookup(JNIEnv* env) : env_(env) {}
  ~JniLookup() {
    for (jobject global : globals_) {
      env_->DeleteGlobalRef(global);
    }
  }
  JniLookup(const JniLookup&) = delete;
  JniLookup& operator=(const JniLookup&) = delete;

  JNIEnv* env() const { return env_; }
  bool ok() const { return ok_; }
  void Fail() { ok_ = false; }

  // Leaves the global references to the caller, if every lookup succeeded.
  bool Keep() {
    if (ok_) {
      globals_.clear();
    }
    return ok_;
  }

  // Records the outcome of the JNI call that produced `value`, which fails
  // when it threw or returned null. Returns `value`, or null after a failure.
  template <typename T>
  T Check(T value) {
    if (util::CheckAndClearJniExceptions(env_) || value == nullptr) {
      ok_ = false;
    }
    return ok_ ? value : nullptr;
  }

  // Records the outcome of a JNI call that returns nothing.
  void CheckNoException() {
    if (util::CheckAndClearJniExceptions(env_)) {
      ok_ = false;
    }
  }

  // Returns a global reference to `local`.
  jobject Global(jobject local) {
    if (Check(local) == nullptr) {
      return nullptr;
    }
    jobject global = Check(env_->NewGlobalRef(local));
    if (global != nullptr) {
      globals_.push_back(global);
    }
    return global;
  }

  jclass Class(const char* name) {
    return static_cast<jclass>(Global(ok_ ? env_->FindClass(name) : nullptr));
  }

  // Returns a local class reference (freed when the enclosing LocalFrame pops).
  // Use for temporary lookups whose jclass is not stored in JniCache.
  jclass LocalClass(const char* name) {
    return static_cast<jclass>(Check(ok_ ? env_->FindClass(name) : nullptr));
  }

  jmethodID Method(jclass clazz, const char* name, const char* signature) {
    return Check(ok_ ? env_->GetMethodID(clazz, name, signature) : nullptr);
  }

  jmethodID StaticMethod(jclass clazz, const char* name,
                         const char* signature) {
    return Check(ok_ ? env_->GetStaticMethodID(clazz, name, signature)
                     : nullptr);
  }

 private:
  JNIEnv* const env_;
  bool ok_ = true;
  std::vector<jobject> globals_;
};

// What every call into Android needs, resolved once per process. The classes
// and objects are global references. All of the classes belong to the Android
// framework, so they resolve from a thread that was attached natively.
struct JniCache {
  jclass byte_array_input_stream = nullptr;
  jmethodID byte_array_input_stream_new = nullptr;
  jclass certificate_factory = nullptr;
  jmethodID certificate_factory_get_instance = nullptr;
  jmethodID certificate_factory_generate_certificate = nullptr;
  jclass x509_certificate = nullptr;
  // An `android.net.http.X509TrustManagerExtensions` around the default trust
  // manager.
  jobject trust_manager = nullptr;
  jmethodID trust_manager_check_server_trusted = nullptr;

  // The `android.security.NetworkSecurityPolicy` singleton.
  jobject network_security_policy = nullptr;
  jmethodID network_security_policy_is_cleartext_traffic_permitted = nullptr;

  jclass uri = nullptr;
  jmethodID uri_new = nullptr;
  jmethodID uri_get_host = nullptr;
  jclass proxy_selector = nullptr;
  jmethodID proxy_selector_get_default = nullptr;
  jmethodID proxy_selector_select = nullptr;
  jmethodID list_size = nullptr;
  jmethodID list_get = nullptr;
  jmethodID proxy_type = nullptr;
  jmethodID proxy_address = nullptr;
  jmethodID enum_name = nullptr;
  jclass inet_socket_address = nullptr;
  jmethodID inet_socket_address_get_host_string = nullptr;
  jmethodID inet_socket_address_get_port = nullptr;
};

// Returns a local reference to a new `X509TrustManagerExtensions` around the
// first `X509TrustManager` of the default `TrustManagerFactory`, or null. That
// trust manager is the one Android builds from the app's Network Security
// Config; the extensions give it the host name so that per-domain trust
// anchors and pins apply.
jobject NewDefaultTrustManager(JniLookup& jni) {
  JNIEnv* env = jni.env();
  jclass factory_class = jni.LocalClass("javax/net/ssl/TrustManagerFactory");
  jmethodID get_default_algorithm = jni.StaticMethod(
      factory_class, "getDefaultAlgorithm", "()Ljava/lang/String;");
  jmethodID get_instance = jni.StaticMethod(
      factory_class, "getInstance",
      "(Ljava/lang/String;)Ljavax/net/ssl/TrustManagerFactory;");
  jmethodID init =
      jni.Method(factory_class, "init", "(Ljava/security/KeyStore;)V");
  jmethodID get_trust_managers = jni.Method(factory_class, "getTrustManagers",
                                            "()[Ljavax/net/ssl/TrustManager;");
  jclass x509_trust_manager = jni.LocalClass("javax/net/ssl/X509TrustManager");
  jclass extensions =
      jni.LocalClass("android/net/http/X509TrustManagerExtensions");
  jmethodID extensions_new =
      jni.Method(extensions, "<init>", "(Ljavax/net/ssl/X509TrustManager;)V");
  if (!jni.ok()) {
    return nullptr;
  }

  jobject algorithm = jni.Check(
      env->CallStaticObjectMethod(factory_class, get_default_algorithm));
  if (algorithm == nullptr) {
    return nullptr;
  }
  jobject factory = jni.Check(
      env->CallStaticObjectMethod(factory_class, get_instance, algorithm));
  if (factory == nullptr) {
    return nullptr;
  }
  // A null KeyStore selects the platform's own trust anchors.
  env->CallVoidMethod(factory, init, static_cast<jobject>(nullptr));
  jni.CheckNoException();
  if (!jni.ok()) {
    return nullptr;
  }
  auto managers = static_cast<jobjectArray>(
      jni.Check(env->CallObjectMethod(factory, get_trust_managers)));
  if (managers == nullptr) {
    return nullptr;
  }
  const jsize count = env->GetArrayLength(managers);
  for (jsize i = 0; i < count; ++i) {
    jobject manager = env->GetObjectArrayElement(managers, i);
    if (manager != nullptr && env->IsInstanceOf(manager, x509_trust_manager)) {
      return jni.Check(env->NewObject(extensions, extensions_new, manager));
    }
  }
  jni.Fail();
  return nullptr;
}

// Returns the resolved cache, or null when any part of it is missing.
std::unique_ptr<JniCache> LoadJniCache(JNIEnv* env) {
  LocalFrame frame(env);
  if (!frame.ok()) {
    return nullptr;
  }
  JniLookup jni(env);
  auto cache = std::make_unique<JniCache>();

  cache->byte_array_input_stream = jni.Class("java/io/ByteArrayInputStream");
  cache->byte_array_input_stream_new =
      jni.Method(cache->byte_array_input_stream, "<init>", "([B)V");
  cache->certificate_factory =
      jni.Class("java/security/cert/CertificateFactory");
  cache->certificate_factory_get_instance = jni.StaticMethod(
      cache->certificate_factory, "getInstance",
      "(Ljava/lang/String;)Ljava/security/cert/CertificateFactory;");
  cache->certificate_factory_generate_certificate =
      jni.Method(cache->certificate_factory, "generateCertificate",
                 "(Ljava/io/InputStream;)Ljava/security/cert/Certificate;");
  cache->x509_certificate = jni.Class("java/security/cert/X509Certificate");
  cache->trust_manager = jni.Global(NewDefaultTrustManager(jni));
  cache->trust_manager_check_server_trusted =
      jni.Method(jni.LocalClass("android/net/http/X509TrustManagerExtensions"),
                 "checkServerTrusted",
                 "([Ljava/security/cert/X509Certificate;Ljava/lang/String;"
                 "Ljava/lang/String;)Ljava/util/List;");

  jclass policy_class =
      jni.LocalClass("android/security/NetworkSecurityPolicy");
  jmethodID policy_get_instance =
      jni.StaticMethod(policy_class, "getInstance",
                       "()Landroid/security/NetworkSecurityPolicy;");
  cache->network_security_policy = jni.Global(
      jni.ok() ? env->CallStaticObjectMethod(policy_class, policy_get_instance)
               : nullptr);
  cache->network_security_policy_is_cleartext_traffic_permitted = jni.Method(
      policy_class, "isCleartextTrafficPermitted", "(Ljava/lang/String;)Z");

  cache->uri = jni.Class("java/net/URI");
  cache->uri_new = jni.Method(cache->uri, "<init>", "(Ljava/lang/String;)V");
  cache->uri_get_host =
      jni.Method(cache->uri, "getHost", "()Ljava/lang/String;");
  cache->proxy_selector = jni.Class("java/net/ProxySelector");
  cache->proxy_selector_get_default = jni.StaticMethod(
      cache->proxy_selector, "getDefault", "()Ljava/net/ProxySelector;");
  cache->proxy_selector_select = jni.Method(cache->proxy_selector, "select",
                                            "(Ljava/net/URI;)Ljava/util/List;");
  jclass list = jni.LocalClass("java/util/List");
  cache->list_size = jni.Method(list, "size", "()I");
  cache->list_get = jni.Method(list, "get", "(I)Ljava/lang/Object;");
  jclass proxy = jni.LocalClass("java/net/Proxy");
  cache->proxy_type = jni.Method(proxy, "type", "()Ljava/net/Proxy$Type;");
  cache->proxy_address =
      jni.Method(proxy, "address", "()Ljava/net/SocketAddress;");
  cache->enum_name = jni.Method(jni.LocalClass("java/lang/Enum"), "name",
                                "()Ljava/lang/String;");
  cache->inet_socket_address = jni.Class("java/net/InetSocketAddress");
  cache->inet_socket_address_get_host_string = jni.Method(
      cache->inet_socket_address, "getHostString", "()Ljava/lang/String;");
  cache->inet_socket_address_get_port =
      jni.Method(cache->inet_socket_address, "getPort", "()I");

  if (!jni.Keep()) {
    return nullptr;
  }
  return cache;
}

// The JNI environment of the calling thread together with the cache. Both are
// null when Android cannot be asked anything.
struct Jni {
  JNIEnv* env = nullptr;
  const JniCache* cache = nullptr;
};

Jni GetJni() {
  static std::mutex mutex;
  // Never destroyed. A load that fails is repeated by the next call.
  static const JniCache* cache = nullptr;

  JNIEnv* env = GetJniEnv();
  if (env == nullptr) {
    return Jni{};
  }
  std::lock_guard<std::mutex> lock(mutex);
  if (cache == nullptr) {
    cache = LoadJniCache(env).release();
  }
  if (cache == nullptr) {
    return Jni{};
  }
  return Jni{env, cache};
}

// Returns a local reference to `text` as a Java string, or null. Only visible
// ASCII is accepted, which is all a host name, a URL or a key-exchange name
// holds and is the same in the modified UTF-8 that JNI expects.
jstring NewJavaString(JNIEnv* env, const std::string& text) {
  for (char c : text) {
    if (c < 0x21 || c > 0x7e) {
      return nullptr;
    }
  }
  jstring result = env->NewStringUTF(text.c_str());
  util::CheckAndClearJniExceptions(env);
  return result;
}

// Asks Android over JNI. Every method fails the same way when the Java VM
// cannot be reached, a class or method is missing or a call throws: with the
// answer that lets nothing through.
class JniPlatform : public internal::AndroidPlatform {
 public:
  std::optional<bool> IsCleartextPermitted(const std::string& host) override {
    Jni jni = GetJni();
    if (jni.env == nullptr) {
      return std::nullopt;
    }
    JNIEnv* env = jni.env;
    LocalFrame frame(env);
    jstring j_host = frame.ok() ? NewJavaString(env, host) : nullptr;
    if (j_host == nullptr) {
      return std::nullopt;
    }
    jboolean permitted = env->CallBooleanMethod(
        jni.cache->network_security_policy,
        jni.cache->network_security_policy_is_cleartext_traffic_permitted,
        j_host);
    if (util::CheckAndClearJniExceptions(env)) {
      return std::nullopt;
    }
    return permitted == JNI_TRUE;
  }

  std::optional<internal::SystemProxy> SelectProxy(
      const std::string& url) override {
    Jni jni = GetJni();
    if (jni.env == nullptr) {
      return std::nullopt;
    }
    JNIEnv* env = jni.env;
    const JniCache& cache = *jni.cache;
    LocalFrame frame(env);
    jstring j_url = frame.ok() ? NewJavaString(env, url) : nullptr;
    if (j_url == nullptr) {
      return std::nullopt;
    }
    jobject uri = env->NewObject(cache.uri, cache.uri_new, j_url);
    if (util::CheckAndClearJniExceptions(env) || uri == nullptr) {
      return std::nullopt;
    }
    internal::SystemProxy direct;
    direct.type = "DIRECT";
    // `select` throws for a URI in which Java finds no host. Android's HTTP
    // stack connects directly then, as it does when there is no selector or
    // the selector names no proxy.
    jobject uri_host = env->CallObjectMethod(uri, cache.uri_get_host);
    if (util::CheckAndClearJniExceptions(env)) {
      return std::nullopt;
    }
    if (uri_host == nullptr) {
      return direct;
    }
    jobject selector = env->CallStaticObjectMethod(
        cache.proxy_selector, cache.proxy_selector_get_default);
    if (util::CheckAndClearJniExceptions(env)) {
      return std::nullopt;
    }
    if (selector == nullptr) {
      return direct;
    }
    jobject proxies =
        env->CallObjectMethod(selector, cache.proxy_selector_select, uri);
    if (util::CheckAndClearJniExceptions(env)) {
      return std::nullopt;
    }
    if (proxies == nullptr) {
      return direct;
    }
    const jint count = env->CallIntMethod(proxies, cache.list_size);
    if (util::CheckAndClearJniExceptions(env)) {
      return std::nullopt;
    }
    if (count == 0) {
      return direct;
    }
    jobject proxy = env->CallObjectMethod(proxies, cache.list_get, 0);
    if (util::CheckAndClearJniExceptions(env) || proxy == nullptr) {
      return std::nullopt;
    }
    jobject type = env->CallObjectMethod(proxy, cache.proxy_type);
    if (util::CheckAndClearJniExceptions(env) || type == nullptr) {
      return std::nullopt;
    }
    jobject type_name = env->CallObjectMethod(type, cache.enum_name);
    if (util::CheckAndClearJniExceptions(env) || type_name == nullptr) {
      return std::nullopt;
    }
    internal::SystemProxy selected;
    selected.type = util::JniStringToString(env, type_name);
    if (selected.type == direct.type) {
      return selected;
    }
    jobject address = env->CallObjectMethod(proxy, cache.proxy_address);
    if (util::CheckAndClearJniExceptions(env) || address == nullptr ||
        !env->IsInstanceOf(address, cache.inet_socket_address)) {
      return std::nullopt;
    }
    jobject address_host = env->CallObjectMethod(
        address, cache.inet_socket_address_get_host_string);
    if (util::CheckAndClearJniExceptions(env) || address_host == nullptr) {
      return std::nullopt;
    }
    selected.host = util::JniStringToString(env, address_host);
    selected.port =
        env->CallIntMethod(address, cache.inet_socket_address_get_port);
    if (util::CheckAndClearJniExceptions(env)) {
      return std::nullopt;
    }
    return selected;
  }

  bool IsServerTrusted(const std::vector<std::string_view>& der_chain,
                       const std::string& auth_type,
                       const std::string& host) override {
    Jni jni = GetJni();
    if (jni.env == nullptr) {
      return false;
    }
    JNIEnv* env = jni.env;
    const JniCache& cache = *jni.cache;
    LocalFrame frame(env);
    jstring j_auth_type = frame.ok() ? NewJavaString(env, auth_type) : nullptr;
    jstring j_host = frame.ok() ? NewJavaString(env, host) : nullptr;
    jstring x509 = frame.ok() ? env->NewStringUTF("X.509") : nullptr;
    if (util::CheckAndClearJniExceptions(env) || j_auth_type == nullptr ||
        j_host == nullptr || x509 == nullptr) {
      return false;
    }
    jobject factory = env->CallStaticObjectMethod(
        cache.certificate_factory, cache.certificate_factory_get_instance,
        x509);
    if (util::CheckAndClearJniExceptions(env) || factory == nullptr) {
      return false;
    }
    jobjectArray chain = env->NewObjectArray(
        static_cast<jsize>(der_chain.size()), cache.x509_certificate, nullptr);
    if (util::CheckAndClearJniExceptions(env) || chain == nullptr) {
      return false;
    }
    for (size_t i = 0; i < der_chain.size(); ++i) {
      const jsize der_size = static_cast<jsize>(der_chain[i].size());
      jbyteArray der = env->NewByteArray(der_size);
      if (util::CheckAndClearJniExceptions(env) || der == nullptr) {
        return false;
      }
      env->SetByteArrayRegion(
          der, 0, der_size,
          reinterpret_cast<const jbyte*>(der_chain[i].data()));
      jobject stream = env->NewObject(cache.byte_array_input_stream,
                                      cache.byte_array_input_stream_new, der);
      if (util::CheckAndClearJniExceptions(env) || stream == nullptr) {
        return false;
      }
      jobject certificate = env->CallObjectMethod(
          factory, cache.certificate_factory_generate_certificate, stream);
      if (util::CheckAndClearJniExceptions(env) || certificate == nullptr) {
        return false;
      }
      // Throws for anything that is not an X509Certificate.
      env->SetObjectArrayElement(chain, static_cast<jsize>(i), certificate);
      if (util::CheckAndClearJniExceptions(env)) {
        return false;
      }
      env->DeleteLocalRef(certificate);
      env->DeleteLocalRef(stream);
      env->DeleteLocalRef(der);
    }
    // Returns the chain it built up to a trust anchor, and throws a
    // CertificateException for a chain it does not trust.
    jobject verified_chain = env->CallObjectMethod(
        cache.trust_manager, cache.trust_manager_check_server_trusted, chain,
        j_auth_type, j_host);
    return !util::CheckAndClearJniExceptions(env) && verified_chain != nullptr;
  }
};

internal::AndroidPlatform& Platform() {
  static JniPlatform* const platform = new JniPlatform();
  return *platform;
}

struct CurlUrlCleanup {
  void operator()(CURLU* url) const { curl_url_cleanup(url); }
};

// Returns one part of `url`, or nullopt when it has no such part.
std::optional<std::string> GetUrlPart(CURLU* url, CURLUPart part,
                                      unsigned int flags) {
  char* value = nullptr;
  if (curl_url_get(url, part, &value, flags) != CURLUE_OK || value == nullptr) {
    return std::nullopt;
  }
  std::string result(value);
  curl_free(value);
  return result;
}

// Parses `text` as libcurl does when given `url_flags`, and reads the host as
// libcurl does when given `host_flags`. Returns nullopt when libcurl rejects
// it or finds no host in it.
std::optional<internal::UrlParts> ParseUrl(const std::string& text,
                                           unsigned int url_flags,
                                           unsigned int host_flags) {
  std::unique_ptr<CURLU, CurlUrlCleanup> url(curl_url());
  if (url == nullptr || curl_url_set(url.get(), CURLUPART_URL, text.c_str(),
                                     url_flags) != CURLUE_OK) {
    return std::nullopt;
  }
  std::optional<std::string> host =
      GetUrlPart(url.get(), CURLUPART_HOST, host_flags);
  if (!host.has_value()) {
    return std::nullopt;
  }
  internal::UrlParts parts;
  parts.scheme = GetUrlPart(url.get(), CURLUPART_SCHEME, CURLU_NO_GUESS_SCHEME)
                     .value_or(std::string());
  parts.host = internal::NormalizeHost(*host);
  parts.port = GetUrlPart(url.get(), CURLUPART_PORT, 0).value_or(std::string());
  return parts;
}

// Releases the request URL host that `UseAndroidTrust` attaches to an
// `SSL_CTX`.
void FreeUrlHost(void* /*parent*/, void* ptr, CRYPTO_EX_DATA* /*ad*/,
                 int /*index*/, long /*argl*/,  // NOLINT(runtime/int)
                 void* /*argp*/) {
  delete static_cast<std::string*>(ptr);
}

// The `SSL_CTX` extra-data index of the request URL host, or -1.
int UrlHostIndex() {
  static const int index =
      SSL_CTX_get_ex_new_index(0, nullptr, nullptr, nullptr, FreeUrlHost);
  return index;
}

// The certificate verification of every TLS handshake libcurl makes with an
// `SSL_CTX` that went through `UseAndroidTrust`, including one that resumes a
// session. BoringSSL calls it in place of its own chain building, so nothing
// but Android's verdict makes a chain trusted.
enum ssl_verify_result_t VerifyWithAndroid(SSL* ssl, uint8_t* out_alert) {
  std::vector<std::string_view> der_chain;
  const STACK_OF(CRYPTO_BUFFER)* certificates = SSL_get0_peer_certificates(ssl);
  if (certificates != nullptr) {
    for (size_t i = 0; i < sk_CRYPTO_BUFFER_num(certificates); ++i) {
      const CRYPTO_BUFFER* certificate =
          sk_CRYPTO_BUFFER_value(certificates, i);
      der_chain.emplace_back(
          reinterpret_cast<const char*>(CRYPTO_BUFFER_data(certificate)),
          CRYPTO_BUFFER_len(certificate));
    }
  }
  // Android's own TLS stack passes the key-exchange name of the cipher suite
  // as the auth type: "ECDHE_RSA" or "ECDHE_ECDSA" in TLS 1.2 and "GENERIC"
  // in TLS 1.3.
  const SSL_CIPHER* cipher = SSL_get_pending_cipher(ssl);
  if (cipher == nullptr) {
    cipher = SSL_get_current_cipher(ssl);
  }
  const char* key_exchange = SSL_CIPHER_get_kx_name(cipher);
  const char* server_name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
  const int index = UrlHostIndex();
  const auto* url_host =
      index < 0 ? nullptr
                : static_cast<const std::string*>(
                      SSL_CTX_get_ex_data(SSL_get_SSL_CTX(ssl), index));
  if (internal::IsTlsPeerTrusted(Platform(), der_chain, key_exchange,
                                 server_name != nullptr ? server_name : "",
                                 url_host != nullptr
                                     ? std::string_view(*url_host)
                                     : std::string_view())) {
    return ssl_verify_ok;
  }
  *out_alert = SSL_AD_CERTIFICATE_UNKNOWN;
  return ssl_verify_invalid;
}

// `CURLOPT_SSL_CTX_FUNCTION` callback. libcurl calls it for each new TLS
// connection, to the server or to an HTTPS proxy, once it has finished setting
// up `ssl_ctx`, so nothing libcurl does afterwards undoes this. An error
// return aborts the connection.
CURLcode UseAndroidTrust(CURL* easy, void* ssl_ctx, void* /*userdata*/) {
  auto* ctx = static_cast<SSL_CTX*>(ssl_ctx);
  const char* url = nullptr;
  if (curl_easy_getinfo(easy, CURLINFO_EFFECTIVE_URL, &url) != CURLE_OK ||
      url == nullptr) {
    return CURLE_SSL_CACERT_BADFILE;
  }
  std::optional<internal::UrlParts> target =
      ParseUrl(url, kRequestUrlFlags, kRequestHostFlags);
  const int index = UrlHostIndex();
  if (!target.has_value() || index < 0) {
    return CURLE_SSL_CACERT_BADFILE;
  }
  auto url_host = std::make_unique<std::string>(target->host);
  if (SSL_CTX_set_ex_data(ctx, index, url_host.get()) != 1) {
    return CURLE_SSL_CACERT_BADFILE;
  }
  url_host.release();  // Now owned by `ctx`; see FreeUrlHost.

  // SSL_VERIFY_PEER makes a rejected chain abort the handshake inside
  // BoringSSL. libcurl would also refuse it afterwards, and it still checks
  // the host name against the leaf certificate once the handshake is done.
  SSL_CTX_set_custom_verify(ctx, SSL_VERIFY_PEER, VerifyWithAndroid);
  SSL_CTX_set_reverify_on_resume(ctx, 1);
  return CURLE_OK;
}

}  // namespace

std::optional<CurlSetupError> ApplyAndroidConnectionSettings(
    CURL* easy, const std::string& url, const std::string& proxy_url) {
  std::optional<internal::UrlParts> target =
      ParseUrl(url, kRequestUrlFlags, kRequestHostFlags);
  if (!target.has_value()) {
    return CurlSetupError{kHttpErrorInvalidRequest,
                          "The request URL could not be parsed."};
  }
  internal::AndroidPlatform& platform = Platform();
  if (auto cleartext_error =
          internal::CheckCleartextPolicy(platform, *target)) {
    return cleartext_error;
  }

  CURLcode first_error = CURLE_OK;
  if (proxy_url.empty()) {
    std::optional<std::string> system_proxy =
        internal::SystemProxyForCurl(platform, *target);
    if (!system_proxy.has_value()) {
      return CurlSetupError{kHttpErrorCertificate,
                            kAndroidPlatformUnavailableError};
    }
    ApplyOpt(easy, CURLOPT_PROXY, system_proxy->c_str(), &first_error);
  } else {
    std::optional<internal::UrlParts> proxy =
        ParseUrl(proxy_url, kProxyUrlFlags, kProxyHostFlags);
    if (!proxy.has_value()) {
      return CurlSetupError{kHttpErrorInvalidRequest,
                            "The proxy URL could not be parsed."};
    }
    if (auto proxy_error = internal::CheckRequestedProxy(*proxy)) {
      return proxy_error;
    }
  }

#ifdef FIREBASE_HTTP_BUNDLED_BORINGSSL
  ApplyOpt(easy, CURLOPT_SSL_EC_CURVES, kKeyExchangeGroups, &first_error);
#endif  // FIREBASE_HTTP_BUNDLED_BORINGSSL
  // libcurl loads no CA certificates of its own, from wherever it was built to
  // look for them: `VerifyWithAndroid` alone decides whether a chain is
  // trusted.
  for (CURLoption option : {CURLOPT_CAINFO, CURLOPT_CAPATH,
                            CURLOPT_PROXY_CAINFO, CURLOPT_PROXY_CAPATH}) {
    ApplyOpt(easy, option, static_cast<const char*>(nullptr), &first_error);
  }
  ApplyOpt(easy, CURLOPT_SSL_CTX_FUNCTION, UseAndroidTrust, &first_error);
  if (first_error != CURLE_OK) {
    return CurlSetupError{kHttpErrorOther, curl_easy_strerror(first_error)};
  }
  return std::nullopt;
}

}  // namespace http
}  // namespace firebase
