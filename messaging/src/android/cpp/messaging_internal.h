// Copyright 2017 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef FIREBASE_MESSAGING_SRC_ANDROID_CPP_MESSAGING_INTERNAL_H_
#define FIREBASE_MESSAGING_SRC_ANDROID_CPP_MESSAGING_INTERNAL_H_

#include <stdio.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "app/src/log.h"

namespace firebase {
namespace messaging {

namespace internal {

inline constexpr size_t kMaxLocalStorageFileSize = 16 * 1024 * 1024;

struct FileCloser {
  void operator()(FILE* file) const {
    if (file != nullptr) {
      fclose(file);
    }
  }
};

using ScopedFile = std::unique_ptr<FILE, FileCloser>;

// Loads a regular file into a byte string, logging an error and returning
// std::nullopt on any I/O failure or if the file exceeds max_size rather than
// aborting.
inline std::optional<std::string> LoadFile(
    const char* name, size_t max_size = kMaxLocalStorageFileSize) {
  if (name == nullptr) {
    LogError("Failed to open messaging storage file: path is null.");
    return std::nullopt;
  }
  ScopedFile file(fopen(name, "rb"));
  if (!file) {
    LogError("Failed to open messaging storage file '%s' (errno=%d).", name,
             errno);
    return std::nullopt;
  }
  struct stat file_stat{};
  if (fstat(fileno(file.get()), &file_stat) != 0) {
    LogError("Failed to stat messaging storage file '%s' (errno=%d).", name,
             errno);
    return std::nullopt;
  }
  if (!S_ISREG(file_stat.st_mode)) {
    LogError("Messaging storage path '%s' is not a regular file.", name);
    return std::nullopt;
  }
  std::string buffer;
  const size_t effective_max_size = std::min(max_size, buffer.max_size());
  if (file_stat.st_size < 0) {
    LogError("Invalid size for messaging storage file '%s'.", name);
    return std::nullopt;
  }
  if (static_cast<uint64_t>(file_stat.st_size) > effective_max_size) {
    LogError(
        "Messaging storage file '%s' exceeds maximum size "
        "(%" PRIu64 " > %zu bytes).",
        name, static_cast<uint64_t>(file_stat.st_size), effective_max_size);
    return std::nullopt;
  }
  if (fseek(file.get(), 0L, SEEK_END) != 0) {
    LogError("Failed to seek messaging storage file '%s' (errno=%d).", name,
             errno);
    return std::nullopt;
  }
  const auto file_size = ftell(file.get());
  if (file_size < 0) {
    LogError(
        "Failed to determine size of messaging storage file '%s' "
        "(errno=%d).",
        name, errno);
    return std::nullopt;
  }
  if (static_cast<uint64_t>(file_size) > effective_max_size) {
    LogError(
        "Messaging storage file '%s' exceeds maximum size "
        "(%" PRIu64 " > %zu bytes).",
        name, static_cast<uint64_t>(file_size), effective_max_size);
    return std::nullopt;
  }
  if (file_size > 0) {
    if (fseek(file.get(), 0L, SEEK_SET) != 0) {
      LogError("Failed to rewind messaging storage file '%s' (errno=%d).", name,
               errno);
      return std::nullopt;
    }
    const size_t expected_size = static_cast<size_t>(file_size);
    buffer.resize(expected_size);
    const size_t bytes_read =
        fread(buffer.data(), 1, expected_size, file.get());
    if (ferror(file.get()) != 0) {
      LogError("Failed to read messaging storage file '%s' (errno=%d).", name,
               errno);
      return std::nullopt;
    }
    if (bytes_read != expected_size) {
      LogError(
          "Short read on messaging storage file '%s' "
          "(read %zu of %zu bytes).",
          name, bytes_read, expected_size);
      return std::nullopt;
    }
  }
  if (fclose(file.release()) != 0) {
    LogError("Failed to close messaging storage file '%s' (errno=%d).", name,
             errno);
    return std::nullopt;
  }
  return buffer;
}

}  // namespace internal

// LINT.IfChange
static const char kLockfile[] = "FIREBASE_CLOUD_MESSAGING_LOCKFILE";
// LINT.ThenChange(//depot_firebase_cpp/messaging/client/cpp/src/android/java/com/google/firebase/messaging/cpp/ListenerService.java)

// LINT.IfChange
static const char kStorageFile[] = "FIREBASE_CLOUD_MESSAGING_LOCAL_STORAGE";
// LINT.ThenChange(//depot_firebase_cpp/messaging/client/cpp/src/android/java/com/google/firebase/messaging/cpp/ListenerService.java)

// Acquires a lock on a lock file and releases when this object goes out
// of scope.
class FileLocker {
 public:
  // Lock a lock file.
  explicit FileLocker(const char* lock_filename);

  // Release the lock, if it was successfully required.
  ~FileLocker();

  // Returns true if the lock was successfully acquired.
  bool IsLocked() const { return lock_file_descriptor_ >= 0; }

  // Acquires a lock on the lockfile which acts as a mutex between separate
  // processes. We use this to prevent race conditions when writing or consuming
  // the contents of the storage file. This should be called at the beginning
  // of a critical section.
  static int AcquireLock(const char* lock_filename);

  // Releases the lock on the lockfile. This should be called at the end of a
  // critical section.
  static void ReleaseLock(const char* lock_filename, int fd);

 private:
  const char* lock_filename_;
  int lock_file_descriptor_;
};

}  // namespace messaging
}  // namespace firebase

#endif  // FIREBASE_MESSAGING_SRC_ANDROID_CPP_MESSAGING_INTERNAL_H_
