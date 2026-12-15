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

#ifndef FIREBASE_AUTH_SRC_DESKTOP_AUTH_PROVIDERS_EMAIL_AUTH_CREDENTIAL_H_
#define FIREBASE_AUTH_SRC_DESKTOP_AUTH_PROVIDERS_EMAIL_AUTH_CREDENTIAL_H_

#include <string>

#include "auth/src/desktop/auth_constants.h"
#include "auth/src/desktop/auth_credential.h"

namespace firebase {
namespace auth {

class EmailAuthProvider;

class EmailAuthCredential : public AuthCredential {
 public:
  std::string GetProvider() const override {
    return kEmailPasswordAuthProviderId;
  }

  std::string GetEmail() const { return email_; }
  std::string GetPassword() const { return password_; }
  bool IsEmailLink() const { return type_ == Type::kEmailLink; }
  const std::string& GetEmailLink() const { return email_link_; }

 private:
  enum class Type { kPassword, kEmailLink };

  EmailAuthCredential(const std::string& email, const std::string& password)
      : type_(Type::kPassword), email_(email), password_(password) {}

  EmailAuthCredential(Type type, const std::string& email,
                      const std::string& email_link)
      : type_(type), email_(email), email_link_(email_link) {}

  // Returns a heap-allocated credential owned by CredentialImpl.
  static EmailAuthCredential* FromEmailLink(const std::string& email,
                                            const std::string& email_link) {
    return new EmailAuthCredential(Type::kEmailLink, email, email_link);
  }

  const Type type_;
  const std::string email_;
  const std::string password_;
  const std::string email_link_;

  friend class EmailAuthProvider;
};

}  // namespace auth
}  // namespace firebase

#endif  // FIREBASE_AUTH_SRC_DESKTOP_AUTH_PROVIDERS_EMAIL_AUTH_CREDENTIAL_H_
