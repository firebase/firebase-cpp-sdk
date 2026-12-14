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

#include "app/src/locale.h"

#include <cstdint>
#include <cstring>

#include "app/src/include/firebase/internal/platform.h"
#include "app/src/log.h"

#if FIREBASE_PLATFORM_OSX || FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
#error "This file does not support iOS and OS X, use locale_apple.mm instead."
#elif FIREBASE_PLATFORM_ANDROID
#error "This file is not support on Android."
#elif FIREBASE_PLATFORM_WINDOWS
#include <time.h>
#include <windows.h>
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
#elif FIREBASE_PLATFORM_LINUX
#include <clocale>
#include <ctime>
#include <fstream>
#else
#error "Unknown platform."
#endif  // platform selector

#include <algorithm>
#include <codecvt>
#include <locale>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/src/thread.h"

namespace firebase {
namespace internal {

// Get the current locale, e.g. "en_US"
std::string GetLocale() {
#if FIREBASE_PLATFORM_WINDOWS
  LCID lang_id = GetThreadLocale();
  std::vector<wchar_t> locale_name(LOCALE_NAME_MAX_LENGTH);
  if (LCIDToLocaleName(lang_id, &locale_name[0], LOCALE_NAME_MAX_LENGTH, 0) ==
      0) {
    return "";
  }
  std::wstring woutput(&locale_name[0]);
  std::string output(woutput.begin(), woutput.end());
  // Change all hyphens to underscores to normalize the locale.
  std::replace(output.begin(), output.end(), '-', '_');
  return output;
#elif FIREBASE_PLATFORM_LINUX
  // If std::locale() has been customized, return it, else return the contents
  // of the LANG or LC_CTYPE environment variables if set, or otherwise return a
  // default locale (empty in real life, or placeholder when running in a unit
  // test, as the test environment has no locale variables set).
  // clang-format off
  std::string output = std::locale().name() != "C"
                           ? std::locale().name()
                           : getenv("LANG")
                                 ? getenv("LANG")
                                 : getenv("LC_CTYPE")
                                       ? getenv("LC_CTYPE")
                                       : getenv("TEST_TMPDIR") ? "en_US" : "";
  // clang-format on
  // Some of the environment variables have a "." after the name to specify the
  // terminal encoding, e.g.  "en_US.UTF-8", so we want to cut the string on the
  // ".".
  size_t cut = output.find('.');
  if (cut != std::string::npos) {
    output = output.substr(0, cut);
  }
  // Do the same with a "@" which some locales also have.
  cut = output.find('@');
  if (cut != std::string::npos) {
    output = output.substr(0, cut);
  }
  return output;
#else
  // An error was already triggered above.
  return "";
#endif  // platform selector
}

#if FIREBASE_PLATFORM_WINDOWS || FIREBASE_PLATFORM_LINUX
namespace {

// ICU UErrorCode values <= 0 (U_ZERO_ERROR) indicate success (warnings are
// negative; errors are positive), matching ICU's U_SUCCESS() macro.
constexpr bool IsIcuSuccess(int32_t error_code) { return error_code <= 0; }

const char* GetIcuErrorName(const WindowsIcuApi& icu_api, int32_t error_code) {
  if (icu_api.error_name != nullptr) {
    const char* name = icu_api.error_name(error_code);
    if (name != nullptr) {
      return name;
    }
  }
  return "unknown";
}

std::optional<std::string> Utf16ToUtf8(const uint16_t* input, size_t length) {
  std::string output;
  output.reserve(length);
  for (size_t i = 0; i < length; ++i) {
    uint32_t code_point = input[i];
    if (code_point >= 0xD800 && code_point <= 0xDBFF) {
      if (i + 1 >= length) {
        return std::nullopt;
      }
      uint32_t low = input[++i];
      if (low < 0xDC00 || low > 0xDFFF) {
        return std::nullopt;
      }
      code_point = 0x10000 + (((code_point - 0xD800) << 10) | (low - 0xDC00));
    } else if (code_point >= 0xDC00 && code_point <= 0xDFFF) {
      return std::nullopt;
    }

    if (code_point <= 0x7F) {
      output.push_back(static_cast<char>(code_point));
    } else if (code_point <= 0x7FF) {
      output.push_back(static_cast<char>(0xC0 | (code_point >> 6)));
      output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else if (code_point <= 0xFFFF) {
      output.push_back(static_cast<char>(0xE0 | (code_point >> 12)));
      output.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
      output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else {
      output.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
      output.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
      output.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
      output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    }
  }
  return output;
}

}  // namespace

#if FIREBASE_PLATFORM_WINDOWS
const WindowsIcuApi& GetWindowsIcuApi() {
  // Function-local static avoids repeated LoadLibraryExW calls and is
  // thread-safe (C++11+). WindowsIcuApi is trivially destructible (no exit-time
  // destructor), intentionally keeping icu.dll loaded for the process lifetime
  // so cached pointers remain valid without calling FreeLibrary under loader
  // lock during process shutdown.
  static const WindowsIcuApi api = []() {
    WindowsIcuApi loaded;
    HMODULE icu_module =
        LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (icu_module == nullptr) {
      LogDebug(
          "icu.dll is not available on this system (error %u). Falling back "
          "to Windows time zone names.",
          static_cast<unsigned int>(GetLastError()));
      return loaded;
    }
    loaded.get_tz_id_for_windows_id =
        reinterpret_cast<WindowsIcuApi::GetTimeZoneIDForWindowsIDFn>(
            GetProcAddress(icu_module, "ucal_getTimeZoneIDForWindowsID"));
    if (loaded.get_tz_id_for_windows_id == nullptr) {
      LogDebug(
          "ucal_getTimeZoneIDForWindowsID was not found in icu.dll (error "
          "%u). Falling back to Windows time zone names.",
          static_cast<unsigned int>(GetLastError()));
      FreeLibrary(icu_module);
      return loaded;
    }
    loaded.error_name = reinterpret_cast<WindowsIcuApi::ErrorNameFn>(
        GetProcAddress(icu_module, "u_errorName"));
    return loaded;
  }();
  return api;
}
#endif  // FIREBASE_PLATFORM_WINDOWS

std::optional<std::string> ConvertWindowsTimezoneToIana(
    const uint16_t* windows_tz_utf16, std::string_view windows_tz_utf8,
    std::string_view locale_name, const WindowsIcuApi& icu_api) {
  if (windows_tz_utf16 == nullptr ||
      icu_api.get_tz_id_for_windows_id == nullptr) {
    return std::nullopt;
  }

  uint16_t iana_time_zone_buffer[128];
  constexpr int32_t kIanaBufferCapacity = static_cast<int32_t>(
      sizeof(iana_time_zone_buffer) / sizeof(iana_time_zone_buffer[0]));
  int32_t size = 0;
  bool got_time_zone = false;

  if (locale_name.size() >= 5) {
    iana_time_zone_buffer[0] = 0;
    int32_t error_code = 0;
    // Try time zone first with the region code returned above, assuming it's
    // at least 5 characters. For example, "en_US" -> "US"
    std::string region_code(locale_name.substr(3, 2));
    size = icu_api.get_tz_id_for_windows_id(
        windows_tz_utf16, -1, region_code.c_str(), iana_time_zone_buffer,
        kIanaBufferCapacity, &error_code);
    got_time_zone =
        (IsIcuSuccess(error_code) && size > 0 && size < kIanaBufferCapacity);
    if (!got_time_zone) {
      LogDebug(
          "Couldn't convert Windows time zone '%.*s' with region '%s' to IANA: "
          "%s (%x). Falling back to non-region time zone conversion.",
          static_cast<int>(windows_tz_utf8.size()), windows_tz_utf8.data(),
          region_code.c_str(), GetIcuErrorName(icu_api, error_code),
          error_code);
    }
  }
  if (!got_time_zone) {
    iana_time_zone_buffer[0] = 0;
    int32_t error_code = 0;
    // Try without specifying a region
    size = icu_api.get_tz_id_for_windows_id(windows_tz_utf16, -1, nullptr,
                                            iana_time_zone_buffer,
                                            kIanaBufferCapacity, &error_code);
    got_time_zone =
        (IsIcuSuccess(error_code) && size > 0 && size < kIanaBufferCapacity);
    if (!got_time_zone) {
      // Couldn't convert to IANA
      LogDebug(
          "Couldn't convert time zone '%.*s' to IANA: %s (%x). Falling back to "
          "Windows time zone name.",
          static_cast<int>(windows_tz_utf8.size()), windows_tz_utf8.data(),
          GetIcuErrorName(icu_api, error_code), error_code);
      return std::nullopt;
    }
  }
  std::optional<std::string> iana_tz_utf8 =
      Utf16ToUtf8(iana_time_zone_buffer, static_cast<size_t>(size));
  if (!iana_tz_utf8.has_value()) {
    LogError("Failed to convert IANA time zone to UTF-8.");
  }
  return iana_tz_utf8;
}
#endif  // FIREBASE_PLATFORM_WINDOWS || FIREBASE_PLATFORM_LINUX

#if FIREBASE_PLATFORM_WINDOWS
std::wstring GetWindowsTimezoneInEnglish(int daylight) {
  struct TzNames {
    std::wstring standard;
    std::wstring daylight;
  } tz_names;
  Thread thread(
      [](TzNames* tz_names_ptr) {
        SetThreadUILanguage(MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US));
        TIME_ZONE_INFORMATION tzi;
        GetTimeZoneInformation(&tzi);
        tz_names_ptr->standard = tzi.StandardName;
        tz_names_ptr->daylight = tzi.DaylightName;
      },
      &tz_names);
  thread.Join();

  return daylight ? tz_names.daylight : tz_names.standard;
}
#endif  // FIREBASE_PLATFORM_WINDOWS

// Get the current time zone, e.g. "US/Pacific"
std::string GetTimezone() {
#if FIREBASE_PLATFORM_WINDOWS
  static bool tz_was_set = false;
  if (!tz_was_set) {
    _tzset();  // Set the time zone used by the below functions, based on OS
               // settings or the TZ variable, as appropriate.
    tz_was_set = true;
  }

  // Get the non-daylight time zone, as the IANA conversion below requires the
  // name of the standard time zone. For example, "Central European Standard
  // Time" which converts to "Europe/Warsaw" or similar.
  std::wstring windows_tz_utf16 = GetWindowsTimezoneInEnglish(0);
  std::string windows_tz_utf8;
  {
    std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>, wchar_t> to_utf8;
    windows_tz_utf8 = to_utf8.to_bytes(windows_tz_utf16);
  }

  // Windows' wchar_t is 16-bit UTF-16, matching ICU's UChar ABI.
  static_assert(sizeof(wchar_t) == sizeof(uint16_t),
                "Windows wchar_t must be 16-bit UTF-16 to match ICU UChar");
  const WindowsIcuApi& icu_api = GetWindowsIcuApi();
  if (icu_api.get_tz_id_for_windows_id != nullptr) {
    std::optional<std::string> iana_tz = ConvertWindowsTimezoneToIana(
        reinterpret_cast<const uint16_t*>(windows_tz_utf16.c_str()),
        windows_tz_utf8, GetLocale(), icu_api);
    if (iana_tz.has_value()) {
      return *iana_tz;
    }
  }
  {
    // Either the IANA time zone couldn't be determined, or couldn't be
    // converted into UTF-8 for some reason.
    //
    // In any case, return the Windows time zone ID as a backup. We now need to
    // get the correct daylight saving time setting to get the right name.
    //
    // Also, note as above that _get_tzname() doesn't return a UTF-8 name,
    // rather CP-1252, so convert it to UTF-8 (via UTF-16) before returning.

    int daylight = 0;  // daylight savings time?
    if (_get_daylight(&daylight) != 0) {
      // Couldn't determine daylight saving time, return the old name.
      return windows_tz_utf8;
    }
    if (daylight) {
      windows_tz_utf16 = GetWindowsTimezoneInEnglish(daylight);
      {
        std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>, wchar_t> to_utf8;
        windows_tz_utf8 = to_utf8.to_bytes(windows_tz_utf16);
      }
    }
    return windows_tz_utf8;
  }

#elif FIREBASE_PLATFORM_LINUX
  // Ubuntu: Check /etc/timezone for the full time zone name.
  std::ifstream tz_file("/etc/timezone");
  std::string tz;
  if (std::getline(tz_file, tz)) {
    // Trim trailing whitespace, including the '\r' of a CRLF line ending.
    tz.erase(tz.find_last_not_of(" \t\r\n") + 1);
    if (!tz.empty()) {
      return tz;
    }
  }
  // If TZ environment variable is defined and not empty, use it, else use
  // tzname.
  return (getenv("TZ") && *getenv("TZ")) ? getenv("TZ")
                                         : tzname[daylight ? 1 : 0];
#else
  // An error was already triggered above.
  return "";
#endif  // platform selector
}

}  // namespace internal
}  // namespace firebase
