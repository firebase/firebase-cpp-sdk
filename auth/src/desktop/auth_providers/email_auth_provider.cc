/*
 * Copyright 2017 Google LLC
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

#include <cassert>
#include <optional>

#include "app/src/assert.h"
#include "auth/src/desktop/auth_providers/email_auth_credential.h"
#include "auth/src/desktop/credential_impl.h"
#include "auth/src/desktop/rpcs/error_codes.h"
#include "auth/src/email_link_util.h"
#include "auth/src/include/firebase/auth/credential.h"

namespace firebase {
namespace auth {

// static
Credential EmailAuthProvider::GetCredential(const char* const email,
                                            const char* const password) {
  FIREBASE_ASSERT_RETURN(Credential(), email && password);
  return Credential{
      new CredentialImpl{new EmailAuthCredential(email, password)}};
}

// static
Credential EmailAuthProvider::GetCredentialWithLink(
    const char* const email, const char* const email_link) {
  if (!email || email[0] == '\0') {
    Credential cred;
    cred.error_code_ = kAuthErrorMissingEmail;
    cred.error_message_ = GetAuthErrorMessage(kAuthErrorMissingEmail);
    return cred;
  }
  if (!email_link || !ParseEmailLinkOobCode(email_link).has_value()) {
    Credential cred;
    cred.error_code_ = kAuthErrorInvalidActionCode;
    cred.error_message_ = GetAuthErrorMessage(kAuthErrorInvalidActionCode);
    return cred;
  }
  return Credential{new CredentialImpl{
      EmailAuthCredential::FromEmailLink(email, email_link)}};
}

}  // namespace auth
}  // namespace firebase
