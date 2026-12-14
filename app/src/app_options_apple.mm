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

#include "app/src/app_options_internal.h"

#if FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS || FIREBASE_PLATFORM_OSX

#import <Foundation/Foundation.h>

#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "app/src/include/firebase/internal/common.h"
#include "app/src/log.h"

namespace firebase {
namespace internal {

namespace {

constexpr std::string_view kBinaryPlistMagic("bplist", 6);

}  // namespace

std::optional<AppOptions> LoadAppOptionsFromPlistBytes(std::string_view path,
                                                       std::string_view bytes) {
  const std::string path_str(path);
  if (bytes.empty()) {
    LogError("Firebase plist config file '%s' is empty.", path_str.c_str());
    return std::nullopt;
  }

  std::string_view payload = bytes;
  const bool is_binary_plist = bytes.size() >= kBinaryPlistMagic.size() &&
                               bytes.substr(0, kBinaryPlistMagic.size()) == kBinaryPlistMagic;
  if (!is_binary_plist) {
    payload = StripUtf8Bom(payload);
    if (payload.empty()) {
      LogError("Firebase plist config file '%s' is empty.", path_str.c_str());
      return std::nullopt;
    }
  }

  std::optional<AppOptions> result;
  @autoreleasepool {
    // Use autorelease-returning Foundation factories exclusively so this file
    // stays leak-free under both iOS ARC and macOS Desktop MRC without
    // conditional retain/release code.
    NSData* data = [NSData dataWithBytesNoCopy:const_cast<char*>(payload.data())
                                        length:payload.size()
                                  freeWhenDone:NO];
    if (data == nil) {
      LogError("Failed to create NSData buffer for Firebase plist '%s'.", path_str.c_str());
      return std::nullopt;
    }

    NSError* ns_error = nil;
    id plist = [NSPropertyListSerialization propertyListWithData:data
                                                         options:NSPropertyListImmutable
                                                          format:nullptr
                                                           error:&ns_error];
    if (plist == nil) {
      const char* error_desc = "unknown error";
      if (ns_error != nil && ns_error.localizedDescription != nil &&
          ns_error.localizedDescription.UTF8String != nullptr) {
        error_desc = ns_error.localizedDescription.UTF8String;
      }
      LogError("Failed to parse Firebase plist config '%s': %s.", path_str.c_str(), error_desc);
      return std::nullopt;
    }

    if (![plist isKindOfClass:[NSDictionary class]]) {
      LogError("Firebase plist config '%s' must have a dictionary at its root.", path_str.c_str());
      return std::nullopt;
    }

    NSDictionary* dict = plist;
    AppOptions parsed;

    auto read_string_field = [&](NSString* key, const char* key_name,
                                 void (AppOptions::*setter)(const char*)) -> bool {
      id raw_value = [dict objectForKey:key];
      if (raw_value == nil) {
        return true;
      }
      if (![raw_value isKindOfClass:[NSString class]]) {
        LogError("Firebase plist config '%s' has non-string value for key '%s'.", path_str.c_str(),
                 key_name);
        return false;
      }
      NSString* str_value = raw_value;
      const char* utf8 = str_value.UTF8String;
      if (utf8 == nullptr) {
        LogError("Firebase plist config '%s' failed UTF-8 conversion for key '%s'.",
                 path_str.c_str(), key_name);
        return false;
      }
      (parsed.*setter)(utf8);
      return true;
    };

    if (!read_string_field(@"GOOGLE_APP_ID", "GOOGLE_APP_ID", &AppOptions::set_app_id) ||
        !read_string_field(@"API_KEY", "API_KEY", &AppOptions::set_api_key) ||
        !read_string_field(@"GCM_SENDER_ID", "GCM_SENDER_ID",
                           &AppOptions::set_messaging_sender_id) ||
        !read_string_field(@"DATABASE_URL", "DATABASE_URL", &AppOptions::set_database_url) ||
        !read_string_field(@"STORAGE_BUCKET", "STORAGE_BUCKET", &AppOptions::set_storage_bucket) ||
        !read_string_field(@"PROJECT_ID", "PROJECT_ID", &AppOptions::set_project_id) ||
        !read_string_field(@"CLIENT_ID", "CLIENT_ID", &AppOptions::set_client_id) ||
        !read_string_field(@"BUNDLE_ID", "BUNDLE_ID", &AppOptions::set_package_name)) {
      return std::nullopt;
    }

    if (std::strlen(parsed.app_id()) == 0) {
      LogError("'GOOGLE_APP_ID' not found or empty in Firebase plist config '%s'.",
               path_str.c_str());
      return std::nullopt;
    }

    struct ValidateOption {
      const char* option_value;
      const char* option_name;
    } options_to_validate[] = {
        {parsed.database_url(), "Database URL"},
        {parsed.storage_bucket(), "Storage bucket"},
        {parsed.project_id(), "Project ID"},
        {parsed.api_key(), "API key"},
    };
    for (size_t i = 0; i < FIREBASE_ARRAYSIZE(options_to_validate); ++i) {
      const auto& validate_option = options_to_validate[i];
      if (std::strlen(validate_option.option_value) == 0) {
        LogWarning("%s not set in the Firebase config.", validate_option.option_name);
      }
    }

    result = std::move(parsed);
  }

  return result;
}

}  // namespace internal
}  // namespace firebase

#endif  // FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS ||
        // FIREBASE_PLATFORM_OSX
