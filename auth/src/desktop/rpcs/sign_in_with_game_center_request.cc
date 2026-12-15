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

#include "auth/src/desktop/rpcs/sign_in_with_game_center_request.h"

#include <string>

#include "app/src/assert.h"
#include "app/src/include/firebase/app.h"

namespace firebase {
namespace auth {

SignInWithGameCenterRequest::SignInWithGameCenterRequest(
    ::firebase::App& app, const char* const api_key,
    const GameCenterAssertion& assertion)
    : AuthRequest(app, request_resource_data, /*deliver_heartbeat=*/true) {
  FIREBASE_ASSERT_RETURN_VOID(api_key);

  const char api_host[] = "signInWithGameCenter?key=";
  std::string url = GetUrl();
  url.append(api_host);
  url.append(api_key);
  set_url(url.c_str());

  const std::string bundle_id = !assertion.bundle_id.empty()
                                    ? assertion.bundle_id
                                    : std::string(app.options().package_name());
  if (!bundle_id.empty()) {
    add_header("X-Ios-Bundle-Identifier", bundle_id.c_str());
  }

  // Do NOT set application_data_->returnSecureToken = true.
  // Identity Toolkit signInWithGameCenter rejects unknown returnSecureToken
  // fields and returns idToken, refreshToken, and expiresIn unconditionally.
  application_data_->teamPlayerId = assertion.team_player_id;
  application_data_->gamePlayerId = assertion.game_player_id;
  application_data_->publicKeyUrl = assertion.public_key_url;
  application_data_->signature = assertion.signature;
  application_data_->salt = assertion.salt;
  application_data_->timestamp = assertion.timestamp;
  if (!assertion.display_name.empty()) {
    application_data_->displayName = assertion.display_name;
  }
  UpdatePostFields();
}

}  // namespace auth
}  // namespace firebase
