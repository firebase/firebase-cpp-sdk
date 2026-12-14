// Copyright 2017 Google LLC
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

#include "auth/src/desktop/authentication_result.h"

#include <vector>

#include "auth/src/desktop/auth_desktop.h"
#include "auth/src/desktop/auth_util.h"
#include "auth/src/desktop/user_view.h"

namespace firebase {
namespace auth {

void AuthenticationResult::SetAccountInfo(const GetAccountInfoResult& info) {
  user_account_info_ = info;
}

std::string AuthenticationResult::uid() const {
  // Use value from GetAccountInfoResponse, because VerifyCustomTokenResponse
  // doesn't contain local_id field (from which uid is taken), and in other
  // cases it doesn't matter from which response uid is taken (they're supposed
  // to be identical).
  return user_account_info_.IsValid() ? user_account_info_.user_impl_.uid
                                      : user_impl_.uid;
}

AuthResult AuthenticationResult::SetAsCurrentUser(
    AuthData* const auth_data) const {
  FIREBASE_ASSERT_RETURN(AuthResult(), auth_data);
  if (!IsValid()) {
    return AuthResult();
  }

  // Save the previous user state to be able to check whether listeners should
  // be notified later on.
  UserData previous_user;
  User* api_user_to_return = nullptr;
  {
    UserView::Writer writer =
        UserView::ResetUser(auth_data, user_impl_, &previous_user);
    if (user_account_info_.IsValid()) {
      user_account_info_.MergeToUser(writer);
    }
    api_user_to_return = &auth_data->current_user;
  }

  if (previous_user.uid != uid()) {
    NotifyAuthStateListeners(auth_data);
  }
  if (previous_user.id_token != id_token()) {
    NotifyIdTokenListeners(auth_data);
  }

  AuthResult result;
  if (api_user_to_return != nullptr) {
    result.user = *api_user_to_return;
  }
  result.additional_user_info = info_;
  return result;
}

void AuthenticationResult::SignOut(AuthData* const auth_data) {
  FIREBASE_ASSERT_RETURN_VOID(auth_data);

  // Save the previous user state to be able to check whether listeners should
  // be notified later on.
  UserData previous_user;
  UserView::ClearUser(auth_data, &previous_user);

  if (!previous_user.uid.empty()) {
    NotifyAuthStateListeners(auth_data);
  }
  if (!previous_user.id_token.empty()) {
    NotifyIdTokenListeners(auth_data);
  }
}

void AuthenticationResult::SignOutIfSessionMatches(
    AuthData* const auth_data, uint64_t expected_generation) {
  FIREBASE_ASSERT_RETURN_VOID(auth_data);
  UserData previous_user;
  bool cleared = false;
  {
    MutexLock lock(auth_data->future_impl.mutex());
    auto* auth_impl = static_cast<AuthImpl*>(auth_data->auth_impl);
    if (auth_impl &&
        auth_impl->user_session_generation == expected_generation &&
        auth_data->user_impl != nullptr) {
      UserView::ClearUser(auth_data, &previous_user);
      cleared = true;
    }
  }
  if (!cleared) {
    return;
  }
  MutexLock destructing_lock(auth_data->destructing_mutex);
  if (auth_data->destructing) {
    return;
  }
  if (!previous_user.uid.empty()) {
    NotifyAuthStateListeners(auth_data);
  }
  if (!previous_user.id_token.empty()) {
    NotifyIdTokenListeners(auth_data);
  }
}

}  // namespace auth
}  // namespace firebase
