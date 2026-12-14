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

#include <codecvt>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "app/src/include/firebase/internal/platform.h"
#include "app/src/log.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

#if FIREBASE_PLATFORM_WINDOWS
#include <windows.h>
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif
#else
#include <clocale>
#endif  // FIREBASE_PLATFORM_WINDOWS

namespace firebase {
namespace internal {

#if FIREBASE_PLATFORM_WINDOWS || FIREBASE_PLATFORM_LINUX
namespace {

struct StubIcuConfig {
  int call_count = 0;
  int32_t last_len = 0;
  bool saw_region_call = false;
  bool saw_regionless_call = false;
  char first_region[8] = {};
  bool fail_when_region_set = false;
  int32_t status_to_set = 0;
  int32_t forced_return_size = -1;
  const char* ascii_result = nullptr;
  uint16_t raw_utf16_result[8] = {};
  int32_t raw_utf16_len = 0;
  bool fill_unterminated = false;
};

StubIcuConfig* g_stub_icu_config = nullptr;

int32_t FIREBASE_WINDOWS_ICU_CALL StubGetTimeZoneIDForWindowsID(
    const uint16_t* winid, int32_t len, const char* region, uint16_t* id,
    int32_t id_capacity, int32_t* status) {
  (void)winid;
  StubIcuConfig* cfg = g_stub_icu_config;
  ++cfg->call_count;
  cfg->last_len = len;
  if (region != nullptr) {
    if (!cfg->saw_region_call) {
      std::strncpy(cfg->first_region, region, sizeof(cfg->first_region) - 1);
    }
    cfg->saw_region_call = true;
    if (cfg->fail_when_region_set) {
      *status = 1;  // U_ILLEGAL_ARGUMENT_ERROR
      return 0;
    }
  } else {
    cfg->saw_regionless_call = true;
  }

  *status = cfg->status_to_set;
  if (cfg->fill_unterminated) {
    for (int32_t i = 0; i < id_capacity; ++i) {
      id[i] = static_cast<uint16_t>('A');
    }
    return cfg->forced_return_size >= 0 ? cfg->forced_return_size : id_capacity;
  }
  if (cfg->raw_utf16_len > 0) {
    for (int32_t i = 0; i < cfg->raw_utf16_len && i < id_capacity; ++i) {
      id[i] = cfg->raw_utf16_result[i];
    }
    if (cfg->raw_utf16_len < id_capacity) {
      id[cfg->raw_utf16_len] = 0;
    }
    return cfg->raw_utf16_len;
  }
  if (cfg->ascii_result != nullptr) {
    int32_t result_len = static_cast<int32_t>(std::strlen(cfg->ascii_result));
    for (int32_t i = 0; i < result_len && i < id_capacity; ++i) {
      id[i] = static_cast<uint16_t>(cfg->ascii_result[i]);
    }
    if (result_len < id_capacity) {
      id[result_len] = 0;
    }
    return cfg->forced_return_size >= 0 ? cfg->forced_return_size : result_len;
  }
  return cfg->forced_return_size >= 0 ? cfg->forced_return_size : 0;
}

const char* FIREBASE_WINDOWS_ICU_CALL StubErrorName(int32_t code) {
  return code == 0 ? "U_ZERO_ERROR" : "U_STUB_ERROR";
}

const char* FIREBASE_WINDOWS_ICU_CALL StubNullErrorName(int32_t code) {
  (void)code;
  return nullptr;
}

std::vector<uint16_t> AsciiToUtf16(const char* ascii) {
  std::vector<uint16_t> result;
  for (const char* p = ascii; *p != '\0'; ++p) {
    result.push_back(static_cast<uint16_t>(*p));
  }
  result.push_back(0);
  return result;
}

}  // namespace
#endif  // FIREBASE_PLATFORM_WINDOWS || FIREBASE_PLATFORM_LINUX

class LocaleTest : public ::testing::Test {};

TEST_F(LocaleTest, TestGetTimezone) {
  std::string tz = GetTimezone();
  LogInfo("GetTimezone() returned '%s'", tz.c_str());
  // There is not a set format for timezones, so we must assume success if it
  // was non-empty.
  EXPECT_NE(tz, "");
}

TEST_F(LocaleTest, TestGetLocale) {
  std::string loc = GetLocale();
  LogInfo("GetLocale() returned '%s'", loc.c_str());
  EXPECT_NE(loc, "");
  // Make sure this looks like a locale, e.g. has at least 5 characters and
  // contains an underscore.
  EXPECT_GE(loc.size(), 5);
  EXPECT_NE(loc.find('_'), std::string::npos);
}

#if FIREBASE_PLATFORM_WINDOWS

TEST_F(LocaleTest, TestTimeZoneNameInEnglish) {
  LANGID prev_lang = GetThreadUILanguage();

  SetThreadUILanguage(MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US));
  std::string timezone_english = GetTimezone();

  SetThreadUILanguage(MAKELANGID(LANG_GERMAN, SUBLANG_GERMAN));
  std::string timezone_german = GetTimezone();

  EXPECT_EQ(timezone_english, timezone_german);

  SetThreadUILanguage(prev_lang);
}

TEST_F(LocaleTest, TestWindowsDynamicIcuConversion) {
  HMODULE probe =
      LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (probe == nullptr) {
    // Windows Server 2016/2019 do not ship icu.dll; verify graceful fallback.
    const WindowsIcuApi& icu_api = GetWindowsIcuApi();
    EXPECT_EQ(icu_api.get_tz_id_for_windows_id, nullptr);
    const wchar_t kWindowsTz[] = L"Pacific Standard Time";
    EXPECT_EQ(ConvertWindowsTimezoneToIana(
                  reinterpret_cast<const uint16_t*>(kWindowsTz),
                  "Pacific Standard Time", "en_US", icu_api),
              std::nullopt);
    return;
  }
  FreeLibrary(probe);

  // When System32\icu.dll is present (Windows 10 1903+, Windows 11, Windows
  // Server 2022+), verify end-to-end dynamic loading and __cdecl conversion.
  const WindowsIcuApi& icu_api = GetWindowsIcuApi();
  ASSERT_NE(icu_api.get_tz_id_for_windows_id, nullptr);
  ASSERT_NE(icu_api.error_name, nullptr);

  const wchar_t kWindowsTz[] = L"Pacific Standard Time";
  std::optional<std::string> iana_tz = ConvertWindowsTimezoneToIana(
      reinterpret_cast<const uint16_t*>(kWindowsTz), "Pacific Standard Time",
      "en_US", icu_api);
  ASSERT_TRUE(iana_tz.has_value());
  EXPECT_EQ(*iana_tz, "America/Los_Angeles");
}

#endif  // FIREBASE_PLATFORM_WINDOWS

#if FIREBASE_PLATFORM_WINDOWS || FIREBASE_PLATFORM_LINUX

TEST_F(LocaleTest, TestConvertWindowsTimezoneNullIcuFunction) {
  std::vector<uint16_t> win_tz = AsciiToUtf16("Pacific Standard Time");
  WindowsIcuApi empty_api;
  EXPECT_EQ(ConvertWindowsTimezoneToIana(win_tz.data(), "Pacific Standard Time",
                                         "en_US", empty_api),
            std::nullopt);
}

TEST_F(LocaleTest, TestConvertWindowsTimezoneWithRegion) {
  StubIcuConfig cfg;
  cfg.ascii_result = "America/Los_Angeles";
  g_stub_icu_config = &cfg;

  WindowsIcuApi api{StubGetTimeZoneIDForWindowsID, StubErrorName};
  std::vector<uint16_t> win_tz = AsciiToUtf16("Pacific Standard Time");
  std::optional<std::string> result = ConvertWindowsTimezoneToIana(
      win_tz.data(), "Pacific Standard Time", "en_US", api);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, "America/Los_Angeles");
  EXPECT_EQ(cfg.call_count, 1);
  EXPECT_EQ(cfg.last_len, -1);
  EXPECT_TRUE(cfg.saw_region_call);
  EXPECT_FALSE(cfg.saw_regionless_call);
  EXPECT_STREQ(cfg.first_region, "US");
}

TEST_F(LocaleTest, TestConvertWindowsTimezoneShortLocaleSkipsRegion) {
  StubIcuConfig cfg;
  cfg.ascii_result = "America/Los_Angeles";
  g_stub_icu_config = &cfg;

  WindowsIcuApi api{StubGetTimeZoneIDForWindowsID, StubErrorName};
  std::vector<uint16_t> win_tz = AsciiToUtf16("Pacific Standard Time");
  std::optional<std::string> result = ConvertWindowsTimezoneToIana(
      win_tz.data(), "Pacific Standard Time", "en", api);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, "America/Los_Angeles");
  EXPECT_EQ(cfg.call_count, 1);
  EXPECT_FALSE(cfg.saw_region_call);
  EXPECT_TRUE(cfg.saw_regionless_call);
}

TEST_F(LocaleTest, TestConvertWindowsTimezoneRegionFallbackToRegionless) {
  StubIcuConfig cfg;
  cfg.fail_when_region_set = true;
  cfg.ascii_result = "America/Los_Angeles";
  g_stub_icu_config = &cfg;

  WindowsIcuApi api{StubGetTimeZoneIDForWindowsID, StubErrorName};
  std::vector<uint16_t> win_tz = AsciiToUtf16("Pacific Standard Time");
  std::optional<std::string> result = ConvertWindowsTimezoneToIana(
      win_tz.data(), "Pacific Standard Time", "en_US", api);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, "America/Los_Angeles");
  EXPECT_EQ(cfg.call_count, 2);
  EXPECT_TRUE(cfg.saw_region_call);
  EXPECT_TRUE(cfg.saw_regionless_call);
  EXPECT_STREQ(cfg.first_region, "US");
}

TEST_F(LocaleTest, TestConvertWindowsTimezoneNullErrorNameDoesNotCrash) {
  StubIcuConfig cfg;
  cfg.status_to_set = 1;  // U_ILLEGAL_ARGUMENT_ERROR
  g_stub_icu_config = &cfg;

  std::vector<uint16_t> win_tz = AsciiToUtf16("Unknown Time");

  WindowsIcuApi api_null_fn{StubGetTimeZoneIDForWindowsID, nullptr};
  EXPECT_EQ(ConvertWindowsTimezoneToIana(win_tz.data(), "Unknown Time", "en_US",
                                         api_null_fn),
            std::nullopt);

  WindowsIcuApi api_null_ret{StubGetTimeZoneIDForWindowsID, StubNullErrorName};
  EXPECT_EQ(ConvertWindowsTimezoneToIana(win_tz.data(), "Unknown Time", "en_US",
                                         api_null_ret),
            std::nullopt);
}

TEST_F(LocaleTest, TestConvertWindowsTimezoneRejectsUnterminatedAtCapacity) {
  StubIcuConfig cfg;
  cfg.status_to_set = -124;  // U_STRING_NOT_TERMINATED_WARNING (<= 0)
  cfg.fill_unterminated = true;
  g_stub_icu_config = &cfg;

  WindowsIcuApi api{StubGetTimeZoneIDForWindowsID, StubErrorName};
  std::vector<uint16_t> win_tz = AsciiToUtf16("Pacific Standard Time");
  EXPECT_EQ(ConvertWindowsTimezoneToIana(win_tz.data(), "Pacific Standard Time",
                                         "en_US", api),
            std::nullopt);
}

TEST_F(LocaleTest, TestConvertWindowsTimezoneRejectsBufferOverflowError) {
  StubIcuConfig cfg;
  cfg.status_to_set = 15;  // U_BUFFER_OVERFLOW_ERROR
  cfg.forced_return_size = 200;
  g_stub_icu_config = &cfg;

  WindowsIcuApi api{StubGetTimeZoneIDForWindowsID, StubErrorName};
  std::vector<uint16_t> win_tz = AsciiToUtf16("Pacific Standard Time");
  EXPECT_EQ(ConvertWindowsTimezoneToIana(win_tz.data(), "Pacific Standard Time",
                                         "en_US", api),
            std::nullopt);
}

TEST_F(LocaleTest, TestConvertWindowsTimezoneRejectsZeroSize) {
  StubIcuConfig cfg;
  cfg.status_to_set = 0;  // U_ZERO_ERROR
  cfg.forced_return_size = 0;
  g_stub_icu_config = &cfg;

  WindowsIcuApi api{StubGetTimeZoneIDForWindowsID, StubErrorName};
  std::vector<uint16_t> win_tz = AsciiToUtf16("Pacific Standard Time");
  EXPECT_EQ(ConvertWindowsTimezoneToIana(win_tz.data(), "Pacific Standard Time",
                                         "en_US", api),
            std::nullopt);
}

TEST_F(LocaleTest, TestConvertWindowsTimezoneAcceptsNonFatalWarning) {
  StubIcuConfig cfg;
  cfg.status_to_set = -128;  // U_USING_FALLBACK_WARNING (<= 0)
  cfg.ascii_result = "Europe/Warsaw";
  g_stub_icu_config = &cfg;

  WindowsIcuApi api{StubGetTimeZoneIDForWindowsID, StubErrorName};
  std::vector<uint16_t> win_tz = AsciiToUtf16("Central European Standard Time");
  std::optional<std::string> result = ConvertWindowsTimezoneToIana(
      win_tz.data(), "Central European Standard Time", "pl_PL", api);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(*result, "Europe/Warsaw");
}

TEST_F(LocaleTest, TestConvertWindowsTimezoneRejectsUnpairedSurrogate) {
  StubIcuConfig cfg;
  cfg.status_to_set = 0;
  cfg.raw_utf16_result[0] = 0xD800;  // Unpaired high surrogate.
  cfg.raw_utf16_len = 1;
  g_stub_icu_config = &cfg;

  WindowsIcuApi api{StubGetTimeZoneIDForWindowsID, StubErrorName};
  std::vector<uint16_t> win_tz = AsciiToUtf16("Pacific Standard Time");
  EXPECT_EQ(ConvertWindowsTimezoneToIana(win_tz.data(), "Pacific Standard Time",
                                         "en_US", api),
            std::nullopt);
}

#endif  // FIREBASE_PLATFORM_WINDOWS || FIREBASE_PLATFORM_LINUX

}  // namespace internal
}  // namespace firebase
