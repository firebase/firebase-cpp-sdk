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

package com.google.firebase.auth;

/** Fake EmailAuthProvider */
public final class EmailAuthProvider {
  public static AuthCredential getCredential(String email, String password) {
    return new AuthCredential("password");
  }

  public static AuthCredential getCredentialWithLink(String email, String emailLink) {
    if (email == null || email.isEmpty()) {
      throw new IllegalArgumentException("Email must not be empty.");
    }
    if (!FirebaseAuth.isValidSignInEmailLink(emailLink)) {
      throw new IllegalArgumentException("Invalid email sign-in link.");
    }
    return new AuthCredential("password");
  }
}
