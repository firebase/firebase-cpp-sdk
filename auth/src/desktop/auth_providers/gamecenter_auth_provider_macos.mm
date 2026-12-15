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

#include "app/src/include/firebase/internal/platform.h"

#if !FIREBASE_PLATFORM_OSX
#error "gamecenter_auth_provider_macos.mm must only be compiled on macOS."
#endif

#import <Foundation/Foundation.h>
#include <objc/message.h>
#include <objc/runtime.h>

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include "app/src/base64.h"
#include "app/src/include/firebase/future.h"
#include "app/src/reference_counted_future_impl.h"
#include "auth/src/common.h"
#include "auth/src/desktop/auth_providers/gamecenter_auth_credential.h"
#include "auth/src/include/firebase/auth/credential.h"
#include "auth/src/include/firebase/auth/types.h"

namespace firebase {
namespace auth {
namespace {

// Typed objc_msgSend function pointer aliases for arm64 and x86_64 ABI safety.
using LocalPlayerFn = id (*)(Class, SEL);
using BoolGetterFn = BOOL (*)(id, SEL);
using StringGetterFn = NSString* (*)(id, SEL);
using FetchItemsCompletionBlock = void (^)(NSURL* public_key_url, NSData* signature, NSData* salt,
                                           uint64_t timestamp, NSError* error);
using FetchItemsFn = void (*)(id, SEL, FetchItemsCompletionBlock);

// Numeric GKErrorCode constants from <GameKit/GKError.h> so this translation
// unit never imports <GameKit/GameKit.h> or links GameKit.framework.
constexpr NSInteger kGKErrorCancelled = 2;
constexpr NSInteger kGKErrorCommunicationsFailure = 3;
constexpr NSInteger kGKErrorInvalidCredentials = 5;
constexpr NSInteger kGKErrorNotAuthenticated = 6;
constexpr NSInteger kGKErrorConnectionTimeout = 33;

std::string SafeNSStringToStdString(NSString* str) {
  if (str == nil) {
    return std::string();
  }
  const char* utf8 = [str UTF8String];
  return utf8 != nullptr ? std::string(utf8) : std::string();
}

std::string SafeNSDataToBase64Url(NSData* data) {
  if (data == nil) {
    return std::string();
  }
  const NSUInteger length = [data length];
  const void* bytes = [data bytes];
  if (length == 0 || bytes == nullptr) {
    return std::string();
  }
  const std::string raw(static_cast<const char*>(bytes), static_cast<size_t>(length));
  std::string encoded;
  if (!firebase::internal::Base64EncodeUrlSafe(raw, &encoded)) {
    return std::string();
  }
  return encoded;
}

std::string ReadOptionalStringProperty(id obj, SEL selector) {
  if (obj == nil || ![obj respondsToSelector:selector]) {
    return std::string();
  }
  NSString* value = reinterpret_cast<StringGetterFn>(objc_msgSend)(obj, selector);
  return SafeNSStringToStdString(value);
}

AuthError MapGameKitError(NSError* error) {
  if (error == nil) {
    return kAuthErrorNone;
  }
  NSString* domain = [error domain];
  if (domain != nil && [domain isEqualToString:@"GKErrorDomain"]) {
    switch ([error code]) {
      case kGKErrorCancelled:
        return kAuthErrorCancelled;
      case kGKErrorCommunicationsFailure:
      case kGKErrorConnectionTimeout:
        return kAuthErrorNetworkRequestFailed;
      case kGKErrorInvalidCredentials:
      case kGKErrorNotAuthenticated:
        return kAuthErrorInvalidCredential;
      default:
        return kAuthErrorFailure;
    }
  }
  if (domain != nil && NSURLErrorDomain != nil && [domain isEqualToString:NSURLErrorDomain]) {
    return kAuthErrorNetworkRequestFailed;
  }
  return kAuthErrorFailure;
}

}  // namespace

// static
bool GameCenterAuthProvider::IsPlayerAuthenticated() {
  @autoreleasepool {
    Class gk_class = NSClassFromString(@"GKLocalPlayer");
    if (gk_class == Nil || ![gk_class respondsToSelector:@selector(localPlayer)]) {
      return false;
    }
    id local_player =
        reinterpret_cast<LocalPlayerFn>(objc_msgSend)(gk_class, @selector(localPlayer));
    if (local_player == nil || ![local_player respondsToSelector:@selector(isAuthenticated)]) {
      return false;
    }
    const BOOL authenticated =
        reinterpret_cast<BoolGetterFn>(objc_msgSend)(local_player, @selector(isAuthenticated));
    return authenticated == YES;
  }
}

// static
Future<Credential> GameCenterAuthProvider::GetCredential() {
  @autoreleasepool {
    ReferenceCountedFutureImpl* future_api = GetCredentialFutureImpl();
    const SafeFutureHandle<Credential> handle =
        future_api->SafeAlloc<Credential>(kCredentialFn_GameCenterGetCredential);
    Future<Credential> future = MakeFuture(future_api, handle);

    Class gk_class = NSClassFromString(@"GKLocalPlayer");
    if (gk_class == Nil || ![gk_class respondsToSelector:@selector(localPlayer)]) {
      future_api->Complete(handle, kAuthErrorInvalidCredential,
                           "GameCenter authentication is unavailable: GameKit framework is not "
                           "linked or loaded.");
      return future;
    }

    id local_player =
        reinterpret_cast<LocalPlayerFn>(objc_msgSend)(gk_class, @selector(localPlayer));
    if (local_player == nil || ![local_player respondsToSelector:@selector(isAuthenticated)]) {
      future_api->Complete(handle, kAuthErrorInvalidCredential,
                           "Local Game Center player is not authenticated.");
      return future;
    }

    const BOOL authenticated =
        reinterpret_cast<BoolGetterFn>(objc_msgSend)(local_player, @selector(isAuthenticated));
    if (authenticated != YES) {
      future_api->Complete(handle, kAuthErrorInvalidCredential,
                           "Local Game Center player is not authenticated.");
      return future;
    }

    SEL fetch_selector = @selector(fetchItemsForIdentityVerificationSignature:);
    if (![local_player respondsToSelector:fetch_selector]) {
      future_api->Complete(handle, kAuthErrorApiNotAvailable,
                           "Game Center identity verification requires macOS 10.15.5 or later.");
      return future;
    }

    // Copy player metadata and bundle ID into C++ strings synchronously so zero
    // Objective-C objects are captured across the MRC block boundary.
    const std::string team_player_id =
        ReadOptionalStringProperty(local_player, @selector(teamPlayerID));
    const std::string game_player_id =
        ReadOptionalStringProperty(local_player, @selector(gamePlayerID));
    const std::string display_name =
        ReadOptionalStringProperty(local_player, @selector(displayName));
    const std::string bundle_id = SafeNSStringToStdString([[NSBundle mainBundle] bundleIdentifier]);

    // Capture only the plain handle ID (never an attached SafeFutureHandle)
    // and an at-most-once atomic guard so duplicate XPC callbacks or Auth
    // teardown cannot race or assert.
    const FutureHandleId handle_id = handle.get().id();
    auto completed = std::make_shared<std::atomic<bool>>(false);

    FetchItemsCompletionBlock completion = ^(NSURL* public_key_url, NSData* signature, NSData* salt,
                                             uint64_t timestamp, NSError* error) {
      if (completed->exchange(true)) {
        return;
      }
      @autoreleasepool {
        ReferenceCountedFutureImpl* api = GetCredentialFutureImpl();
        const SafeFutureHandle<Credential> completion_handle{FutureHandle(handle_id)};

        if (error != nil) {
          std::string message = SafeNSStringToStdString([error localizedDescription]);
          if (message.empty()) {
            message = "Failed to fetch Game Center identity verification signature.";
          }
          api->Complete(completion_handle, MapGameKitError(error), message.c_str());
          return;
        }

        GameCenterAssertion assertion;
        assertion.team_player_id = team_player_id;
        assertion.game_player_id = game_player_id;
        assertion.public_key_url = public_key_url != nil
                                       ? SafeNSStringToStdString([public_key_url absoluteString])
                                       : std::string();
        assertion.signature = SafeNSDataToBase64Url(signature);
        assertion.salt = SafeNSDataToBase64Url(salt);
        assertion.timestamp = timestamp;
        assertion.display_name = display_name;
        assertion.bundle_id = bundle_id;

        if (assertion.team_player_id.empty()) {
          api->Complete(completion_handle, kAuthErrorInvalidCredential,
                        "Game Center identity verification missing teamPlayerID.");
          return;
        }
        if (assertion.game_player_id.empty()) {
          api->Complete(completion_handle, kAuthErrorInvalidCredential,
                        "Game Center identity verification missing gamePlayerID.");
          return;
        }
        if (assertion.public_key_url.empty()) {
          api->Complete(completion_handle, kAuthErrorInvalidCredential,
                        "Game Center identity verification missing publicKeyURL.");
          return;
        }
        if (assertion.signature.empty()) {
          api->Complete(completion_handle, kAuthErrorInvalidCredential,
                        "Game Center identity verification missing or invalid "
                        "signature.");
          return;
        }
        if (assertion.salt.empty()) {
          api->Complete(completion_handle, kAuthErrorInvalidCredential,
                        "Game Center identity verification missing or invalid salt.");
          return;
        }
        if (assertion.timestamp == 0 ||
            assertion.timestamp > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          api->Complete(completion_handle, kAuthErrorInvalidCredential,
                        "Game Center identity verification returned an invalid "
                        "timestamp.");
          return;
        }

        GameCenterAuthCredential validation_check(assertion);
        if (!validation_check.IsValid()) {
          api->Complete(completion_handle, kAuthErrorInvalidCredential,
                        "Game Center identity verification returned an invalid "
                        "credential.");
          return;
        }

        Credential credential =
            InternalAuthResultProvider::CreateGameCenterCredential(std::move(assertion));
        api->CompleteWithResult(completion_handle, kAuthErrorNone, "", credential);
      }
    };

    reinterpret_cast<FetchItemsFn>(objc_msgSend)(local_player, fetch_selector, completion);
    return future;
  }
}

}  // namespace auth
}  // namespace firebase
