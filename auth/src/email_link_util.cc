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

#include "auth/src/email_link_util.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace firebase {
namespace auth {

namespace {

constexpr int kMaxUnwrapHops = 2;

int HexDigitValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'A' && c <= 'F') {
    return 10 + (c - 'A');
  }
  if (c >= 'a' && c <= 'f') {
    return 10 + (c - 'a');
  }
  return -1;
}

bool IsAsciiAlpha(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool IsAsciiDigit(char c) { return c >= '0' && c <= '9'; }

bool IsRfc3986Unreserved(unsigned char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~';
}

// Validates RFC 3629 UTF-8 without allocating, rejecting overlong encodings,
// UTF-16 surrogates (U+D800..U+DFFF), code points > U+10FFFF, and truncated
// multi-byte sequences.
bool IsValidUtf8(std::string_view input) {
  const size_t size = input.size();
  size_t i = 0;
  while (i < size) {
    const unsigned char b0 = static_cast<unsigned char>(input[i]);
    if (b0 <= 0x7F) {
      ++i;
    } else if (b0 >= 0xC2 && b0 <= 0xDF) {
      if (i + 1 >= size) return false;
      const unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
      if (b1 < 0x80 || b1 > 0xBF) return false;
      i += 2;
    } else if (b0 == 0xE0) {
      if (i + 2 >= size) return false;
      const unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
      const unsigned char b2 = static_cast<unsigned char>(input[i + 2]);
      if (b1 < 0xA0 || b1 > 0xBF || b2 < 0x80 || b2 > 0xBF) return false;
      i += 3;
    } else if ((b0 >= 0xE1 && b0 <= 0xEC) || (b0 >= 0xEE && b0 <= 0xEF)) {
      if (i + 2 >= size) return false;
      const unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
      const unsigned char b2 = static_cast<unsigned char>(input[i + 2]);
      if (b1 < 0x80 || b1 > 0xBF || b2 < 0x80 || b2 > 0xBF) return false;
      i += 3;
    } else if (b0 == 0xED) {
      if (i + 2 >= size) return false;
      const unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
      const unsigned char b2 = static_cast<unsigned char>(input[i + 2]);
      if (b1 < 0x80 || b1 > 0x9F || b2 < 0x80 || b2 > 0xBF) return false;
      i += 3;
    } else if (b0 == 0xF0) {
      if (i + 3 >= size) return false;
      const unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
      const unsigned char b2 = static_cast<unsigned char>(input[i + 2]);
      const unsigned char b3 = static_cast<unsigned char>(input[i + 3]);
      if (b1 < 0x90 || b1 > 0xBF || b2 < 0x80 || b2 > 0xBF || b3 < 0x80 ||
          b3 > 0xBF) {
        return false;
      }
      i += 4;
    } else if (b0 >= 0xF1 && b0 <= 0xF3) {
      if (i + 3 >= size) return false;
      const unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
      const unsigned char b2 = static_cast<unsigned char>(input[i + 2]);
      const unsigned char b3 = static_cast<unsigned char>(input[i + 3]);
      if (b1 < 0x80 || b1 > 0xBF || b2 < 0x80 || b2 > 0xBF || b3 < 0x80 ||
          b3 > 0xBF) {
        return false;
      }
      i += 4;
    } else if (b0 == 0xF4) {
      if (i + 3 >= size) return false;
      const unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
      const unsigned char b2 = static_cast<unsigned char>(input[i + 2]);
      const unsigned char b3 = static_cast<unsigned char>(input[i + 3]);
      if (b1 < 0x80 || b1 > 0x8F || b2 < 0x80 || b2 > 0xBF || b3 < 0x80 ||
          b3 > 0xBF) {
        return false;
      }
      i += 4;
    } else {
      return false;
    }
  }
  return true;
}

// Strict percent-decoding: preserves '+' literally, rejects incomplete or
// non-hex '%' escapes, rejects embedded NUL bytes ('%00' or literal '\0'), and
// rejects decoded byte sequences that are not valid UTF-8.
std::optional<std::string> StrictPercentDecode(std::string_view input) {
  std::string output;
  output.reserve(input.size());
  for (size_t i = 0; i < input.size(); ++i) {
    const char c = input[i];
    if (c == '\0') {
      return std::nullopt;
    }
    if (c == '%') {
      if (i + 2 >= input.size()) {
        return std::nullopt;
      }
      const int hi = HexDigitValue(input[i + 1]);
      const int lo = HexDigitValue(input[i + 2]);
      if (hi < 0 || lo < 0) {
        return std::nullopt;
      }
      const unsigned char byte = static_cast<unsigned char>((hi << 4) | lo);
      if (byte == 0) {
        return std::nullopt;
      }
      output.push_back(static_cast<char>(byte));
      i += 2;
    } else {
      output.push_back(c);
    }
  }
  if (!IsValidUtf8(output)) {
    return std::nullopt;
  }
  return output;
}

std::string PercentEncodeRfc3986(std::string_view input) {
  static constexpr char kHexDigits[] = "0123456789ABCDEF";
  std::string output;
  output.reserve(input.size());
  for (const char ch : input) {
    const unsigned char byte = static_cast<unsigned char>(ch);
    if (IsRfc3986Unreserved(byte)) {
      output.push_back(ch);
    } else {
      output.push_back('%');
      output.push_back(kHexDigits[(byte >> 4) & 0x0F]);
      output.push_back(kHexDigits[byte & 0x0F]);
    }
  }
  return output;
}

}  // namespace

std::optional<ParsedEmailLink> ParseEmailLink(std::string_view email_link) {
  if (email_link.empty()) {
    return std::nullopt;
  }

  std::string storage;
  std::string_view active = email_link;

  for (int hop = 0; hop <= kMaxUnwrapHops; ++hop) {
    const size_t hash_pos = active.find('#');
    if (hash_pos != std::string_view::npos) {
      active = active.substr(0, hash_pos);
    }

    const size_t query_pos = active.find('?');
    if (query_pos == std::string_view::npos) {
      return std::nullopt;
    }

    std::string_view query = active.substr(query_pos + 1);
    std::optional<std::string> mode;
    std::optional<std::string> oob_code;
    std::optional<std::string> api_key;
    std::optional<std::string> deep_link_id;
    std::optional<std::string> link;

    size_t pos = 0;
    while (pos < query.size()) {
      const size_t amp_pos = query.find('&', pos);
      const std::string_view segment = (amp_pos == std::string_view::npos)
                                           ? query.substr(pos)
                                           : query.substr(pos, amp_pos - pos);
      pos = (amp_pos == std::string_view::npos) ? query.size() : amp_pos + 1;
      if (segment.empty()) {
        continue;
      }

      const size_t eq_pos = segment.find('=');
      const std::string_view raw_key = (eq_pos == std::string_view::npos)
                                           ? segment
                                           : segment.substr(0, eq_pos);
      const std::string_view raw_val = (eq_pos == std::string_view::npos)
                                           ? std::string_view()
                                           : segment.substr(eq_pos + 1);

      std::optional<std::string> decoded_key = StrictPercentDecode(raw_key);
      if (!decoded_key.has_value()) {
        return std::nullopt;
      }
      std::optional<std::string> decoded_val = StrictPercentDecode(raw_val);
      if (!decoded_val.has_value()) {
        return std::nullopt;
      }

      // First-wins duplicate query-key precedence.
      if (*decoded_key == "mode") {
        if (!mode.has_value()) {
          mode = std::move(*decoded_val);
        }
      } else if (*decoded_key == "oobCode") {
        if (!oob_code.has_value()) {
          oob_code = std::move(*decoded_val);
        }
      } else if (*decoded_key == "apiKey") {
        if (!api_key.has_value()) {
          api_key = std::move(*decoded_val);
        }
      } else if (*decoded_key == "deep_link_id") {
        if (!deep_link_id.has_value()) {
          deep_link_id = std::move(*decoded_val);
        }
      } else if (*decoded_key == "link") {
        if (!link.has_value()) {
          link = std::move(*decoded_val);
        }
      }
    }

    if (mode.has_value() && *mode == "signIn" && oob_code.has_value() &&
        !oob_code->empty() && api_key.has_value() && !api_key->empty()) {
      return ParsedEmailLink{std::move(*oob_code), std::move(*api_key)};
    }

    if (hop == kMaxUnwrapHops) {
      return std::nullopt;
    }

    if (deep_link_id.has_value() && !deep_link_id->empty()) {
      storage = std::move(*deep_link_id);
      active = storage;
    } else if (link.has_value() && !link->empty()) {
      storage = std::move(*link);
      active = storage;
    } else {
      return std::nullopt;
    }
  }

  return std::nullopt;
}

std::optional<std::string> ParseEmailLinkOobCode(std::string_view email_link) {
  std::optional<ParsedEmailLink> parsed = ParseEmailLink(email_link);
  if (!parsed.has_value()) {
    return std::nullopt;
  }
  return std::move(parsed->oob_code);
}

std::string BuildNormalizedEmailLink(const ParsedEmailLink& parsed) {
  std::string normalized =
      "https://localhost/__/auth/action?mode=signIn&oobCode=";
  normalized.append(PercentEncodeRfc3986(parsed.oob_code));
  normalized.append("&apiKey=");
  normalized.append(PercentEncodeRfc3986(parsed.api_key));
  return normalized;
}

bool IsValidContinueUrl(std::string_view url) {
  if (url.empty()) {
    return false;
  }

  for (const char ch : url) {
    const unsigned char byte = static_cast<unsigned char>(ch);
    if (byte <= 0x20 || byte == 0x7F) {
      return false;
    }
  }
  if (!IsValidUtf8(url)) {
    return false;
  }

  const size_t scheme_end = url.find("://");
  if (scheme_end == std::string_view::npos || scheme_end == 0) {
    return false;
  }

  if (!IsAsciiAlpha(url[0])) {
    return false;
  }
  for (size_t i = 1; i < scheme_end; ++i) {
    const char c = url[i];
    if (!IsAsciiAlpha(c) && !IsAsciiDigit(c) && c != '+' && c != '-' &&
        c != '.') {
      return false;
    }
  }

  const size_t authority_start = scheme_end + 3;
  const size_t authority_end = url.find_first_of("/?#", authority_start);
  const std::string_view authority =
      (authority_end == std::string_view::npos)
          ? url.substr(authority_start)
          : url.substr(authority_start, authority_end - authority_start);
  if (authority.empty()) {
    return false;
  }

  // Strip optional userinfo ("user@host").
  const size_t at_pos = authority.rfind('@');
  const std::string_view hostport = (at_pos == std::string_view::npos)
                                        ? authority
                                        : authority.substr(at_pos + 1);
  if (hostport.empty()) {
    return false;
  }

  if (hostport[0] == '[') {
    const size_t close_bracket = hostport.find(']');
    if (close_bracket == std::string_view::npos || close_bracket <= 1) {
      return false;
    }
    return true;
  }

  const size_t colon_pos = hostport.find(':');
  const std::string_view host = (colon_pos == std::string_view::npos)
                                    ? hostport
                                    : hostport.substr(0, colon_pos);
  return !host.empty();
}

}  // namespace auth
}  // namespace firebase
