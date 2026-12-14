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

#import <Foundation/Foundation.h>

#include "app/src/util_ios.h"
#include "auth/src/include/firebase/auth/credential.h"
#include "gtest/gtest.h"

@class FIRAuthCredential;

@protocol OAuthCredentialInspectable
@property(nonatomic, readonly, copy, nullable) NSString* IDToken;
@property(nonatomic, readonly, copy, nullable) NSString* accessToken;
@end

namespace firebase {
namespace auth {
namespace {

class CredentialAccessor : public Credential {
 public:
  explicit CredentialAccessor(const Credential& credential) : Credential(credential) {}

  FIRAuthCredential* _Nullable objc_credential() const {
    if (impl_ == nullptr) return nil;
    return static_cast<util::ObjCPointer<FIRAuthCredential>*>(impl_)->get();
  }
};

void ExpectOAuthCredentialTokens(const Credential& credential, const char* expected_provider,
                                 const char* expected_id_token, const char* expected_access_token) {
  EXPECT_TRUE(credential.is_valid());
  EXPECT_EQ(expected_provider, credential.provider());

  CredentialAccessor accessor(credential);
  id objc_credential = accessor.objc_credential();
  ASSERT_TRUE(objc_credential != nil);
  ASSERT_TRUE([objc_credential respondsToSelector:@selector(IDToken)]);
  ASSERT_TRUE([objc_credential respondsToSelector:@selector(accessToken)]);

  id<OAuthCredentialInspectable> oauth_credential = objc_credential;
  NSString* id_token = oauth_credential.IDToken;
  if (expected_id_token == nullptr) {
    EXPECT_TRUE(id_token == nil) << "Expected nil IDToken, got: "
                                 << util::StringFromNSString(id_token);
  } else {
    ASSERT_TRUE(id_token != nil);
    EXPECT_EQ(expected_id_token, util::StringFromNSString(id_token));
  }

  NSString* access_token = oauth_credential.accessToken;
  if (expected_access_token == nullptr) {
    EXPECT_TRUE(access_token == nil)
        << "Expected nil accessToken, got: " << util::StringFromNSString(access_token);
  } else {
    ASSERT_TRUE(access_token != nil);
    EXPECT_EQ(expected_access_token, util::StringFromNSString(access_token));
  }
}

TEST(CredentialIosTest, TestOAuthProviderPreservesAccessToken) {
  Credential credential = OAuthProvider::GetCredential("u.test", "id", "acc");
  ExpectOAuthCredentialTokens(credential, "u.test", "id", "acc");
}

TEST(CredentialIosTest, TestOAuthProviderOmitsEmptyAccessToken) {
  Credential credential = OAuthProvider::GetCredential("u.test", "id", "");
  ExpectOAuthCredentialTokens(credential, "u.test", "id", nullptr);
}

TEST(CredentialIosTest, TestOAuthProviderWithRawNoncePreservesAccessToken) {
  Credential credential = OAuthProvider::GetCredential("u.test", "id", "nonce", "acc");
  ExpectOAuthCredentialTokens(credential, "u.test", "id", "acc");
}

TEST(CredentialIosTest, TestOAuthProviderWithRawNonceAndNullAccessTokenOmitsAccessToken) {
  Credential credential = OAuthProvider::GetCredential("apple.com", "id", "nonce", nullptr);
  ExpectOAuthCredentialTokens(credential, "apple.com", "id", nullptr);
}

TEST(CredentialIosTest, TestOAuthProviderWithRawNonceAndEmptyAccessTokenOmitsAccessToken) {
  Credential credential = OAuthProvider::GetCredential("apple.com", "id", "nonce", "");
  ExpectOAuthCredentialTokens(credential, "apple.com", "id", nullptr);
}

}  // namespace
}  // namespace auth
}  // namespace firebase
