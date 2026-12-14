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

#ifndef FIREBASE_APP_SRC_APP_OPTIONS_INTERNAL_H_
#define FIREBASE_APP_SRC_APP_OPTIONS_INTERNAL_H_

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "app/src/include/firebase/app.h"
#include "app/src/include/firebase/internal/platform.h"

namespace firebase {
namespace internal {

inline constexpr size_t kMaxConfigFileBytes = 1024 * 1024;  // 1 MiB.

enum class ConfigFileReadStatus {
  kOk,
  kInvalidPath,
  kNotFound,
  kPermissionDenied,
  kNotRegularFile,
  kTooLarge,
  kIoError,
};

struct ConfigFileReadResult {
  ConfigFileReadStatus status = ConfigFileReadStatus::kIoError;
  std::string bytes;
  std::string detail;
};

enum class ConfigFileFormat {
  kUnknown,
  kJson,
  kPlist,
};

ConfigFileReadResult ReadConfigFileBounded(
    std::string_view path, size_t max_bytes = kMaxConfigFileBytes);
ConfigFileFormat DetectConfigFileFormat(std::string_view bytes);
std::string_view StripUtf8Bom(std::string_view bytes);

std::optional<AppOptions> LoadAppOptionsFromJsonBytes(std::string_view path,
                                                      std::string_view bytes);
bool LoadAppOptionsFromJsonConfigFileImpl(const char* path,
                                          AppOptions* options);

#if FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS || FIREBASE_PLATFORM_OSX
std::optional<AppOptions> LoadAppOptionsFromPlistBytes(std::string_view path,
                                                       std::string_view bytes);
#endif

}  // namespace internal
}  // namespace firebase

#endif  // FIREBASE_APP_SRC_APP_OPTIONS_INTERNAL_H_
