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

#include "messaging/tests/messaging_test_util.h"

#import <TargetConditionals.h>
#import <UIKit/UIKit.h>
#if TARGET_OS_IOS
#import <UserNotifications/UserNotifications.h>
#endif  // TARGET_OS_IOS

#include "app/src/log.h"
#include "gtest/gtest.h"
#include "messaging/src/include/firebase/messaging.h"

#import "messaging/src/ios/fake/FIRMessaging.h"

extern "C" void FirebaseMessagingHookAppDelegate(Class app_delegate);

@interface FIRTestApplication : NSObject
@property(nonatomic, assign) UIApplicationState applicationState;
@end

@implementation FIRTestApplication
- (id)forwardingTargetForSelector:(SEL)aSelector {
  return [UIApplication sharedApplication];
}
@end

@interface FIRForwardingTestAppDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, assign) int fetchHandlerCallCount;
@property(nonatomic, assign) int remoteNotificationCallCount;
@end

@implementation FIRForwardingTestAppDelegate
- (void)application:(UIApplication *)application
    didReceiveRemoteNotification:(NSDictionary *)userInfo {
  self.remoteNotificationCallCount++;
}

- (void)application:(UIApplication *)application
    didReceiveRemoteNotification:(NSDictionary *)userInfo
          fetchCompletionHandler:(void (^)(UIBackgroundFetchResult))completionHandler {
  self.fetchHandlerCallCount++;
  [self application:application didReceiveRemoteNotification:userInfo];
  if (completionHandler) {
    completionHandler(UIBackgroundFetchResultNewData);
  }
}
@end

#if TARGET_OS_IOS
@interface FIRTestNotificationContent : NSObject
@property(nonatomic, copy) NSDictionary *userInfo;
@end

@implementation FIRTestNotificationContent
@end

@interface FIRTestNotificationRequest : NSObject
@property(nonatomic, strong) FIRTestNotificationContent *content;
@end

@implementation FIRTestNotificationRequest
@end

@interface FIRTestNotification : NSObject
@property(nonatomic, strong) FIRTestNotificationRequest *request;
@end

@implementation FIRTestNotification
@end

@interface FIRTestNotificationResponse : NSObject
@property(nonatomic, strong) FIRTestNotification *notification;
@end

@implementation FIRTestNotificationResponse
@end
#endif  // TARGET_OS_IOS

namespace firebase {
namespace messaging {

// Message keys.
static NSString *const kFrom = @"from";
static NSString *const kTo = @"to";
static NSString *const kCollapseKey = @"collapse_key";
static NSString *const kMessageID = @"gcm.message_id";
static NSString *const kMessageType = @"message_type";
static NSString *const kPriority = @"priority";
static NSString *const kTimeToLive = @"time_to_live";
static NSString *const kError = @"error";
static NSString *const kErrorDescription = @"error_description";

// Notification keys.
static NSString *const kTitle = @"title";
static NSString *const kBody = @"body";
static NSString *const kSound = @"sound";
static NSString *const kBadge = @"badge";

// Dual purpose body text or data dictionary.
static NSString *const kAlert = @"alert";

void InitializeMessagingTest() {}

void TerminateMessagingTest() { [FIRMessaging messaging].FCMToken = nil; }

void OnTokenReceived(const char *tokenstr) {
  [FIRMessaging messaging].FCMToken = @(tokenstr);
  [[FIRMessaging messaging].delegate messaging:[FIRMessaging messaging]
                   didReceiveRegistrationToken:@(tokenstr)];
}

void OnRegistrationReceived(const char *registration_id) {
  [[FIRMessaging messaging].delegate messaging:[FIRMessaging messaging]
                        didReceiveRegistration:registration_id ? @(registration_id) : nil];
}

void OnUnregistrationReceived(const char *registration_id) {
  [[FIRMessaging messaging].delegate messaging:[FIRMessaging messaging]
                                 didUnregister:registration_id ? @(registration_id) : nil];
}

void SleepMessagingTest(double seconds) {
  // We want the main loop to process messages while we wait.
  [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]];
}

static NSMutableDictionary<NSString *, id> *MessageToUserInfo(const Message &message) {
  NSMutableDictionary<NSString *, id> *userData = [NSMutableDictionary dictionary];
  userData[kMessageID] = @(message.message_id.c_str());
  userData[kTo] = @(message.to.c_str());
  userData[kFrom] = @(message.from.c_str());
  userData[kCollapseKey] = @(message.collapse_key.c_str());
  userData[kMessageType] = @(message.message_type.c_str());
  userData[kPriority] = @(message.priority.c_str());
  userData[kTimeToLive] = @(message.time_to_live);
  userData[kError] = @(message.error.c_str());
  userData[kErrorDescription] = @(message.error_description.c_str());
  for (const auto &entry : message.data) {
    userData[@(entry.first.c_str())] = @(entry.second.c_str());
  }

  if (message.notification) {
    NSMutableDictionary<NSString *, id> *alert = [NSMutableDictionary dictionary];
    alert[kTitle] = @(message.notification->title.c_str());
    alert[kBody] = @(message.notification->body.c_str());
    NSMutableDictionary *aps = [NSMutableDictionary dictionary];
    aps[kSound] = @(message.notification->sound.c_str());
    aps[kBadge] = @(message.notification->badge.c_str());
    aps[kAlert] = alert;
    userData[@"aps"] = aps;
  }
  return userData;
}

void OnMessageReceived(const Message &message) {
  NSMutableDictionary<NSString *, id> *userData = MessageToUserInfo(message);
  FIRTestApplication *application = [[FIRTestApplication alloc] init];
  application.applicationState =
      message.notification_opened ? UIApplicationStateInactive : UIApplicationStateActive;
  [[[UIApplication sharedApplication] delegate] application:(UIApplication *)application
                               didReceiveRemoteNotification:userData];
}

void OnMessageReceivedViaForwardingFetchHandler(const Message &message,
                                                IosApplicationState application_state) {
  static dispatch_once_t hook_once_token;
  dispatch_once(&hook_once_token, ^{
    FirebaseMessagingHookAppDelegate([FIRForwardingTestAppDelegate class]);
  });

  FIRForwardingTestAppDelegate *delegate = [[FIRForwardingTestAppDelegate alloc] init];
  FIRTestApplication *application = [[FIRTestApplication alloc] init];
  switch (application_state) {
    case IosApplicationState::kActive:
      application.applicationState = UIApplicationStateActive;
      break;
    case IosApplicationState::kInactive:
      application.applicationState = UIApplicationStateInactive;
      break;
    case IosApplicationState::kBackground:
      application.applicationState = UIApplicationStateBackground;
      break;
  }

  NSMutableDictionary<NSString *, id> *userData = MessageToUserInfo(message);
  __block BOOL completion_called = NO;
  __block UIBackgroundFetchResult completion_result = UIBackgroundFetchResultNoData;
  [delegate application:(UIApplication *)application
      didReceiveRemoteNotification:userData
            fetchCompletionHandler:^(UIBackgroundFetchResult result) {
              completion_called = YES;
              completion_result = result;
            }];

  EXPECT_EQ(delegate.fetchHandlerCallCount, 1);
  EXPECT_EQ(delegate.remoteNotificationCallCount, 1);
  EXPECT_TRUE(completion_called);
  EXPECT_EQ(completion_result, UIBackgroundFetchResultNewData);
}

#if TARGET_OS_IOS
void OnNotificationResponseReceived(const Message &message) {
  FIRTestNotificationContent *content = [[FIRTestNotificationContent alloc] init];
  content.userInfo = MessageToUserInfo(message);
  FIRTestNotificationRequest *request = [[FIRTestNotificationRequest alloc] init];
  request.content = content;
  FIRTestNotification *notification = [[FIRTestNotification alloc] init];
  notification.request = request;
  FIRTestNotificationResponse *response = [[FIRTestNotificationResponse alloc] init];
  response.notification = notification;

  id notification_center = nil;
  [(id<UNUserNotificationCenterDelegate>)[UIApplication sharedApplication]
              userNotificationCenter:notification_center
      didReceiveNotificationResponse:(UNNotificationResponse *)response
               withCompletionHandler:^{
               }];
}
#endif  // TARGET_OS_IOS

void OnMessageSent(const char *message_id) {}

void OnMessageSentError(const char *message_id, const char *error) {}

}  // namespace messaging
}  // namespace firebase
