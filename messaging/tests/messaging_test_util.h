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

// This file contains utility methods used by messaging tests where the
// implementation diverges across platforms.
#ifndef FIREBASE_MESSAGING_TESTS_MESSAGING_TEST_UTIL_H_
#define FIREBASE_MESSAGING_TESTS_MESSAGING_TEST_UTIL_H_

#include <cstdint>

#include "app/src/include/firebase/internal/platform.h"

namespace firebase {
namespace messaging {

struct Message;

// Sleep this thread for some amount of time and process important messages.
// e.g. let the Android messaging implementation wake up the thread watching
// the file.
void SleepMessagingTest(double seconds);

// Once-per-test platform specific initialization (e.g. the Android test
// implementation will initialize filenames by JNI calls.
void InitializeMessagingTest();

// Once-per-test platform-specific teardown.
void TerminateMessagingTest();

// Simulate a token received/refresh event from the OS-level implementation.
void OnTokenReceived(const char* tokenstr);

// Simulate a registration event from the OS-level implementation.
void OnRegistrationReceived(const char* registration_id);

// Simulate an unregistration event from the OS-level implementation.
void OnUnregistrationReceived(const char* registration_id);

void OnDeletedMessages();

void OnMessageReceived(const Message& message);

void OnMessageSent(const char* message_id);

void OnMessageSentError(const char* message_id, const char* error);

#if FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
// Resets the iOS/tvOS APNs registration and authorization spy counters.
void ResetIosNotificationSpies();

// Returns the number of times [UIApplication registerForRemoteNotifications]
// was called since the last reset.
int GetRegisterForRemoteNotificationsCount();

// Returns the number of times
// [UNUserNotificationCenter requestAuthorizationWithOptions:completionHandler:]
// was called since the last reset.
int GetRequestAuthorizationCount();

// Simulates an APNs device token registration callback reaching Messaging's
// swizzled AppDelegate hook.
void SimulateDidRegisterForRemoteNotifications();
#endif  // FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS

#if FIREBASE_PLATFORM_IOS
struct NotificationDispatchResult {
  int completion_handler_call_count = 0;
  uint64_t presentation_options = 0;
};

// Simulates app launch with a remote notification in launch options.
void SimulateLaunchWithNotification(const Message& message);

// Installs a UNUserNotificationCenterDelegate that only implements
// willPresentNotification: (omitting optional didReceiveNotificationResponse:).
void InstallPartialUserNotificationCenterDelegate();

// Returns the presentation options returned by the partial test delegate.
uint64_t GetPartialDelegatePresentationOptions();

// Installs a UNUserNotificationCenterDelegate proxy that saves the current
// delegate and forwards notification callbacks back to it.
void InstallChainingUserNotificationCenterDelegate();

// Simulates an app installing a chaining delegate inside
// application:didFinishLaunchingWithOptions: and returns true if the delegate
// captured by the proxy was not UIApplication.sharedApplication.
bool SimulateLaunchWithChainingDelegate();

// Clears [UNUserNotificationCenter currentNotificationCenter].delegate to nil.
void ClearUserNotificationCenterDelegate();

// Returns true if [UNUserNotificationCenter currentNotificationCenter].delegate
// is [UIApplication sharedApplication].
bool IsApplicationUserNotificationCenterDelegate();

// Dispatches willPresentNotification: / didReceiveNotificationResponse: to
// [UNUserNotificationCenter currentNotificationCenter].delegate.
NotificationDispatchResult DispatchWillPresentNotification(
    const Message& message);
NotificationDispatchResult DispatchDidReceiveNotificationResponse(
    const Message& message);

// Returns invocation counts recorded by the active test user delegate.
int GetTestUserDelegateWillPresentCount();
int GetTestUserDelegateDidReceiveResponseCount();
#endif  // FIREBASE_PLATFORM_IOS

}  // namespace messaging
}  // namespace firebase

#endif  // FIREBASE_MESSAGING_TESTS_MESSAGING_TEST_UTIL_H_
