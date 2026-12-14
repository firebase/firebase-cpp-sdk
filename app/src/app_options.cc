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

#if defined(__linux__) && !defined(__ANDROID__)
#ifndef _LARGEFILE64_SOURCE
#define _LARGEFILE64_SOURCE 1
#endif
#endif

#include <algorithm>
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "app/src/app_options_internal.h"

#if FIREBASE_PLATFORM_WINDOWS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#endif

#include "app/google_services_generated.h"
#include "app/google_services_resource.h"
#include "app/src/assert.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/internal/common.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/log.h"
#include "flatbuffers/idl.h"
#include "flatbuffers/util.h"

namespace firebase {

namespace internal {

namespace {

constexpr size_t kReadChunkBytes = 16 * 1024;
constexpr std::string_view kUtf8Bom("\xEF\xBB\xBF", 3);
constexpr std::string_view kBinaryPlistMagic("bplist", 6);
constexpr size_t kXmlPlistPrologScanBytes = 512;

bool IsAsciiWhitespace(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool ContainsXmlPlistMarker(std::string_view prolog) {
  constexpr std::string_view kDoctypePlist("<!DOCTYPE plist");
  size_t pos = 0;
  while ((pos = prolog.find(kDoctypePlist, pos)) != std::string_view::npos) {
    const size_t end = pos + kDoctypePlist.size();
    if (end == prolog.size() || IsAsciiWhitespace(prolog[end]) ||
        prolog[end] == '>') {
      return true;
    }
    pos = end;
  }

  constexpr std::string_view kPlistTag("<plist");
  pos = 0;
  while ((pos = prolog.find(kPlistTag, pos)) != std::string_view::npos) {
    const size_t end = pos + kPlistTag.size();
    if (end < prolog.size() && (IsAsciiWhitespace(prolog[end]) ||
                                prolog[end] == '>' || prolog[end] == '/')) {
      return true;
    }
    pos = end;
  }
  return false;
}

void LogConfigFileReadError(std::string_view path,
                            const ConfigFileReadResult& read_result) {
  const std::string path_str(path);
  switch (read_result.status) {
    case ConfigFileReadStatus::kInvalidPath:
      LogError("Invalid Firebase config file path '%s': %s.", path_str.c_str(),
               read_result.detail.c_str());
      break;
    case ConfigFileReadStatus::kNotFound:
      LogError("Firebase config file '%s' not found (%s).", path_str.c_str(),
               read_result.detail.c_str());
      break;
    case ConfigFileReadStatus::kPermissionDenied:
      LogError("Permission denied opening Firebase config file '%s' (%s).",
               path_str.c_str(), read_result.detail.c_str());
      break;
    case ConfigFileReadStatus::kNotRegularFile:
      LogError("Firebase config path '%s' is not a regular file (%s).",
               path_str.c_str(), read_result.detail.c_str());
      break;
    case ConfigFileReadStatus::kTooLarge:
      LogError("Firebase config file '%s' exceeds maximum allowed size (%s).",
               path_str.c_str(), read_result.detail.c_str());
      break;
    case ConfigFileReadStatus::kIoError:
    case ConfigFileReadStatus::kOk:
    default:
      LogError("Failed to read Firebase config file '%s' (%s).",
               path_str.c_str(), read_result.detail.c_str());
      break;
  }
}

#if FIREBASE_PLATFORM_WINDOWS

class ScopedWinHandle {
 public:
  explicit ScopedWinHandle(HANDLE handle) : handle_(handle) {}
  ~ScopedWinHandle() {
    if (is_valid()) {
      ::CloseHandle(handle_);
    }
  }
  ScopedWinHandle(const ScopedWinHandle&) = delete;
  ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;

  bool is_valid() const {
    return handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr;
  }
  HANDLE get() const { return handle_; }

 private:
  HANDLE handle_;
};

#else

class ScopedFd {
 public:
  explicit ScopedFd(int fd) : fd_(fd) {}
  ~ScopedFd() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }
  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;

  int get() const { return fd_; }

 private:
  int fd_;
};

#endif

}  // namespace

std::string_view StripUtf8Bom(std::string_view bytes) {
  if (bytes.size() >= kUtf8Bom.size() &&
      bytes.substr(0, kUtf8Bom.size()) == kUtf8Bom) {
    bytes.remove_prefix(kUtf8Bom.size());
  }
  return bytes;
}

ConfigFileFormat DetectConfigFileFormat(std::string_view bytes) {
  if (bytes.size() >= kBinaryPlistMagic.size() &&
      bytes.substr(0, kBinaryPlistMagic.size()) == kBinaryPlistMagic) {
    return ConfigFileFormat::kPlist;
  }

  std::string_view trimmed = StripUtf8Bom(bytes);
  while (!trimmed.empty() && IsAsciiWhitespace(trimmed.front())) {
    trimmed.remove_prefix(1);
  }
  if (trimmed.empty()) {
    return ConfigFileFormat::kUnknown;
  }
  if (trimmed.front() == '{') {
    return ConfigFileFormat::kJson;
  }
  if (trimmed.front() == '<') {
    const std::string_view prolog =
        trimmed.substr(0, (std::min)(trimmed.size(), kXmlPlistPrologScanBytes));
    if (ContainsXmlPlistMarker(prolog)) {
      return ConfigFileFormat::kPlist;
    }
  }
  return ConfigFileFormat::kUnknown;
}

ConfigFileReadResult ReadConfigFileBounded(std::string_view path,
                                           size_t max_bytes) {
  ConfigFileReadResult result;

#if FIREBASE_PLATFORM_WINDOWS
  if (path.empty() || path.find('\0') != std::string_view::npos ||
      path.size() > static_cast<size_t>(INT_MAX)) {
    result.status = ConfigFileReadStatus::kInvalidPath;
    result.detail = "empty, too long, or contains embedded NUL";
    return result;
  }

  const int input_len = static_cast<int>(path.size());
  const int wide_len = ::MultiByteToWideChar(
      CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), input_len, nullptr, 0);
  if (wide_len <= 0) {
    result.status = ConfigFileReadStatus::kInvalidPath;
    result.detail = "invalid UTF-8 path (Win32 error " +
                    std::to_string(::GetLastError()) + ")";
    return result;
  }
  std::wstring wide_path(static_cast<size_t>(wide_len), L'\0');
  const int converted =
      ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(),
                            input_len, &wide_path[0], wide_len);
  if (converted != wide_len) {
    result.status = ConfigFileReadStatus::kInvalidPath;
    result.detail = "UTF-8 path conversion failed (Win32 error " +
                    std::to_string(::GetLastError()) + ")";
    return result;
  }

  ScopedWinHandle handle(::CreateFileW(
      wide_path.c_str(), GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS,
      nullptr));
  if (!handle.is_valid()) {
    const DWORD err = ::GetLastError();
    result.detail = "Win32 error " + std::to_string(err);
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
      result.status = ConfigFileReadStatus::kNotFound;
    } else if (err == ERROR_ACCESS_DENIED) {
      const DWORD attrs = ::GetFileAttributesW(wide_path.c_str());
      if (attrs != INVALID_FILE_ATTRIBUTES &&
          (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        result.status = ConfigFileReadStatus::kNotRegularFile;
      } else {
        result.status = ConfigFileReadStatus::kPermissionDenied;
      }
    } else {
      result.status = ConfigFileReadStatus::kIoError;
    }
    return result;
  }

  if (::GetFileType(handle.get()) != FILE_TYPE_DISK) {
    result.status = ConfigFileReadStatus::kNotRegularFile;
    result.detail = "not a disk file";
    return result;
  }

  BY_HANDLE_FILE_INFORMATION info;
  if (!::GetFileInformationByHandle(handle.get(), &info)) {
    result.status = ConfigFileReadStatus::kIoError;
    result.detail = "GetFileInformationByHandle Win32 error " +
                    std::to_string(::GetLastError());
    return result;
  }
  if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    result.status = ConfigFileReadStatus::kNotRegularFile;
    result.detail = "path is a directory";
    return result;
  }

  LARGE_INTEGER file_size;
  if (!::GetFileSizeEx(handle.get(), &file_size)) {
    result.status = ConfigFileReadStatus::kIoError;
    result.detail =
        "GetFileSizeEx Win32 error " + std::to_string(::GetLastError());
    return result;
  }
  if (file_size.QuadPart < 0) {
    result.status = ConfigFileReadStatus::kIoError;
    result.detail = "negative file size";
    return result;
  }
  if (static_cast<uint64_t>(file_size.QuadPart) >
      static_cast<uint64_t>(max_bytes)) {
    result.status = ConfigFileReadStatus::kTooLarge;
    result.detail =
        "exceeds maximum size of " + std::to_string(max_bytes) + " bytes";
    return result;
  }

  result.bytes.reserve(static_cast<size_t>(file_size.QuadPart));
  char chunk[kReadChunkBytes];
  while (result.bytes.size() < max_bytes) {
    const size_t remaining = max_bytes - result.bytes.size();
    const DWORD to_read =
        static_cast<DWORD>((std::min)(sizeof(chunk), remaining));
    DWORD bytes_read = 0;
    if (!::ReadFile(handle.get(), chunk, to_read, &bytes_read, nullptr)) {
      const DWORD err = ::GetLastError();
      result.bytes.clear();
      result.status = ConfigFileReadStatus::kIoError;
      result.detail = "ReadFile Win32 error " + std::to_string(err);
      return result;
    }
    if (bytes_read == 0) {
      result.status = ConfigFileReadStatus::kOk;
      return result;
    }
    result.bytes.append(chunk, static_cast<size_t>(bytes_read));
  }

  char extra = 0;
  DWORD probe_read = 0;
  if (!::ReadFile(handle.get(), &extra, 1, &probe_read, nullptr)) {
    const DWORD err = ::GetLastError();
    result.bytes.clear();
    result.status = ConfigFileReadStatus::kIoError;
    result.detail = "ReadFile Win32 error " + std::to_string(err);
    return result;
  }
  if (probe_read > 0) {
    result.bytes.clear();
    result.status = ConfigFileReadStatus::kTooLarge;
    result.detail =
        "exceeds maximum size of " + std::to_string(max_bytes) + " bytes";
    return result;
  }

  result.status = ConfigFileReadStatus::kOk;
  return result;
#else
  if (path.empty() || path.find('\0') != std::string_view::npos) {
    result.status = ConfigFileReadStatus::kInvalidPath;
    result.detail = "empty or contains embedded NUL";
    return result;
  }

  const std::string path_str(path);
  int fd = -1;
  do {
    fd = ::open(path_str.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    const int err = errno;
    result.detail = "errno " + std::to_string(err);
    switch (err) {
      case ENOENT:
      case ENOTDIR:
        result.status = ConfigFileReadStatus::kNotFound;
        break;
      case EACCES:
      case EPERM:
        result.status = ConfigFileReadStatus::kPermissionDenied;
        break;
      case EISDIR:
        result.status = ConfigFileReadStatus::kNotRegularFile;
        break;
      case EOVERFLOW:
        result.status = ConfigFileReadStatus::kTooLarge;
        break;
      default:
        result.status = ConfigFileReadStatus::kIoError;
        break;
    }
    return result;
  }

  ScopedFd scoped_fd(fd);
#if defined(__linux__) && !defined(__ANDROID__) && defined(__GLIBC__)
  struct stat64 st;
  const int fstat_rc = ::fstat64(scoped_fd.get(), &st);
#else
  struct stat st;
  const int fstat_rc = ::fstat(scoped_fd.get(), &st);
#endif
  if (fstat_rc != 0) {
    const int err = errno;
    result.status = ConfigFileReadStatus::kIoError;
    result.detail = "fstat errno " + std::to_string(err);
    return result;
  }
  if (!S_ISREG(st.st_mode)) {
    result.status = ConfigFileReadStatus::kNotRegularFile;
    result.detail = "non-regular file mode";
    return result;
  }
  if (st.st_size < 0) {
    result.status = ConfigFileReadStatus::kIoError;
    result.detail = "negative file size";
    return result;
  }
  if (static_cast<uint64_t>(st.st_size) > static_cast<uint64_t>(max_bytes)) {
    result.status = ConfigFileReadStatus::kTooLarge;
    result.detail =
        "exceeds maximum size of " + std::to_string(max_bytes) + " bytes";
    return result;
  }

  result.bytes.reserve(static_cast<size_t>(st.st_size));
  char chunk[kReadChunkBytes];
  while (result.bytes.size() < max_bytes) {
    const size_t remaining = max_bytes - result.bytes.size();
    const size_t to_read = (std::min)(sizeof(chunk), remaining);
    ssize_t bytes_read = -1;
    do {
      bytes_read = ::read(scoped_fd.get(), chunk, to_read);
    } while (bytes_read < 0 && errno == EINTR);
    if (bytes_read == 0) {
      result.status = ConfigFileReadStatus::kOk;
      return result;
    }
    if (bytes_read < 0) {
      const int err = errno;
      result.bytes.clear();
      result.status = ConfigFileReadStatus::kIoError;
      result.detail = "read errno " + std::to_string(err);
      return result;
    }
    result.bytes.append(chunk, static_cast<size_t>(bytes_read));
  }

  char extra = 0;
  ssize_t probe = -1;
  do {
    probe = ::read(scoped_fd.get(), &extra, 1);
  } while (probe < 0 && errno == EINTR);
  if (probe > 0) {
    result.bytes.clear();
    result.status = ConfigFileReadStatus::kTooLarge;
    result.detail =
        "exceeds maximum size of " + std::to_string(max_bytes) + " bytes";
    return result;
  }
  if (probe < 0) {
    const int err = errno;
    result.bytes.clear();
    result.status = ConfigFileReadStatus::kIoError;
    result.detail = "read errno " + std::to_string(err);
    return result;
  }

  result.status = ConfigFileReadStatus::kOk;
  return result;
#endif
}

std::optional<AppOptions> LoadAppOptionsFromJsonBytes(std::string_view path,
                                                      std::string_view bytes) {
  const std::string_view json_view = StripUtf8Bom(bytes);
  if (json_view.find('\0') != std::string_view::npos) {
    const std::string path_str(path);
    LogError("Firebase JSON config file '%s' contains an embedded NUL byte.",
             path_str.c_str());
    return std::nullopt;
  }
  const std::string json_str(json_view);
  AppOptions parsed;
  if (AppOptions::LoadFromJsonConfig(json_str.c_str(), &parsed) == nullptr) {
    const std::string path_str(path);
    LogError("Failed to load Firebase JSON config from '%s'.",
             path_str.c_str());
    return std::nullopt;
  }
  return parsed;
}

bool LoadAppOptionsFromJsonConfigFileImpl(const char* path,
                                          AppOptions* options) {
  if (path == nullptr || options == nullptr) {
    return false;
  }
  const std::string_view path_view(path);
  const ConfigFileReadResult read_result = ReadConfigFileBounded(path_view);
  if (read_result.status == ConfigFileReadStatus::kNotFound) {
    return false;
  }
  if (read_result.status != ConfigFileReadStatus::kOk) {
    LogConfigFileReadError(path_view, read_result);
    return false;
  }
  std::optional<AppOptions> parsed =
      LoadAppOptionsFromJsonBytes(path_view, read_result.bytes);
  if (!parsed.has_value()) {
    return false;
  }
  *options = std::move(*parsed);
  return true;
}

}  // namespace internal

// static
AppOptions* AppOptions::LoadFromConfigFile(const char* config_file_path,
                                           AppOptions* options) {
  if (config_file_path == nullptr || config_file_path[0] == '\0') {
    LogError("Firebase config file path must not be null or empty.");
    return nullptr;
  }

  const std::string_view path_view(config_file_path);
  const internal::ConfigFileReadResult read_result =
      internal::ReadConfigFileBounded(path_view);
  if (read_result.status != internal::ConfigFileReadStatus::kOk) {
    internal::LogConfigFileReadError(path_view, read_result);
    return nullptr;
  }

  std::optional<AppOptions> parsed;
  switch (internal::DetectConfigFileFormat(read_result.bytes)) {
    case internal::ConfigFileFormat::kJson:
      parsed =
          internal::LoadAppOptionsFromJsonBytes(path_view, read_result.bytes);
      break;
    case internal::ConfigFileFormat::kPlist:
#if FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS || FIREBASE_PLATFORM_OSX
      parsed =
          internal::LoadAppOptionsFromPlistBytes(path_view, read_result.bytes);
#else
      LogError(
          "Apple property list (.plist) configuration file '%s' is only "
          "supported on Apple platforms (iOS, tvOS, macOS). Download "
          "google-services.json from the Firebase Console instead.",
          config_file_path);
      return nullptr;
#endif
      break;
    case internal::ConfigFileFormat::kUnknown:
    default:
      LogError(
          "Unrecognized Firebase configuration file format in '%s'. Expected "
          "a Firebase JSON config (google-services.json) or, on Apple "
          "platforms, a GoogleService-Info.plist file.",
          config_file_path);
      return nullptr;
  }

  if (!parsed.has_value()) {
    return nullptr;
  }

  if (options != nullptr) {
    *options = std::move(*parsed);
    return options;
  }
  return new AppOptions(std::move(*parsed));
}

// static
AppOptions* AppOptions::LoadFromJsonConfig(const char* config,  // NOLINT
                                           AppOptions* options) {
  if (config == nullptr) {
    LogError(
        "Failed to parse Firebase config: config string is null. Check the "
        "config string passed to AppOptions::LoadFromJsonConfig()");
    return nullptr;
  }

  // Initialize flatbuffer parser.
  flatbuffers::IDLOptions fbs_options;
  // Skip irrelevant and unsupported fields.
  fbs_options.skip_unexpected_fields_in_json = true;
  flatbuffers::Parser parser(fbs_options);

  // Parse schema, which should always be valid in a released SDK.
  const char* schema =
      reinterpret_cast<const char*>(fbs::google_services_resource_data);
  // Evaluate beforehand due to b/63396663.
  bool parse_schema_ok = parser.Parse(schema);
  FIREBASE_ASSERT_MESSAGE_RETURN(nullptr, parse_schema_ok,
                                 "Failed to load Firebase resource schema: %s.",
                                 parser.error_.c_str());

  // Parse resource file strictly as JSON (blocking FlatBuffers IDL directives).
  if (!parser.ParseJson(config)) {
    LogError(
        "Failed to parse Firebase config: %s. Check the config string "
        "passed to AppOptions::LoadFromJsonConfig()",
        parser.error_.c_str());
    return nullptr;
  }
  uint8_t* buffer_pointer = parser.builder_.GetBufferPointer();
  flatbuffers::Verifier verifier(buffer_pointer, parser.builder_.GetSize());
  if (!firebase::fbs::VerifyGoogleServicesBuffer(verifier)) {
    LogError(
        "Failed to parse Firebase config: integrity check failed. Check "
        "the config string passed to AppOptions::LoadFromJsonConfig()");
    return nullptr;
  }

  AppOptions temp = options ? *options : AppOptions();

  // Read project information.
  const firebase::fbs::GoogleServices* google_services =
      firebase::fbs::GetGoogleServices(buffer_pointer);
  const firebase::fbs::ProjectInfo* project_info =
      google_services ? google_services->project_info() : nullptr;
  const flatbuffers::Vector<flatbuffers::Offset<firebase::fbs::Client>>*
      clients = google_services ? google_services->client() : nullptr;
  bool parse_failed = false;
  if (project_info) {
    if (project_info->firebase_url()) {
      temp.set_database_url(project_info->firebase_url()->c_str());
    }
    if (project_info->project_number()) {
      temp.set_messaging_sender_id(project_info->project_number()->c_str());
    }
    if (project_info->storage_bucket()) {
      temp.set_storage_bucket(project_info->storage_bucket()->c_str());
    }
    if (project_info->project_id()) {
      temp.set_project_id(project_info->project_id()->c_str());
    }

    // Read client information.
    const firebase::fbs::Client* selected_client = nullptr;
    if (clients) {
      for (const firebase::fbs::Client* client : *clients) {
        if (client && client->client_info() &&
            client->client_info()->android_client_info() &&
            client->client_info()->android_client_info()->package_name()) {
          selected_client = client;
          break;
        }
      }
    }
    if (selected_client) {
      temp.set_package_name(selected_client->client_info()
                                ->android_client_info()
                                ->package_name()
                                ->c_str());
      if (selected_client->api_key()) {
        for (const firebase::fbs::ApiKey* api_key :
             *selected_client->api_key()) {
          if (api_key && api_key->current_key()) {
            temp.set_api_key(api_key->current_key()->c_str());
            break;
          }
        }
      }
      const flatbuffers::String* mobilesdk_app_id =
          selected_client->client_info()->mobilesdk_app_id();
      if (mobilesdk_app_id && mobilesdk_app_id->size() > 0 &&
          mobilesdk_app_id->c_str()[0] != '\0') {
        temp.set_app_id(mobilesdk_app_id->c_str());
      } else {
        LogError("'mobilesdk_app_id' not found or empty in Firebase config.");
        parse_failed = true;
      }
      if (selected_client->services()) {
        const firebase::fbs::Services* services = selected_client->services();
        if (services->analytics_service() &&
            services->analytics_service()->analytics_property() &&
            services->analytics_service()
                ->analytics_property()
                ->tracking_id()) {
          temp.set_ga_tracking_id(services->analytics_service()
                                      ->analytics_property()
                                      ->tracking_id()
                                      ->c_str());
        }
      }
    } else {
      LogError(
          "'client' data (oauth client ID, API key etc.) not found in "
          "Firebase config.");
      parse_failed = true;
    }
  } else {
    LogError("'project_info' not found in Firebase config.");
    parse_failed = true;
  }

  if (parse_failed) {
    return nullptr;
  }

  if (clients && clients->size() > 1) {
    LogWarning(
        "Multiple 'client' entries found in Firebase config; selecting first "
        "Android client with package_name '%s'.",
        temp.package_name());
  }

  // Warn on empty optional options.
  struct ValidateOption {
    const char* option_value;
    const char* option_name;
  } options_to_validate[] = {
      {temp.database_url(), "Database URL"},
      {temp.storage_bucket(), "Storage bucket"},
      {temp.project_id(), "Project ID"},
      {temp.api_key(), "API key"},
      // We explicitly ignore the value of GA tracking ID and Messaging Sender
      // ID as we don't support analytics on desktop at the moment.
  };
  for (size_t i = 0; i < FIREBASE_ARRAYSIZE(options_to_validate); ++i) {
    const auto& validate_option = options_to_validate[i];
    if (std::strlen(validate_option.option_value) == 0) {
      LogWarning("%s not set in the Firebase config.",
                 validate_option.option_name);
    }
  }

  if (options != nullptr) {
    *options = std::move(temp);
    return options;
  }
  return new AppOptions(std::move(temp));
}

// Attempt to populate required options with default values if not specified.
bool AppOptions::PopulateRequiredWithDefaults(
#if FIREBASE_PLATFORM_ANDROID
    JNIEnv* jni_env, jobject activity
#endif  // FIREBASE_PLATFORM_ANDROID
) {
  // Populate App ID, API key, and Project ID from the default options if
  // they're not specified.
  if (app_id_.empty() || api_key_.empty() || project_id_.empty()) {
    AppOptions default_options;
    if (AppOptions::LoadDefault(&default_options
#if FIREBASE_PLATFORM_ANDROID
                                ,
                                jni_env, activity
#endif  // FIREBASE_PLATFORM_ANDROID
                                )) {
      if (app_id_.empty()) app_id_ = default_options.app_id_;
      if (api_key_.empty()) api_key_ = default_options.api_key_;
      if (project_id_.empty()) project_id_ = default_options.project_id_;
    } else {
      LogError(
          "Failed to load default options when attempting to populate "
          "missing fields");
    }
  }
  if (app_id_.empty() || api_key_.empty() || project_id_.empty()) {
    LogError(
        "App ID, API key, and Project ID must be specified in App options.");
    return false;
  }
  return true;
}

}  // namespace firebase
