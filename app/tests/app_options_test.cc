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

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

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
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "app/src/app_common.h"
#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/log.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

#if FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
// Declared in the Obj-C header app/src/fake/FIRApp.h.
extern "C" {
void FIRAppResetApps();
}
#endif

namespace firebase {
namespace {

struct ExpectedAppOptions {
  const char* app_id = "";
  const char* api_key = "";
  const char* messaging_sender_id = "";
  const char* database_url = "";
  const char* ga_tracking_id = "";
  const char* storage_bucket = "";
  const char* project_id = "";
  const char* client_id = "";
  const char* package_name = "";
};

void ExpectAppOptionsEq(const AppOptions& actual,
                        const ExpectedAppOptions& expected) {
  EXPECT_STREQ(actual.app_id(), expected.app_id);
  EXPECT_STREQ(actual.api_key(), expected.api_key);
  EXPECT_STREQ(actual.messaging_sender_id(), expected.messaging_sender_id);
  EXPECT_STREQ(actual.database_url(), expected.database_url);
  EXPECT_STREQ(actual.ga_tracking_id(), expected.ga_tracking_id);
  EXPECT_STREQ(actual.storage_bucket(), expected.storage_bucket);
  EXPECT_STREQ(actual.project_id(), expected.project_id);
  EXPECT_STREQ(actual.client_id(), expected.client_id);
  EXPECT_STREQ(actual.package_name(), expected.package_name);
}

const ExpectedAppOptions kSentinelExpected = {
    "1:000000000000:android:sentinelappid0001",
    "AIzaSySentinelApiKey000000000000000000",
    "100000000001",
    "https://sentinel-db.firebaseio.com",
    "UA-10000001-1",
    "sentinel-bucket.appspot.com",
    "sentinel-project-id",
    "100000000001-sentinel.apps.googleusercontent.com",
    "com.example.sentinel",
};

AppOptions MakeSentinelAppOptions() {
  AppOptions opts;
  opts.set_app_id(kSentinelExpected.app_id);
  opts.set_api_key(kSentinelExpected.api_key);
  opts.set_messaging_sender_id(kSentinelExpected.messaging_sender_id);
  opts.set_database_url(kSentinelExpected.database_url);
  opts.set_ga_tracking_id(kSentinelExpected.ga_tracking_id);
  opts.set_storage_bucket(kSentinelExpected.storage_bucket);
  opts.set_project_id(kSentinelExpected.project_id);
  opts.set_client_id(kSentinelExpected.client_id);
  opts.set_package_name(kSentinelExpected.package_name);
  return opts;
}

constexpr char kValidJsonConfig[] = R"({
  "project_info": {
    "project_number": "123456789012",
    "firebase_url": "https://json-test-db.firebaseio.com",
    "project_id": "json-test-project",
    "storage_bucket": "json-test-bucket.appspot.com"
  },
  "client": [
    {
      "client_info": {
        "mobilesdk_app_id": "1:123456789012:android:abcdef1234567890",
        "android_client_info": {
          "package_name": "com.example.jsontest"
        }
      },
      "api_key": [
        {
          "current_key": "AIzaSyJsonTestApiKeyUnique0123456789"
        }
      ],
      "services": {
        "analytics_service": {
          "status": 2,
          "analytics_property": {
            "tracking_id": "UA-98765432-1"
          }
        }
      }
    }
  ],
  "configuration_version": "1"
})";

const ExpectedAppOptions kExpectedJsonOptions = {
    "1:123456789012:android:abcdef1234567890",
    "AIzaSyJsonTestApiKeyUnique0123456789",
    "123456789012",
    "https://json-test-db.firebaseio.com",
    "UA-98765432-1",
    "json-test-bucket.appspot.com",
    "json-test-project",
    "",
    "com.example.jsontest",
};

constexpr char kValidXmlPlist[] =
    R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>GOOGLE_APP_ID</key>
  <string>1:999888777666:ios:abcdef0123456789</string>
  <key>API_KEY</key>
  <string>AIzaSyPlistApiKeyUniqueValue0123456</string>
  <key>GCM_SENDER_ID</key>
  <string>999888777666</string>
  <key>DATABASE_URL</key>
  <string>https://plist-project-db.firebaseio.com</string>
  <key>STORAGE_BUCKET</key>
  <string>plist-project-bucket.appspot.com</string>
  <key>PROJECT_ID</key>
  <string>plist-project-id-unique</string>
  <key>CLIENT_ID</key>
  <string>999888777666-clientid.apps.googleusercontent.com</string>
  <key>BUNDLE_ID</key>
  <string>com.example.plist.bundle</string>
</dict>
</plist>
)";

// Pre-encoded Apple bplist00 binary property list containing the exact same
// eight Firebase keys and values as kValidXmlPlist.
constexpr unsigned char kValidBinaryPlist[] = {
    0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd8, 0x01, 0x02, 0x03,
    0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    0x10, 0x57, 0x41, 0x50, 0x49, 0x5f, 0x4b, 0x45, 0x59, 0x59, 0x42, 0x55,
    0x4e, 0x44, 0x4c, 0x45, 0x5f, 0x49, 0x44, 0x59, 0x43, 0x4c, 0x49, 0x45,
    0x4e, 0x54, 0x5f, 0x49, 0x44, 0x5c, 0x44, 0x41, 0x54, 0x41, 0x42, 0x41,
    0x53, 0x45, 0x5f, 0x55, 0x52, 0x4c, 0x5d, 0x47, 0x43, 0x4d, 0x5f, 0x53,
    0x45, 0x4e, 0x44, 0x45, 0x52, 0x5f, 0x49, 0x44, 0x5d, 0x47, 0x4f, 0x4f,
    0x47, 0x4c, 0x45, 0x5f, 0x41, 0x50, 0x50, 0x5f, 0x49, 0x44, 0x5a, 0x50,
    0x52, 0x4f, 0x4a, 0x45, 0x43, 0x54, 0x5f, 0x49, 0x44, 0x5e, 0x53, 0x54,
    0x4f, 0x52, 0x41, 0x47, 0x45, 0x5f, 0x42, 0x55, 0x43, 0x4b, 0x45, 0x54,
    0x5f, 0x10, 0x23, 0x41, 0x49, 0x7a, 0x61, 0x53, 0x79, 0x50, 0x6c, 0x69,
    0x73, 0x74, 0x41, 0x70, 0x69, 0x4b, 0x65, 0x79, 0x55, 0x6e, 0x69, 0x71,
    0x75, 0x65, 0x56, 0x61, 0x6c, 0x75, 0x65, 0x30, 0x31, 0x32, 0x33, 0x34,
    0x35, 0x36, 0x5f, 0x10, 0x18, 0x63, 0x6f, 0x6d, 0x2e, 0x65, 0x78, 0x61,
    0x6d, 0x70, 0x6c, 0x65, 0x2e, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x2e, 0x62,
    0x75, 0x6e, 0x64, 0x6c, 0x65, 0x5f, 0x10, 0x30, 0x39, 0x39, 0x39, 0x38,
    0x38, 0x38, 0x37, 0x37, 0x37, 0x36, 0x36, 0x36, 0x2d, 0x63, 0x6c, 0x69,
    0x65, 0x6e, 0x74, 0x69, 0x64, 0x2e, 0x61, 0x70, 0x70, 0x73, 0x2e, 0x67,
    0x6f, 0x6f, 0x67, 0x6c, 0x65, 0x75, 0x73, 0x65, 0x72, 0x63, 0x6f, 0x6e,
    0x74, 0x65, 0x6e, 0x74, 0x2e, 0x63, 0x6f, 0x6d, 0x5f, 0x10, 0x27, 0x68,
    0x74, 0x74, 0x70, 0x73, 0x3a, 0x2f, 0x2f, 0x70, 0x6c, 0x69, 0x73, 0x74,
    0x2d, 0x70, 0x72, 0x6f, 0x6a, 0x65, 0x63, 0x74, 0x2d, 0x64, 0x62, 0x2e,
    0x66, 0x69, 0x72, 0x65, 0x62, 0x61, 0x73, 0x65, 0x69, 0x6f, 0x2e, 0x63,
    0x6f, 0x6d, 0x5c, 0x39, 0x39, 0x39, 0x38, 0x38, 0x38, 0x37, 0x37, 0x37,
    0x36, 0x36, 0x36, 0x5f, 0x10, 0x23, 0x31, 0x3a, 0x39, 0x39, 0x39, 0x38,
    0x38, 0x38, 0x37, 0x37, 0x37, 0x36, 0x36, 0x36, 0x3a, 0x69, 0x6f, 0x73,
    0x3a, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x30, 0x31, 0x32, 0x33, 0x34,
    0x35, 0x36, 0x37, 0x38, 0x39, 0x5f, 0x10, 0x17, 0x70, 0x6c, 0x69, 0x73,
    0x74, 0x2d, 0x70, 0x72, 0x6f, 0x6a, 0x65, 0x63, 0x74, 0x2d, 0x69, 0x64,
    0x2d, 0x75, 0x6e, 0x69, 0x71, 0x75, 0x65, 0x5f, 0x10, 0x20, 0x70, 0x6c,
    0x69, 0x73, 0x74, 0x2d, 0x70, 0x72, 0x6f, 0x6a, 0x65, 0x63, 0x74, 0x2d,
    0x62, 0x75, 0x63, 0x6b, 0x65, 0x74, 0x2e, 0x61, 0x70, 0x70, 0x73, 0x70,
    0x6f, 0x74, 0x2e, 0x63, 0x6f, 0x6d, 0x00, 0x08, 0x00, 0x19, 0x00, 0x21,
    0x00, 0x2b, 0x00, 0x35, 0x00, 0x42, 0x00, 0x50, 0x00, 0x5e, 0x00, 0x69,
    0x00, 0x78, 0x00, 0x9e, 0x00, 0xb9, 0x00, 0xec, 0x01, 0x16, 0x01, 0x23,
    0x01, 0x49, 0x01, 0x63, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x01,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x86,
};

#if FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS || FIREBASE_PLATFORM_OSX
const ExpectedAppOptions kExpectedPlistOptions = {
    "1:999888777666:ios:abcdef0123456789",
    "AIzaSyPlistApiKeyUniqueValue0123456",
    "999888777666",
    "https://plist-project-db.firebaseio.com",
    "",
    "plist-project-bucket.appspot.com",
    "plist-project-id-unique",
    "999888777666-clientid.apps.googleusercontent.com",
    "com.example.plist.bundle",
};
#endif

std::string_view BinaryPlistView() {
  return std::string_view(reinterpret_cast<const char*>(kValidBinaryPlist),
                          sizeof(kValidBinaryPlist));
}

struct LogEntry {
  LogLevel level;
  std::string message;
};

class ScopedLogCapture {
 public:
  ScopedLogCapture() {
    prev_level_ = GetLogLevel();
    prev_callback_ = LogGetCallback(&prev_callback_data_);
    SetLogLevel(kLogLevelVerbose);
    LogSetCallback(&ScopedLogCapture::OnLog, this);
  }

  ~ScopedLogCapture() {
    LogSetCallback(prev_callback_, prev_callback_data_);
    SetLogLevel(prev_level_);
  }

  ScopedLogCapture(const ScopedLogCapture&) = delete;
  ScopedLogCapture& operator=(const ScopedLogCapture&) = delete;

  bool HasMessage(LogLevel level, std::string_view substr) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : entries_) {
      if (entry.level == level &&
          entry.message.find(substr) != std::string::npos) {
        return true;
      }
    }
    return false;
  }

  bool HasAnyAtLevel(LogLevel level) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : entries_) {
      if (entry.level == level) {
        return true;
      }
    }
    return false;
  }

  void Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
  }

 private:
  static void OnLog(LogLevel level, const char* message, void* data) {
    auto* self = static_cast<ScopedLogCapture*>(data);
    std::lock_guard<std::mutex> lock(self->mutex_);
    self->entries_.push_back({level, message ? message : ""});
  }

  LogLevel prev_level_;
  LogCallback prev_callback_;
  void* prev_callback_data_;
  mutable std::mutex mutex_;
  std::vector<LogEntry> entries_;
};

class ScopedAppCleanup {
 public:
  ~ScopedAppCleanup() {
    app_common::DestroyAllApps();
#if FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
    FIRAppResetApps();
#endif
  }
};

#if FIREBASE_PLATFORM_WINDOWS

std::wstring Utf8ToWide(std::string_view input) {
  if (input.empty()) return L"";
  const int wide_len =
      ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data(),
                            static_cast<int>(input.size()), nullptr, 0);
  if (wide_len <= 0) return L"";
  std::wstring output(static_cast<size_t>(wide_len), L'\0');
  const int converted = ::MultiByteToWideChar(
      CP_UTF8, MB_ERR_INVALID_CHARS, input.data(),
      static_cast<int>(input.size()), &output[0], wide_len);
  if (converted != wide_len) return L"";
  return output;
}

std::string WideToUtf8(const std::wstring& input) {
  if (input.empty()) return "";
  const int utf8_len = ::WideCharToMultiByte(CP_UTF8, 0, input.data(),
                                             static_cast<int>(input.size()),
                                             nullptr, 0, nullptr, nullptr);
  if (utf8_len <= 0) return "";
  std::string output(static_cast<size_t>(utf8_len), '\0');
  const int converted = ::WideCharToMultiByte(
      CP_UTF8, 0, input.data(), static_cast<int>(input.size()), &output[0],
      utf8_len, nullptr, nullptr);
  if (converted != utf8_len) return "";
  return output;
}

void RemoveDirectoryRecursiveWide(const std::wstring& dir) {
  const std::wstring pattern = dir + L"\\*";
  WIN32_FIND_DATAW find_data;
  HANDLE find_handle = ::FindFirstFileW(pattern.c_str(), &find_data);
  if (find_handle != INVALID_HANDLE_VALUE) {
    do {
      if (std::wcscmp(find_data.cFileName, L".") == 0 ||
          std::wcscmp(find_data.cFileName, L"..") == 0) {
        continue;
      }
      const std::wstring child = dir + L"\\" + find_data.cFileName;
      const bool is_dir =
          (find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
      const bool is_reparse =
          (find_data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
      if (is_dir && !is_reparse) {
        RemoveDirectoryRecursiveWide(child);
      } else if (is_dir) {
        ::RemoveDirectoryW(child.c_str());
      } else {
        ::SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
        ::DeleteFileW(child.c_str());
      }
    } while (::FindNextFileW(find_handle, &find_data));
    ::FindClose(find_handle);
  }
  ::RemoveDirectoryW(dir.c_str());
}

#else

void RemoveDirectoryRecursivePosix(const std::string& dir) {
  DIR* handle = ::opendir(dir.c_str());
  if (handle != nullptr) {
    while (struct dirent* entry = ::readdir(handle)) {
      if (std::strcmp(entry->d_name, ".") == 0 ||
          std::strcmp(entry->d_name, "..") == 0) {
        continue;
      }
      const std::string child = dir + "/" + entry->d_name;
      struct stat st;
      if (::lstat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        ::chmod(child.c_str(), 0700);
        RemoveDirectoryRecursivePosix(child);
      } else {
        ::unlink(child.c_str());
      }
    }
    ::closedir(handle);
  }
  ::rmdir(dir.c_str());
}

#endif

class TempDir {
 public:
  TempDir() {
#if FIREBASE_PLATFORM_WINDOWS
    static std::atomic<uint64_t> counter{0};
    wchar_t temp_root[MAX_PATH + 1] = {};
    const DWORD len = ::GetTempPathW(MAX_PATH, temp_root);
    EXPECT_GT(len, 0u);
    const std::wstring unique_name = L"firebase_app_options_test_" +
                                     std::to_wstring(::GetCurrentProcessId()) +
                                     L"_" + std::to_wstring(++counter);
    std::wstring full_wide = std::wstring(temp_root, len) + unique_name;
    EXPECT_TRUE(::CreateDirectoryW(full_wide.c_str(), nullptr));
    path_ = WideToUtf8(full_wide);
#else
    const char* tmpdir = std::getenv("TMPDIR");
    std::string base =
        (tmpdir != nullptr && tmpdir[0] != '\0') ? tmpdir : "/tmp";
    while (base.size() > 1 && base.back() == '/') {
      base.pop_back();
    }
    std::string tmpl = base + "/firebase_app_options_test_XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char* created = ::mkdtemp(buf.data());
    EXPECT_NE(created, nullptr);
    if (created != nullptr) {
      path_ = created;
    }
#endif
  }

  ~TempDir() {
    if (path_.empty()) return;
#if FIREBASE_PLATFORM_WINDOWS
    RemoveDirectoryRecursiveWide(Utf8ToWide(path_));
#else
    RemoveDirectoryRecursivePosix(path_);
#endif
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  const std::string& path() const { return path_; }

  std::string Join(std::string_view rel) const {
#if FIREBASE_PLATFORM_WINDOWS
    return path_ + "\\" + std::string(rel);
#else
    return path_ + "/" + std::string(rel);
#endif
  }

  std::string CreateSubdir(std::string_view rel) const {
    const std::string full = Join(rel);
#if FIREBASE_PLATFORM_WINDOWS
    EXPECT_TRUE(::CreateDirectoryW(Utf8ToWide(full).c_str(), nullptr));
#else
    EXPECT_EQ(::mkdir(full.c_str(), 0700), 0);
#endif
    return full;
  }

  std::string WriteFile(std::string_view rel, std::string_view content) const {
    const std::string full = Join(rel);
#if FIREBASE_PLATFORM_WINDOWS
    HANDLE handle =
        ::CreateFileW(Utf8ToWide(full).c_str(), GENERIC_WRITE, 0, nullptr,
                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    EXPECT_NE(handle, INVALID_HANDLE_VALUE);
    if (handle != INVALID_HANDLE_VALUE) {
      size_t offset = 0;
      while (offset < content.size()) {
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>(content.size() - offset);
        EXPECT_TRUE(::WriteFile(handle, content.data() + offset, chunk,
                                &written, nullptr));
        if (written == 0) break;
        offset += written;
      }
      ::CloseHandle(handle);
    }
#else
    int fd = ::open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    EXPECT_GE(fd, 0);
    if (fd >= 0) {
      size_t offset = 0;
      while (offset < content.size()) {
        ssize_t written =
            ::write(fd, content.data() + offset, content.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        EXPECT_GT(written, 0);
        if (written <= 0) break;
        offset += static_cast<size_t>(written);
      }
      ::close(fd);
    }
#endif
    return full;
  }

 private:
  std::string path_;
};

class ScopedWorkingDir {
 public:
  explicit ScopedWorkingDir(const std::string& target_dir) {
#if FIREBASE_PLATFORM_WINDOWS
    const DWORD needed = ::GetCurrentDirectoryW(0, nullptr);
    if (needed > 0) {
      original_wide_.resize(needed);
      const DWORD len = ::GetCurrentDirectoryW(needed, &original_wide_[0]);
      original_wide_.resize(len);
    }
    changed_ = ::SetCurrentDirectoryW(Utf8ToWide(target_dir).c_str()) != 0;
#else
    char buf[4096];
    if (::getcwd(buf, sizeof(buf)) != nullptr) {
      original_ = buf;
    }
    changed_ = (::chdir(target_dir.c_str()) == 0);
#endif
  }

  ~ScopedWorkingDir() {
    if (!changed_) return;
#if FIREBASE_PLATFORM_WINDOWS
    if (!original_wide_.empty()) {
      ::SetCurrentDirectoryW(original_wide_.c_str());
    }
#else
    if (!original_.empty()) {
      EXPECT_EQ(::chdir(original_.c_str()), 0);
    }
#endif
  }

  bool ok() const { return changed_; }

 private:
  bool changed_ = false;
#if FIREBASE_PLATFORM_WINDOWS
  std::wstring original_wide_;
#else
  std::string original_;
#endif
};

// --- Group 1: JSON happy paths ---

TEST(AppOptionsTest, LoadJsonIntoCallerOptions) {
  TempDir dir;
  const std::string path =
      dir.WriteFile("google-services.json", kValidJsonConfig);

  AppOptions options;
  AppOptions* result = AppOptions::LoadFromConfigFile(path.c_str(), &options);
  ASSERT_EQ(result, &options);
  ExpectAppOptionsEq(options, kExpectedJsonOptions);
}

TEST(AppOptionsTest, LoadJsonHeapAllocated) {
  TempDir dir;
  const std::string path = dir.WriteFile("staging.json", kValidJsonConfig);

  std::unique_ptr<AppOptions> options(
      AppOptions::LoadFromConfigFile(path.c_str()));
  ASSERT_NE(options, nullptr);
  ExpectAppOptionsEq(*options, kExpectedJsonOptions);
}

#if !FIREBASE_PLATFORM_ANDROID
TEST(AppOptionsTest, LoadJsonHeapAllocatedAndCreateApp) {
  ScopedAppCleanup cleanup;
  TempDir dir;
  const std::string path = dir.WriteFile("staging-app.json", kValidJsonConfig);

  std::unique_ptr<AppOptions> options(
      AppOptions::LoadFromConfigFile(path.c_str()));
  ASSERT_NE(options, nullptr);
  ExpectAppOptionsEq(*options, kExpectedJsonOptions);

  std::unique_ptr<App> app(App::Create(*options, "loaded_from_file_app"));
  ASSERT_NE(app, nullptr);
  ExpectAppOptionsEq(app->options(), kExpectedJsonOptions);
}
#endif

TEST(AppOptionsTest, LoadJsonWithUtf8Bom) {
  TempDir dir;
  std::string content("\xEF\xBB\xBF", 3);
  content += kValidJsonConfig;
  const std::string path = dir.WriteFile("bom-config.json", content);

  AppOptions options;
  ASSERT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), &options);
  ExpectAppOptionsEq(options, kExpectedJsonOptions);
}

TEST(AppOptionsTest, LoadJsonMultiClientSelectsFirstAndroidClientAndWarns) {
  ScopedLogCapture logs;
  TempDir dir;
  constexpr char kMultiClientJson[] = R"({
    "project_info": {
      "project_number": "222333444555",
      "firebase_url": "https://multi-client-db.firebaseio.com",
      "project_id": "multi-client-project",
      "storage_bucket": "multi-client-bucket.appspot.com"
    },
    "client": [
      {
        "client_info": {
          "mobilesdk_app_id": "1:222333444555:ios:nonandroid000001"
        },
        "api_key": [{ "current_key": "AIzaSyNonAndroidKey000000000000000" }]
      },
      {
        "client_info": {
          "mobilesdk_app_id": "1:222333444555:android:firstandroid0002",
          "android_client_info": {
            "package_name": "com.example.first.android"
          }
        },
        "api_key": [{ "current_key": "AIzaSyFirstAndroidKey0000000000000" }]
      },
      {
        "client_info": {
          "mobilesdk_app_id": "1:222333444555:android:secondandroid003",
          "android_client_info": {
            "package_name": "com.example.second.android"
          }
        },
        "api_key": [{ "current_key": "AIzaSySecondAndroidKey000000000000" }]
      }
    ]
  })";
  const std::string path = dir.WriteFile("multi.json", kMultiClientJson);

  AppOptions options;
  ASSERT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), &options);
  ExpectAppOptionsEq(options, {
                                  "1:222333444555:android:firstandroid0002",
                                  "AIzaSyFirstAndroidKey0000000000000",
                                  "222333444555",
                                  "https://multi-client-db.firebaseio.com",
                                  "",
                                  "multi-client-bucket.appspot.com",
                                  "multi-client-project",
                                  "",
                                  "com.example.first.android",
                              });
  EXPECT_TRUE(logs.HasMessage(kLogLevelWarning, "com.example.first.android"));
}

TEST(AppOptionsTest, LoadJsonWithOptionalFieldsOmitted) {
  ScopedLogCapture logs;
  TempDir dir;
  constexpr char kMinimalJson[] = R"({
    "project_info": {
      "project_number": "333444555666",
      "project_id": "minimal-project"
    },
    "client": [
      {
        "client_info": {
          "mobilesdk_app_id": "1:333444555666:android:minimal000000001",
          "android_client_info": {
            "package_name": "com.example.minimal"
          }
        },
        "api_key": [{ "current_key": "AIzaSyMinimalApiKey000000000000000" }]
      }
    ]
  })";
  const std::string path = dir.WriteFile("minimal.json", kMinimalJson);

  AppOptions options;
  ASSERT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), &options);
  ExpectAppOptionsEq(options, {
                                  "1:333444555666:android:minimal000000001",
                                  "AIzaSyMinimalApiKey000000000000000",
                                  "333444555666",
                                  "",
                                  "",
                                  "",
                                  "minimal-project",
                                  "",
                                  "com.example.minimal",
                              });
  EXPECT_TRUE(logs.HasMessage(kLogLevelWarning, "Database URL"));
  EXPECT_TRUE(logs.HasMessage(kLogLevelWarning, "Storage bucket"));
}

// --- Group 2: Atomic replacement and failure safety ---

TEST(AppOptionsTest, LoadJsonReplacesPrePopulatedOptionsCompletely) {
  TempDir dir;
  constexpr char kSparseJson[] = R"({
    "project_info": {
      "project_id": "replacement-project"
    },
    "client": [
      {
        "client_info": {
          "mobilesdk_app_id": "1:444555666777:android:replace000000001",
          "android_client_info": {
            "package_name": "com.example.replacement"
          }
        }
      }
    ]
  })";
  const std::string path = dir.WriteFile("replacement.json", kSparseJson);

  AppOptions options = MakeSentinelAppOptions();
  ASSERT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), &options);
  ExpectAppOptionsEq(options, {
                                  "1:444555666777:android:replace000000001",
                                  "",
                                  "",
                                  "",
                                  "",
                                  "",
                                  "replacement-project",
                                  "",
                                  "com.example.replacement",
                              });
}

TEST(AppOptionsTest, FailureLeavesPrePopulatedOptionsUnmodified) {
  TempDir dir;
  const std::string missing_path = dir.Join("does-not-exist.json");
  const std::string bad_json_path = dir.WriteFile("bad.json", "{ broken");
  const std::string empty_path = dir.WriteFile("empty.json", "");
  const std::string unknown_path = dir.WriteFile("plain.txt", "hello world");
  const std::string no_app_id_path = dir.WriteFile("no_appid.json", R"({
    "project_info": { "project_id": "p" },
    "client": [{
      "client_info": {
        "android_client_info": { "package_name": "com.example.missing" }
      }
    }]
  })");

  for (const std::string& candidate : {missing_path, bad_json_path, empty_path,
                                       unknown_path, no_app_id_path}) {
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_EQ(AppOptions::LoadFromConfigFile(candidate.c_str(), &options),
              nullptr)
        << "path=" << candidate;
    ExpectAppOptionsEq(options, kSentinelExpected);
  }
}

// --- Group 3: Path and encoding edge cases ---

TEST(AppOptionsTest, NullAndEmptyPathFail) {
  ScopedLogCapture logs;
  AppOptions options = MakeSentinelAppOptions();

  EXPECT_EQ(AppOptions::LoadFromConfigFile(nullptr, &options), nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);
  EXPECT_TRUE(logs.HasAnyAtLevel(kLogLevelError));

  logs.Clear();
  EXPECT_EQ(AppOptions::LoadFromConfigFile("", &options), nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);
  EXPECT_TRUE(logs.HasAnyAtLevel(kLogLevelError));
}

TEST(AppOptionsTest, ReadConfigFileBoundedRejectsEmbeddedNulPath) {
  const std::string_view embedded_nul("a.json\0b", 8);
  const internal::ConfigFileReadResult result =
      internal::ReadConfigFileBounded(embedded_nul);
  EXPECT_EQ(result.status, internal::ConfigFileReadStatus::kInvalidPath);
  EXPECT_TRUE(result.bytes.empty());
}

TEST(AppOptionsTest, InternationalUtf8PathSucceeds) {
  TempDir dir;
  constexpr char kUtf8Subdir[] = "t\xC3\xA9\xC5\x9Dt_dir";
  dir.CreateSubdir(kUtf8Subdir);
  const std::string path = dir.WriteFile(
      std::string(kUtf8Subdir) + "/google-services.json", kValidJsonConfig);

  AppOptions options;
  ASSERT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), &options);
  ExpectAppOptionsEq(options, kExpectedJsonOptions);
}

#if FIREBASE_PLATFORM_WINDOWS
TEST(AppOptionsTest, InvalidUtf8PathFailsOnWindows) {
  const char kInvalidUtf8[] = "\xFF\xFE\\google-services.json";
  const internal::ConfigFileReadResult read_result =
      internal::ReadConfigFileBounded(kInvalidUtf8);
  EXPECT_EQ(read_result.status, internal::ConfigFileReadStatus::kInvalidPath);

  AppOptions options = MakeSentinelAppOptions();
  EXPECT_EQ(AppOptions::LoadFromConfigFile(kInvalidUtf8, &options), nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);
}
#endif

TEST(AppOptionsTest, RelativePathSucceeds) {
  TempDir dir;
  dir.WriteFile("relative-config.json", kValidJsonConfig);

  ScopedWorkingDir cwd(dir.path());
  ASSERT_TRUE(cwd.ok());

  AppOptions options;
  ASSERT_EQ(AppOptions::LoadFromConfigFile("relative-config.json", &options),
            &options);
  ExpectAppOptionsEq(options, kExpectedJsonOptions);
}

TEST(AppOptionsTest, ValidSymlinkSucceedsAndBrokenSymlinkFails) {
  TempDir dir;
  const std::string target = dir.WriteFile("target.json", kValidJsonConfig);
  const std::string link = dir.Join("link.json");
  const std::string broken = dir.Join("broken.json");

#if FIREBASE_PLATFORM_WINDOWS
  if (!::CreateSymbolicLinkW(Utf8ToWide(link).c_str(),
                             Utf8ToWide(target).c_str(), 0)) {
    const DWORD err = ::GetLastError();
    if (err == ERROR_PRIVILEGE_NOT_HELD) {
      GTEST_SKIP()
          << "Symlink creation requires elevated privileges on Windows";
    }
    FAIL() << "CreateSymbolicLinkW failed with Win32 error " << err;
  }
  ASSERT_TRUE(::CreateSymbolicLinkW(
      Utf8ToWide(broken).c_str(),
      Utf8ToWide(dir.Join("nonexistent.json")).c_str(), 0));
#else
  ASSERT_EQ(::symlink(target.c_str(), link.c_str()), 0);
  ASSERT_EQ(::symlink(dir.Join("nonexistent.json").c_str(), broken.c_str()), 0);
#endif

  AppOptions options;
  ASSERT_EQ(AppOptions::LoadFromConfigFile(link.c_str(), &options), &options);
  ExpectAppOptionsEq(options, kExpectedJsonOptions);

  AppOptions sentinel = MakeSentinelAppOptions();
  EXPECT_EQ(AppOptions::LoadFromConfigFile(broken.c_str(), &sentinel), nullptr);
  ExpectAppOptionsEq(sentinel, kSentinelExpected);
}

// --- Group 4: Size limits and special files ---

TEST(AppOptionsTest, ExactOneMiBFileSucceeds) {
  TempDir dir;
  std::string content(kValidJsonConfig);
  ASSERT_LE(content.size(), internal::kMaxConfigFileBytes);
  content.append(internal::kMaxConfigFileBytes - content.size(), ' ');
  ASSERT_EQ(content.size(), internal::kMaxConfigFileBytes);

  const std::string path = dir.WriteFile("exact_1mib.json", content);

  AppOptions options;
  ASSERT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), &options);
  ExpectAppOptionsEq(options, kExpectedJsonOptions);
}

TEST(AppOptionsTest, OneMiBPlusOneByteFileFails) {
  ScopedLogCapture logs;
  TempDir dir;
  std::string content(kValidJsonConfig);
  content.append((internal::kMaxConfigFileBytes + 1) - content.size(), ' ');
  ASSERT_EQ(content.size(), internal::kMaxConfigFileBytes + 1);

  const std::string path = dir.WriteFile("oversize_1mib_plus_1.json", content);

  const internal::ConfigFileReadResult read_result =
      internal::ReadConfigFileBounded(path);
  EXPECT_EQ(read_result.status, internal::ConfigFileReadStatus::kTooLarge);
  EXPECT_TRUE(read_result.bytes.empty());

  AppOptions options = MakeSentinelAppOptions();
  EXPECT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);
  EXPECT_TRUE(logs.HasAnyAtLevel(kLogLevelError));
}

TEST(AppOptionsTest, ReadConfigFileBoundedExactAndOverflowLimit) {
  TempDir dir;
  const std::string payload = "0123456789abcdef";
  const std::string path = dir.WriteFile("small.dat", payload);

  const internal::ConfigFileReadResult exact =
      internal::ReadConfigFileBounded(path, payload.size());
  EXPECT_EQ(exact.status, internal::ConfigFileReadStatus::kOk);
  EXPECT_EQ(exact.bytes, payload);

  const internal::ConfigFileReadResult too_large =
      internal::ReadConfigFileBounded(path, payload.size() - 1);
  EXPECT_EQ(too_large.status, internal::ConfigFileReadStatus::kTooLarge);
  EXPECT_TRUE(too_large.bytes.empty());
}

TEST(AppOptionsTest, ZeroByteFileFails) {
  ScopedLogCapture logs;
  TempDir dir;
  const std::string path = dir.WriteFile("empty.json", "");

  AppOptions options = MakeSentinelAppOptions();
  EXPECT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);
  EXPECT_TRUE(logs.HasAnyAtLevel(kLogLevelError));
}

TEST(AppOptionsTest, DirectoryPathFails) {
  TempDir dir;
  const internal::ConfigFileReadResult read_result =
      internal::ReadConfigFileBounded(dir.path());
  EXPECT_EQ(read_result.status,
            internal::ConfigFileReadStatus::kNotRegularFile);

  AppOptions options = MakeSentinelAppOptions();
  EXPECT_EQ(AppOptions::LoadFromConfigFile(dir.path().c_str(), &options),
            nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);
}

#if !FIREBASE_PLATFORM_WINDOWS
TEST(AppOptionsTest, PosixFifoDoesNotBlockAndFails) {
  TempDir dir;
  const std::string fifo_path = dir.Join("config.fifo");
  ASSERT_EQ(::mkfifo(fifo_path.c_str(), 0600), 0);

  const internal::ConfigFileReadResult read_result =
      internal::ReadConfigFileBounded(fifo_path);
  EXPECT_EQ(read_result.status,
            internal::ConfigFileReadStatus::kNotRegularFile);

  AppOptions options = MakeSentinelAppOptions();
  EXPECT_EQ(AppOptions::LoadFromConfigFile(fifo_path.c_str(), &options),
            nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);
}

TEST(AppOptionsTest, DevZeroFails) {
  const internal::ConfigFileReadResult read_result =
      internal::ReadConfigFileBounded("/dev/zero");
  EXPECT_EQ(read_result.status,
            internal::ConfigFileReadStatus::kNotRegularFile);

  AppOptions options = MakeSentinelAppOptions();
  EXPECT_EQ(AppOptions::LoadFromConfigFile("/dev/zero", &options), nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);
}

TEST(AppOptionsTest, UnreadableFileFails) {
  if (::geteuid() == 0) {
    GTEST_SKIP() << "Root ignores POSIX 0000 file permissions";
  }
  TempDir dir;
  const std::string path = dir.WriteFile("unreadable.json", kValidJsonConfig);
  ASSERT_EQ(::chmod(path.c_str(), 0000), 0);

  const internal::ConfigFileReadResult read_result =
      internal::ReadConfigFileBounded(path);
  EXPECT_EQ(read_result.status,
            internal::ConfigFileReadStatus::kPermissionDenied);

  AppOptions options = MakeSentinelAppOptions();
  EXPECT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);

  EXPECT_EQ(::chmod(path.c_str(), 0600), 0);
}
#endif

// --- Group 5: Format classification and IDL injection hardening ---

TEST(AppOptionsTest, DetectConfigFileFormatClassifiesFormatsCorrectly) {
  EXPECT_EQ(internal::DetectConfigFileFormat(BinaryPlistView()),
            internal::ConfigFileFormat::kPlist);
  EXPECT_EQ(internal::DetectConfigFileFormat(kValidXmlPlist),
            internal::ConfigFileFormat::kPlist);
  EXPECT_EQ(internal::DetectConfigFileFormat("<plist><dict/></plist>"),
            internal::ConfigFileFormat::kPlist);
  EXPECT_EQ(internal::DetectConfigFileFormat("<plist/>"),
            internal::ConfigFileFormat::kPlist);
  EXPECT_EQ(internal::DetectConfigFileFormat(kValidJsonConfig),
            internal::ConfigFileFormat::kJson);
  EXPECT_EQ(internal::DetectConfigFileFormat(std::string("\xEF\xBB\xBF  {}")),
            internal::ConfigFileFormat::kJson);
  EXPECT_EQ(internal::DetectConfigFileFormat(std::string("\xEF\xBB\xBF") +
                                             kValidXmlPlist),
            internal::ConfigFileFormat::kPlist);
  EXPECT_EQ(internal::DetectConfigFileFormat("<plist_other/>"),
            internal::ConfigFileFormat::kUnknown);
  EXPECT_EQ(internal::DetectConfigFileFormat(""),
            internal::ConfigFileFormat::kUnknown);
  EXPECT_EQ(internal::DetectConfigFileFormat("   \t\r\n"),
            internal::ConfigFileFormat::kUnknown);
}

TEST(AppOptionsTest, HtmlAndAndroidResourcesXmlAreUnknownFormat) {
  ScopedLogCapture logs;
  TempDir dir;
  constexpr char kHtml[] = "<html><body>Not Found</body></html>";
  constexpr char kAndroidXml[] =
      R"(<?xml version="1.0" encoding="utf-8"?>
<resources>
  <string name="google_app_id">1:2:android:3</string>
</resources>)";

  EXPECT_EQ(internal::DetectConfigFileFormat(kHtml),
            internal::ConfigFileFormat::kUnknown);
  EXPECT_EQ(internal::DetectConfigFileFormat(kAndroidXml),
            internal::ConfigFileFormat::kUnknown);

  const std::string html_path = dir.WriteFile("error.html", kHtml);
  const std::string xml_path = dir.WriteFile("googleservices.xml", kAndroidXml);

  for (const std::string& p : {html_path, xml_path}) {
    logs.Clear();
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_EQ(AppOptions::LoadFromConfigFile(p.c_str(), &options), nullptr);
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_TRUE(logs.HasMessage(kLogLevelError, "Unrecognized"));
  }
}

TEST(AppOptionsTest, LoadFromJsonConfigRejectsFlatBuffersIdlInclude) {
  ScopedLogCapture logs;
  TempDir dir;
  const std::string target_fbs =
      dir.WriteFile("other.fbs", "table Injected { secret: string; }\n");

  const std::string idl_include = "include \"" + target_fbs + "\";\n";
  AppOptions options = MakeSentinelAppOptions();
  EXPECT_EQ(AppOptions::LoadFromJsonConfig(idl_include.c_str(), &options),
            nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);
  EXPECT_TRUE(
      logs.HasMessage(kLogLevelError, "AppOptions::LoadFromJsonConfig()"));

  logs.Clear();
  constexpr char kIdlTable[] = "table T { x: int; }";
  EXPECT_EQ(AppOptions::LoadFromJsonConfig(kIdlTable, &options), nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);
  EXPECT_TRUE(
      logs.HasMessage(kLogLevelError, "AppOptions::LoadFromJsonConfig()"));
}

// --- Group 6: Malformed JSON hardening ---

TEST(AppOptionsTest, LoadFromJsonConfigNullInputFails) {
  ScopedLogCapture logs;
  AppOptions options = MakeSentinelAppOptions();
  EXPECT_EQ(AppOptions::LoadFromJsonConfig(nullptr, &options), nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);
  EXPECT_TRUE(
      logs.HasMessage(kLogLevelError, "AppOptions::LoadFromJsonConfig()"));
}

TEST(AppOptionsTest, JsonWithEmbeddedNulFails) {
  ScopedLogCapture logs;
  TempDir dir;
  std::string content(kValidJsonConfig);
  content.push_back('\0');
  content += "trailing";
  const std::string path = dir.WriteFile("embedded_nul.json", content);

  AppOptions options = MakeSentinelAppOptions();
  EXPECT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);
  EXPECT_TRUE(logs.HasMessage(kLogLevelError, "embedded NUL"));
}

TEST(AppOptionsTest, LoadJsonFromFileParseErrorLogsPathWithoutContents) {
  ScopedLogCapture logs;
  TempDir dir;
  constexpr char kMissingAppIdJson[] = R"({
    "project_info": {
      "project_id": "secret-project-not-logged"
    },
    "client": [
      {
        "client_info": {
          "android_client_info": {
            "package_name": "com.example.missing.appid"
          }
        }
      }
    ]
  })";
  const std::string path =
      dir.WriteFile("missing_appid_path_check.json", kMissingAppIdJson);

  AppOptions options = MakeSentinelAppOptions();
  EXPECT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), nullptr);
  ExpectAppOptionsEq(options, kSentinelExpected);
  EXPECT_TRUE(logs.HasMessage(kLogLevelError, path));
  EXPECT_FALSE(logs.HasMessage(kLogLevelError, "secret-project-not-logged"));
}

TEST(AppOptionsTest,
     LoadAppOptionsFromJsonConfigFileImplSilentOnNotFoundAndLogsOtherErrors) {
  TempDir dir;
  const std::string missing_path = dir.Join("does-not-exist.json");
  const std::string valid_path = dir.WriteFile("valid.json", kValidJsonConfig);
  const std::string bad_json_path = dir.WriteFile("bad.json", "{ broken");

  {
    ScopedLogCapture logs;
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_FALSE(
        internal::LoadAppOptionsFromJsonConfigFileImpl(nullptr, &options));
    EXPECT_FALSE(internal::LoadAppOptionsFromJsonConfigFileImpl(
        valid_path.c_str(), nullptr));
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_FALSE(logs.HasAnyAtLevel(kLogLevelError));
  }
  {
    ScopedLogCapture logs;
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_FALSE(internal::LoadAppOptionsFromJsonConfigFileImpl(
        missing_path.c_str(), &options));
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_FALSE(logs.HasAnyAtLevel(kLogLevelError));
  }
  {
    ScopedLogCapture logs;
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_FALSE(internal::LoadAppOptionsFromJsonConfigFileImpl(
        dir.path().c_str(), &options));
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_TRUE(logs.HasMessage(kLogLevelError, dir.path()));
  }
  {
    ScopedLogCapture logs;
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_FALSE(internal::LoadAppOptionsFromJsonConfigFileImpl(
        bad_json_path.c_str(), &options));
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_TRUE(logs.HasMessage(kLogLevelError, bad_json_path));
  }
  {
    ScopedLogCapture logs;
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_TRUE(internal::LoadAppOptionsFromJsonConfigFileImpl(
        valid_path.c_str(), &options));
    ExpectAppOptionsEq(options, kExpectedJsonOptions);
    EXPECT_FALSE(logs.HasAnyAtLevel(kLogLevelError));
  }
}

#if FIREBASE_PLATFORM_DESKTOP
TEST(AppOptionsTest, DesktopLoadDefaultSilentFallbackAndErrorHandling) {
  struct ScopedDefaultConfigPath {
    explicit ScopedDefaultConfigPath(const std::string& path) {
      App::SetDefaultConfigPath(path.c_str());
    }
    ~ScopedDefaultConfigPath() { App::SetDefaultConfigPath(""); }
  };

  // Fallback from missing google-services-desktop.json to google-services.json
  // without logging an error for the absent first candidate.
  {
    TempDir dir;
    dir.WriteFile("google-services.json", kValidJsonConfig);
    ScopedDefaultConfigPath config_path(dir.path());
    ScopedLogCapture logs;

    AppOptions options = MakeSentinelAppOptions();
    ASSERT_EQ(AppOptions::LoadDefault(&options), &options);
    ExpectAppOptionsEq(options, kExpectedJsonOptions);
    EXPECT_FALSE(logs.HasAnyAtLevel(kLogLevelError));
  }

  // Malformed google-services-desktop.json logs an error and still falls back
  // to valid google-services.json.
  {
    TempDir dir;
    dir.WriteFile("google-services-desktop.json", "{ malformed");
    dir.WriteFile("google-services.json", kValidJsonConfig);
    ScopedDefaultConfigPath config_path(dir.path());
    ScopedLogCapture logs;

    AppOptions options = MakeSentinelAppOptions();
    ASSERT_EQ(AppOptions::LoadDefault(&options), &options);
    ExpectAppOptionsEq(options, kExpectedJsonOptions);
    EXPECT_TRUE(
        logs.HasMessage(kLogLevelError, "google-services-desktop.json"));
  }

  // Missing both default config files returns nullptr, leaves caller options
  // unchanged, and logs an aggregate error (also verify heap-allocation path).
  {
    TempDir empty_dir;
    ScopedDefaultConfigPath config_path(empty_dir.path());
    ScopedLogCapture logs;

    AppOptions options = MakeSentinelAppOptions();
    EXPECT_EQ(AppOptions::LoadDefault(&options), nullptr);
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_TRUE(
        logs.HasMessage(kLogLevelError, "Unable to load Firebase app options"));

    EXPECT_EQ(AppOptions::LoadDefault(nullptr), nullptr);
  }
}
#endif

TEST(AppOptionsTest, TruncatedJsonAndNonObjectRootFail) {
  ScopedLogCapture logs;
  for (const char* bad_json :
       {"{\"project_info\": {", "[]", "123", "\"str\""}) {
    logs.Clear();
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_EQ(AppOptions::LoadFromJsonConfig(bad_json, &options), nullptr);
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_TRUE(logs.HasAnyAtLevel(kLogLevelError));
    EXPECT_FALSE(logs.HasAnyAtLevel(kLogLevelWarning));
  }
}

TEST(AppOptionsTest, MissingRequiredJsonFieldsFailWithoutOptionalWarnings) {
  const char* kCases[] = {
      // Missing project_info.
      R"({"client": [{"client_info": {"mobilesdk_app_id": "1:1:android:1",
          "android_client_info": {"package_name": "com.example.a"}}}]})",
      // Missing client.
      R"({"project_info": {"project_id": "p"}})",
      // Empty client array.
      R"({"project_info": {"project_id": "p"}, "client": []})",
      // Client without android_client_info.package_name.
      R"({"project_info": {"project_id": "p"},
          "client": [{"client_info": {"mobilesdk_app_id": "1:1:ios:1"}}]})",
      // Missing mobilesdk_app_id.
      R"({"project_info": {"project_id": "p"},
          "client": [{"client_info": {"android_client_info": {"package_name": "com.example.b"}}}]})",
      // Empty mobilesdk_app_id.
      R"({"project_info": {"project_id": "p"},
          "client": [{"client_info": {"mobilesdk_app_id": "",
          "android_client_info": {"package_name": "com.example.c"}}}]})",
  };

  for (const char* json : kCases) {
    ScopedLogCapture logs;
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_EQ(AppOptions::LoadFromJsonConfig(json, &options), nullptr)
        << "json=" << json;
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_TRUE(logs.HasAnyAtLevel(kLogLevelError)) << "json=" << json;
    EXPECT_FALSE(logs.HasAnyAtLevel(kLogLevelWarning)) << "json=" << json;
  }
}

TEST(AppOptionsTest,
     DirectLoadFromJsonConfigMergesOnSuccessAndPreservesOnFailure) {
  constexpr char kPartialJson[] = R"({
    "project_info": {
      "project_id": "merged-project-id"
    },
    "client": [
      {
        "client_info": {
          "mobilesdk_app_id": "1:555666777888:android:merged0000000001",
          "android_client_info": {
            "package_name": "com.example.merged"
          }
        },
        "api_key": [{ "current_key": "AIzaSyMergedApiKey0000000000000000" }]
      }
    ]
  })";

  AppOptions options = MakeSentinelAppOptions();
  ASSERT_EQ(AppOptions::LoadFromJsonConfig(kPartialJson, &options), &options);
  ExpectAppOptionsEq(options, {
                                  "1:555666777888:android:merged0000000001",
                                  "AIzaSyMergedApiKey0000000000000000",
                                  kSentinelExpected.messaging_sender_id,
                                  kSentinelExpected.database_url,
                                  kSentinelExpected.ga_tracking_id,
                                  kSentinelExpected.storage_bucket,
                                  "merged-project-id",
                                  kSentinelExpected.client_id,
                                  "com.example.merged",
                              });

  constexpr char kMissingAppIdJson[] = R"({
    "project_info": {
      "project_id": "should-not-overwrite"
    },
    "client": [
      {
        "client_info": {
          "android_client_info": {
            "package_name": "com.example.shouldnotapply"
          }
        }
      }
    ]
  })";
  AppOptions unchanged = MakeSentinelAppOptions();
  EXPECT_EQ(AppOptions::LoadFromJsonConfig(kMissingAppIdJson, &unchanged),
            nullptr);
  ExpectAppOptionsEq(unchanged, kSentinelExpected);
}

// --- Group 7 & 8: Property list paths (Apple vs non-Apple) ---

#if FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS || FIREBASE_PLATFORM_OSX

TEST(AppOptionsTest, AppleXmlPlistLoadsAllEightFields) {
  TempDir dir;
  const std::string path =
      dir.WriteFile("GoogleService-Info.plist", kValidXmlPlist);

  AppOptions options = MakeSentinelAppOptions();
  ASSERT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), &options);
  ExpectAppOptionsEq(options, kExpectedPlistOptions);
}

TEST(AppOptionsTest, AppleXmlPlistWithUtf8BomLoads) {
  TempDir dir;
  std::string content("\xEF\xBB\xBF", 3);
  content += kValidXmlPlist;
  const std::string path = dir.WriteFile("bom.plist", content);

  AppOptions options;
  ASSERT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), &options);
  ExpectAppOptionsEq(options, kExpectedPlistOptions);
}

TEST(AppOptionsTest, AppleBinaryPlistLoadsAllEightFields) {
  TempDir dir;
  const std::string path = dir.WriteFile("binary.PLIST", BinaryPlistView());

  AppOptions options = MakeSentinelAppOptions();
  ASSERT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), &options);
  ExpectAppOptionsEq(options, kExpectedPlistOptions);
}

TEST(AppOptionsTest, ApplePlistHeapAllocated) {
  TempDir dir;
  const std::string path =
      dir.WriteFile("GoogleService-Info.plist", kValidXmlPlist);

  std::unique_ptr<AppOptions> options(
      AppOptions::LoadFromConfigFile(path.c_str(), nullptr));
  ASSERT_NE(options, nullptr);
  ExpectAppOptionsEq(*options, kExpectedPlistOptions);
}

TEST(AppOptionsTest, ApplePlistIgnoresStandardBooleanSiblingKeys) {
  ScopedLogCapture logs;
  TempDir dir;
  constexpr char kPlistWithBooleans[] =
      R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>GOOGLE_APP_ID</key>
  <string>1:999888777666:ios:abcdef0123456789</string>
  <key>API_KEY</key>
  <string>AIzaSyPlistApiKeyUniqueValue0123456</string>
  <key>GCM_SENDER_ID</key>
  <string>999888777666</string>
  <key>DATABASE_URL</key>
  <string>https://plist-project-db.firebaseio.com</string>
  <key>STORAGE_BUCKET</key>
  <string>plist-project-bucket.appspot.com</string>
  <key>PROJECT_ID</key>
  <string>plist-project-id-unique</string>
  <key>CLIENT_ID</key>
  <string>999888777666-clientid.apps.googleusercontent.com</string>
  <key>BUNDLE_ID</key>
  <string>com.example.plist.bundle</string>
  <key>PLIST_VERSION</key>
  <string>1</string>
  <key>IS_ADS_ENABLED</key>
  <false/>
  <key>IS_ANALYTICS_ENABLED</key>
  <true/>
  <key>IS_APPINVITE_ENABLED</key>
  <true/>
  <key>IS_GCM_ENABLED</key>
  <true/>
  <key>IS_SIGNIN_ENABLED</key>
  <true/>
</dict>
</plist>
)";
  const std::string path =
      dir.WriteFile("with_booleans.plist", kPlistWithBooleans);

  AppOptions options;
  ASSERT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), &options);
  ExpectAppOptionsEq(options, kExpectedPlistOptions);
  EXPECT_FALSE(logs.HasAnyAtLevel(kLogLevelError));
  EXPECT_FALSE(logs.HasAnyAtLevel(kLogLevelWarning));
}

TEST(AppOptionsTest, ApplePlistWithOptionalFieldsOmittedWarnsLikeJson) {
  ScopedLogCapture logs;
  TempDir dir;
  constexpr char kMinimalPlist[] =
      R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>GOOGLE_APP_ID</key>
  <string>1:777888999000:ios:minimalplist0001</string>
  <key>GCM_SENDER_ID</key>
  <string>777888999000</string>
  <key>BUNDLE_ID</key>
  <string>com.example.minimal.plist</string>
</dict>
</plist>
)";
  const std::string path = dir.WriteFile("minimal.plist", kMinimalPlist);

  AppOptions options = MakeSentinelAppOptions();
  ASSERT_EQ(AppOptions::LoadFromConfigFile(path.c_str(), &options), &options);
  ExpectAppOptionsEq(options, {
                                  "1:777888999000:ios:minimalplist0001",
                                  "",
                                  "777888999000",
                                  "",
                                  "",
                                  "",
                                  "",
                                  "",
                                  "com.example.minimal.plist",
                              });
  EXPECT_FALSE(logs.HasAnyAtLevel(kLogLevelError));
  EXPECT_TRUE(logs.HasMessage(kLogLevelWarning, "Database URL"));
  EXPECT_TRUE(logs.HasMessage(kLogLevelWarning, "Storage bucket"));
  EXPECT_TRUE(logs.HasMessage(kLogLevelWarning, "Project ID"));
  EXPECT_TRUE(logs.HasMessage(kLogLevelWarning, "API key"));
}

TEST(AppOptionsTest, AppleMalformedAndInvalidPlistsFail) {
  TempDir dir;
  const std::string malformed_path = dir.WriteFile(
      "malformed.plist",
      "<plist version=\"1.0\"><dict><key>GOOGLE_APP_ID</key><unclosed>");
  const std::string array_root_path = dir.WriteFile(
      "array.plist",
      "<plist version=\"1.0\"><array><string>x</string></array></plist>");
  const std::string non_string_path =
      dir.WriteFile("non_string.plist",
                    R"(<plist version="1.0"><dict>
           <key>GOOGLE_APP_ID</key><string>1:1:ios:1</string>
           <key>API_KEY</key><integer>12345</integer>
         </dict></plist>)");
  const std::string info_plist_path =
      dir.WriteFile("Info.plist",
                    R"(<plist version="1.0"><dict>
           <key>CFBundleIdentifier</key><string>com.example.app</string>
         </dict></plist>)");
  const std::string empty_app_id_path =
      dir.WriteFile("empty_appid.plist",
                    R"(<plist version="1.0"><dict>
           <key>GOOGLE_APP_ID</key><string></string>
           <key>API_KEY</key><string>AIzaSyEmptyAppIdKey00000000000000</string>
         </dict></plist>)");

  {
    ScopedLogCapture logs;
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_EQ(AppOptions::LoadFromConfigFile(malformed_path.c_str(), &options),
              nullptr);
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_TRUE(logs.HasAnyAtLevel(kLogLevelError));
  }
  {
    ScopedLogCapture logs;
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_EQ(AppOptions::LoadFromConfigFile(array_root_path.c_str(), &options),
              nullptr);
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_TRUE(logs.HasMessage(kLogLevelError, "dictionary"));
  }
  {
    ScopedLogCapture logs;
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_EQ(AppOptions::LoadFromConfigFile(non_string_path.c_str(), &options),
              nullptr);
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_TRUE(logs.HasMessage(kLogLevelError, "API_KEY"));
  }
  {
    ScopedLogCapture logs;
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_EQ(AppOptions::LoadFromConfigFile(info_plist_path.c_str(), &options),
              nullptr);
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_TRUE(logs.HasMessage(kLogLevelError, "GOOGLE_APP_ID"));
  }
  {
    ScopedLogCapture logs;
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_EQ(
        AppOptions::LoadFromConfigFile(empty_app_id_path.c_str(), &options),
        nullptr);
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_TRUE(logs.HasMessage(kLogLevelError, "GOOGLE_APP_ID"));
    EXPECT_FALSE(logs.HasAnyAtLevel(kLogLevelWarning));
  }
}

#else

TEST(AppOptionsTest, NonAppleXmlAndBinaryPlistsFailWithActionableError) {
  TempDir dir;
  const std::string xml_path =
      dir.WriteFile("GoogleService-Info.plist", kValidXmlPlist);
  const std::string bin_path =
      dir.WriteFile("GoogleService-Info-binary.plist", BinaryPlistView());

  for (const std::string& p : {xml_path, bin_path}) {
    ScopedLogCapture logs;
    AppOptions options = MakeSentinelAppOptions();
    EXPECT_EQ(AppOptions::LoadFromConfigFile(p.c_str(), &options), nullptr)
        << "path=" << p;
    ExpectAppOptionsEq(options, kSentinelExpected);
    EXPECT_TRUE(logs.HasMessage(kLogLevelError, "google-services.json"))
        << "path=" << p;
    EXPECT_TRUE(logs.HasMessage(kLogLevelError, "Apple platforms"))
        << "path=" << p;
  }
}

#endif

// --- Group 9: Concurrency ---

TEST(AppOptionsTest, ConcurrentLoadFromConfigFileIsThreadSafe) {
  TempDir dir;
  const std::string valid_path = dir.WriteFile("valid.json", kValidJsonConfig);
  const std::string invalid_path = dir.WriteFile("invalid.json", "{ broken");

  constexpr int kNumThreads = 8;
  constexpr int kIterations = 25;
  std::vector<std::thread> threads;
  threads.reserve(kNumThreads);

  for (int t = 0; t < kNumThreads; ++t) {
    threads.emplace_back([&, t]() {
      for (int i = 0; i < kIterations; ++i) {
        if ((t + i) % 2 == 0) {
          AppOptions options;
          AppOptions* loaded =
              AppOptions::LoadFromConfigFile(valid_path.c_str(), &options);
          ASSERT_EQ(loaded, &options);
          ExpectAppOptionsEq(options, kExpectedJsonOptions);
        } else {
          AppOptions options = MakeSentinelAppOptions();
          EXPECT_EQ(
              AppOptions::LoadFromConfigFile(invalid_path.c_str(), &options),
              nullptr);
          ExpectAppOptionsEq(options, kSentinelExpected);
        }
      }
    });
  }

  for (auto& thread : threads) {
    thread.join();
  }
}

}  // namespace
}  // namespace firebase
