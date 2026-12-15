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

#ifndef FIREBASE_AUTH_SRC_EMAIL_LINK_UTIL_H_
#define FIREBASE_AUTH_SRC_EMAIL_LINK_UTIL_H_

#include <optional>
#include <string>
#include <string_view>

namespace firebase {
namespace auth {

struct ParsedEmailLink {
  std::string oob_code;
  std::string api_key;
};

// Parses and validates a Firebase email sign-in link.
// Returns the percent-decoded oobCode and apiKey if the link is valid, or
// std::nullopt otherwise.
std::optional<ParsedEmailLink> ParseEmailLink(std::string_view email_link);

// Extracts only the percent-decoded oobCode from a valid email sign-in link.
std::optional<std::string> ParseEmailLinkOobCode(std::string_view email_link);

// Builds a canonical flat Firebase email sign-in URL
// ("https://localhost/__/auth/action?mode=signIn&oobCode=...&apiKey=...")
// with RFC 3986 percent-encoding applied to oob_code and api_key.
std::string BuildNormalizedEmailLink(const ParsedEmailLink& parsed);

// Returns true if url is a non-empty absolute URL with a valid ASCII scheme
// and a non-empty host (and no whitespace or ASCII control characters).
bool IsValidContinueUrl(std::string_view url);

}  // namespace auth
}  // namespace firebase

#endif  // FIREBASE_AUTH_SRC_EMAIL_LINK_UTIL_H_
