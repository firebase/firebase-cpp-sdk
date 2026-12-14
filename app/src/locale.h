
/*
 * Copyright 2019 Google LLC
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

#ifndef FIREBASE_APP_SRC_LOCALE_H_
#define FIREBASE_APP_SRC_LOCALE_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "app/src/include/firebase/internal/platform.h"

namespace firebase {
namespace internal {

// Get the current locale, e.g. "en_US". Returns an empty string if
// the locale cannot be discerned.
std::string GetLocale();

// Get the current time zone, e.g. "US/Pacific" or "EDT".
std::string GetTimezone();

#if FIREBASE_PLATFORM_WINDOWS || FIREBASE_PLATFORM_LINUX

#if FIREBASE_PLATFORM_WINDOWS
#define FIREBASE_WINDOWS_ICU_CALL __cdecl
#else
#define FIREBASE_WINDOWS_ICU_CALL
#endif

// Function pointers matching Windows SDK <icu.h> (U_CAPI ... U_EXPORT2 ->
// __cdecl) with 16-bit UTF-16 UChar and 32-bit UErrorCode.
struct WindowsIcuApi {
  // NOLINTNEXTLINE(readability/casting)
  typedef int32_t(FIREBASE_WINDOWS_ICU_CALL* GetTimeZoneIDForWindowsIDFn)(
      const uint16_t* winid, int32_t len, const char* region, uint16_t* id,
      int32_t id_capacity, int32_t* status);
  typedef const char*(FIREBASE_WINDOWS_ICU_CALL* ErrorNameFn)(int32_t code);

  GetTimeZoneIDForWindowsIDFn get_tz_id_for_windows_id = nullptr;
  ErrorNameFn error_name = nullptr;
};

#if FIREBASE_PLATFORM_WINDOWS
// Dynamically loads icu.dll from System32 once and resolves the time zone
// conversion symbols. Returns null pointers when icu.dll or the required
// symbol is unavailable.
const WindowsIcuApi& GetWindowsIcuApi();
#endif  // FIREBASE_PLATFORM_WINDOWS

// Converts a null-terminated UTF-16 Windows time zone ID (e.g.,
// "Pacific Standard Time") to an IANA time zone ID (e.g.,
// "America/Los_Angeles") using the provided ICU function table. Returns
// std::nullopt if ICU is unavailable or conversion fails.
std::optional<std::string> ConvertWindowsTimezoneToIana(
    const uint16_t* windows_tz_utf16, std::string_view windows_tz_utf8,
    std::string_view locale_name, const WindowsIcuApi& icu_api);

#endif  // FIREBASE_PLATFORM_WINDOWS || FIREBASE_PLATFORM_LINUX

}  // namespace internal
}  // namespace firebase

#endif  // FIREBASE_APP_SRC_LOCALE_H_
