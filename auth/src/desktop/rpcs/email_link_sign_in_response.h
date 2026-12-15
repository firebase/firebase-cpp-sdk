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

#ifndef FIREBASE_AUTH_SRC_DESKTOP_RPCS_EMAIL_LINK_SIGN_IN_RESPONSE_H_
#define FIREBASE_AUTH_SRC_DESKTOP_RPCS_EMAIL_LINK_SIGN_IN_RESPONSE_H_

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <string>

#include "auth/src/desktop/rpcs/auth_response.h"
#include "auth/src/desktop/visual_studio_compatibility.h"

namespace firebase {
namespace auth {

class EmailLinkSignInResponse : public AuthResponse {
 public:
  DEFAULT_AND_MOVE_CTRS_NO_CLASS_MEMBERS(EmailLinkSignInResponse, AuthResponse)

  std::string local_id() const { return application_data_->localId; }

  std::string email() const { return application_data_->email; }

  std::string id_token() const { return application_data_->idToken; }

  std::string refresh_token() const { return application_data_->refreshToken; }

  bool is_new_user() const { return application_data_->isNewUser; }

  // Parses expiresIn without throwing so builds under -fno-exceptions stay
  // safe.
  int expires_in() const {
    const std::string& raw = application_data_->expiresIn;
    if (raw.empty()) {
      return 0;
    }
    const char* str = raw.c_str();
    char* endptr = nullptr;
    errno = 0;
    const long val = std::strtol(str, &endptr, 10);
    if (errno == 0 && endptr != str && *endptr == '\0' && val >= 0 &&
        val <= INT_MAX) {
      return static_cast<int>(val);
    }
    return 0;
  }
};

}  // namespace auth
}  // namespace firebase

#endif  // FIREBASE_AUTH_SRC_DESKTOP_RPCS_EMAIL_LINK_SIGN_IN_RESPONSE_H_
