// Copyright 2019 Google LLC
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

#include <utility>

#include "app/src/include/firebase/future.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/include/firebase/internal/platform.h"
#include "app/src/reference_counted_future_impl.h"
#include "auth/src/common.h"
#include "auth/src/desktop/auth_providers/gamecenter_auth_credential.h"
#include "auth/src/desktop/credential_impl.h"
#include "auth/src/include/firebase/auth/credential.h"
#include "auth/src/include/firebase/auth/types.h"

namespace firebase {
namespace auth {

// static
Credential InternalAuthResultProvider::CreateGameCenterCredential(
    GameCenterAssertion assertion) {
  return Credential{
      new CredentialImpl{new GameCenterAuthCredential(std::move(assertion))}};
}

// static
Future<Credential> GameCenterAuthProvider::GetCredentialLastResult() {
  ReferenceCountedFutureImpl* future_api = GetCredentialFutureImpl();
  MutexLock lock(future_api->mutex());
  return static_cast<const Future<Credential>&>(
      future_api->LastResult(kCredentialFn_GameCenterGetCredential));
}

#if !FIREBASE_PLATFORM_OSX

// static
Future<Credential> GameCenterAuthProvider::GetCredential() {
  ReferenceCountedFutureImpl* future_api = GetCredentialFutureImpl();
  const SafeFutureHandle<Credential> handle =
      future_api->SafeAlloc<Credential>(kCredentialFn_GameCenterGetCredential);
  Future<Credential> future = MakeFuture(future_api, handle);
  future_api->Complete(handle, kAuthErrorUnimplemented,
                       "GameCenter is not supported on this platform.");
  return future;
}

// static
bool GameCenterAuthProvider::IsPlayerAuthenticated() { return false; }

#endif  // !FIREBASE_PLATFORM_OSX

}  // namespace auth
}  // namespace firebase
