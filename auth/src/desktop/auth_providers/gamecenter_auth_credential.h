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

#ifndef FIREBASE_AUTH_SRC_DESKTOP_AUTH_PROVIDERS_GAMECENTER_AUTH_CREDENTIAL_H_
#define FIREBASE_AUTH_SRC_DESKTOP_AUTH_PROVIDERS_GAMECENTER_AUTH_CREDENTIAL_H_

#include <cstdint>
#include <limits>
#include <string>
#include <utility>

#include "auth/src/desktop/auth_constants.h"
#include "auth/src/desktop/auth_credential.h"
#include "auth/src/include/firebase/auth/credential.h"

namespace firebase {
namespace auth {

struct GameCenterAssertion {
  std::string team_player_id;
  std::string game_player_id;
  std::string public_key_url;
  std::string signature;   // Unpadded Base64URL
  std::string salt;        // Unpadded Base64URL
  uint64_t timestamp = 0;  // Milliseconds since Unix epoch
  std::string display_name;
  std::string bundle_id;  // Captured from NSBundle on macOS (optional)
};

class GameCenterAuthCredential : public AuthCredential {
 public:
  explicit GameCenterAuthCredential(GameCenterAssertion assertion)
      : assertion_(std::move(assertion)) {}

  std::string GetProvider() const override { return kGameCenterAuthProviderId; }

  const GameCenterAuthCredential* AsGameCenterCredential() const override {
    return this;
  }

  const GameCenterAssertion& assertion() const { return assertion_; }

  bool IsValid() const {
    return !assertion_.team_player_id.empty() &&
           !assertion_.game_player_id.empty() &&
           !assertion_.public_key_url.empty() &&
           !assertion_.signature.empty() && !assertion_.salt.empty() &&
           assertion_.timestamp > 0 &&
           assertion_.timestamp <=
               static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  }

 private:
  GameCenterAssertion assertion_;
};

class InternalAuthResultProvider {
 public:
  static Credential CreateGameCenterCredential(GameCenterAssertion assertion);
};

}  // namespace auth
}  // namespace firebase

#endif  // FIREBASE_AUTH_SRC_DESKTOP_AUTH_PROVIDERS_GAMECENTER_AUTH_CREDENTIAL_H_
