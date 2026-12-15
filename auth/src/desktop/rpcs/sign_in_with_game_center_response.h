// Copyright 2026 Google LLC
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

#ifndef FIREBASE_AUTH_SRC_DESKTOP_RPCS_SIGN_IN_WITH_GAME_CENTER_RESPONSE_H_
#define FIREBASE_AUTH_SRC_DESKTOP_RPCS_SIGN_IN_WITH_GAME_CENTER_RESPONSE_H_

#include <charconv>
#include <string>
#include <system_error>

#include "auth/src/desktop/rpcs/auth_response.h"
#include "auth/src/desktop/visual_studio_compatibility.h"

namespace firebase {
namespace auth {

class SignInWithGameCenterResponse : public AuthResponse {
 public:
  DEFAULT_AND_MOVE_CTRS_NO_CLASS_MEMBERS(SignInWithGameCenterResponse,
                                         AuthResponse)

  std::string local_id() const { return application_data_->localId; }

  std::string id_token() const { return application_data_->idToken; }

  std::string refresh_token() const { return application_data_->refreshToken; }

  // The number of seconds until the ID token expires.
  int expires_in() const {
    const std::string& raw = application_data_->expiresIn;
    if (raw.empty()) {
      return 0;
    }
    int value = 0;
    const char* const begin = raw.data();
    const char* const end = begin + raw.size();
    const auto result = std::from_chars(begin, end, value);
    if (result.ec != std::errc() || result.ptr != end || value < 0) {
      return 0;
    }
    return value;
  }

  bool is_new_user() const { return application_data_->isNewUser; }

  std::string display_name() const { return application_data_->displayName; }

  std::string player_id() const { return application_data_->playerId; }

  std::string team_player_id() const { return application_data_->teamPlayerId; }

  std::string game_player_id() const { return application_data_->gamePlayerId; }
};

}  // namespace auth
}  // namespace firebase

#endif  // FIREBASE_AUTH_SRC_DESKTOP_RPCS_SIGN_IN_WITH_GAME_CENTER_RESPONSE_H_
