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

#import <UIKit/UIKit.h>
#import <UserNotifications/UserNotifications.h>

#include "app/src/log.h"
#include "app/src/util_ios.h"
#include "messaging/src/include/firebase/messaging.h"

#import "messaging/src/ios/fake/FIRMessaging.h"

#if TARGET_OS_IOS
@interface FIRMessagingTestFakeNotificationContent : NSObject
@property(copy, nonatomic) NSDictionary *userInfo;
@end
@implementation FIRMessagingTestFakeNotificationContent
@end

@interface FIRMessagingTestFakeNotificationRequest : NSObject
@property(strong, nonatomic) FIRMessagingTestFakeNotificationContent *content;
@end
@implementation FIRMessagingTestFakeNotificationRequest
@end

@interface FIRMessagingTestFakeNotification : NSObject
@property(strong, nonatomic) FIRMessagingTestFakeNotificationRequest *request;
@end
@implementation FIRMessagingTestFakeNotification
@end

@interface FIRMessagingTestFakeNotificationResponse : NSObject
@property(strong, nonatomic) FIRMessagingTestFakeNotification *notification;
@property(copy, nonatomic) NSString *actionIdentifier;
@end
@implementation FIRMessagingTestFakeNotificationResponse
@end

@interface FIRMessagingTestFakeUserNotificationDelegate
    : NSObject <UNUserNotificationCenterDelegate>
@property(assign, nonatomic) int responseCount;
@end
@implementation FIRMessagingTestFakeUserNotificationDelegate
- (void)userNotificationCenter:(UNUserNotificationCenter *)center
    didReceiveNotificationResponse:(UNNotificationResponse *)response
             withCompletionHandler:(void (^)(void))completionHandler {
  (void)center;
  (void)response;
  _responseCount++;
  if (completionHandler != nil) {
    completionHandler();
  }
}
@end

#if FIREBASE_IOS_UISCENE_SUPPORTED
@interface FIRMessagingTestFakeScene : NSObject
@end
@implementation FIRMessagingTestFakeScene
@end

@interface FIRMessagingTestFakeSceneSession : NSObject
@end
@implementation FIRMessagingTestFakeSceneSession
@end

@interface FIRMessagingTestFakeSceneConnectionOptions : NSObject
@property(copy, nonatomic) NSSet *URLContexts;
@property(copy, nonatomic) NSSet<NSUserActivity *> *userActivities;
@property(strong, nonatomic) id notificationResponse;
@end
@implementation FIRMessagingTestFakeSceneConnectionOptions
@end

API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRMessagingTestSceneDelegate : UIResponder <UIWindowSceneDelegate>
@end
@implementation FIRMessagingTestSceneDelegate
- (void)scene:(UIScene *)scene
    willConnectToSession:(UISceneSession *)session
                 options:(UISceneConnectionOptions *)connectionOptions {
  (void)scene;
  (void)session;
  (void)connectionOptions;
}
@end
#endif  // FIREBASE_IOS_UISCENE_SUPPORTED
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

#if TARGET_OS_IOS
static FIRMessagingTestFakeUserNotificationDelegate *g_test_user_notification_delegate = nil;
#endif  // TARGET_OS_IOS

void InitializeMessagingTest() {}

void TerminateMessagingTest() {
  [FIRMessaging messaging].FCMToken = nil;
#if TARGET_OS_IOS
  g_test_user_notification_delegate = nil;
  [UNUserNotificationCenter currentNotificationCenter].delegate = nil;
#endif  // TARGET_OS_IOS
}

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

static NSMutableDictionary<NSString *, id> *BuildUserInfoFromMessage(const Message &message) {
  NSMutableDictionary<NSString *, id> *userData = [NSMutableDictionary dictionary];
  if (!message.message_id.empty()) {
    userData[kMessageID] = @(message.message_id.c_str());
  }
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
  NSMutableDictionary<NSString *, id> *userData = BuildUserInfoFromMessage(message);
  [[[UIApplication sharedApplication] delegate] application:[UIApplication sharedApplication]
                               didReceiveRemoteNotification:userData];
}

void OnMessageSent(const char *message_id) {}

void OnMessageSentError(const char *message_id, const char *error) {}

#if TARGET_OS_IOS
static FIRMessagingTestFakeNotificationResponse *BuildFakeNotificationResponse(
    const Message &message, bool is_dismiss_action) {
  FIRMessagingTestFakeNotificationContent *content =
      [[FIRMessagingTestFakeNotificationContent alloc] init];
  content.userInfo = BuildUserInfoFromMessage(message);
  FIRMessagingTestFakeNotificationRequest *request =
      [[FIRMessagingTestFakeNotificationRequest alloc] init];
  request.content = content;
  FIRMessagingTestFakeNotification *notification = [[FIRMessagingTestFakeNotification alloc] init];
  notification.request = request;
  FIRMessagingTestFakeNotificationResponse *response =
      [[FIRMessagingTestFakeNotificationResponse alloc] init];
  response.notification = notification;
  response.actionIdentifier = is_dismiss_action ? UNNotificationDismissActionIdentifier
                                                : UNNotificationDefaultActionIdentifier;
  return response;
}

void OnLaunchNotificationViaDidFinishLaunching(const Message &message) {
  [UNUserNotificationCenter currentNotificationCenter].delegate = nil;
  NSMutableDictionary<NSString *, id> *userData = BuildUserInfoFromMessage(message);
  NSDictionary *launchOptions = @{UIApplicationLaunchOptionsRemoteNotificationKey : userData};
  [[[UIApplication sharedApplication] delegate] application:[UIApplication sharedApplication]
                              didFinishLaunchingWithOptions:launchOptions];
}

void OnLaunchNotificationViaSceneConnectionOptions(const Message &message, bool is_dismiss_action) {
#if FIREBASE_IOS_UISCENE_SUPPORTED
  if (@available(iOS 13.0, *)) {
    firebase::util::internal::ProcessSceneDelegateClassForTesting(
        [FIRMessagingTestSceneDelegate class]);
    FIRMessagingTestSceneDelegate *sceneDelegate = [[FIRMessagingTestSceneDelegate alloc] init];
    FIRMessagingTestFakeScene *scene = [[FIRMessagingTestFakeScene alloc] init];
    FIRMessagingTestFakeSceneSession *session = [[FIRMessagingTestFakeSceneSession alloc] init];
    FIRMessagingTestFakeSceneConnectionOptions *options =
        [[FIRMessagingTestFakeSceneConnectionOptions alloc] init];
    options.notificationResponse = BuildFakeNotificationResponse(message, is_dismiss_action);
    [sceneDelegate scene:(UIScene *)scene
        willConnectToSession:(UISceneSession *)session
                     options:(UISceneConnectionOptions *)options];
  }
#else
  (void)message;
  (void)is_dismiss_action;
#endif  // FIREBASE_IOS_UISCENE_SUPPORTED
}

void OnNotificationResponseReceived(const Message &message, bool is_dismiss_action) {
  FIRMessagingTestFakeNotificationResponse *response =
      BuildFakeNotificationResponse(message, is_dismiss_action);
  id<UNUserNotificationCenterDelegate> delegate =
      (id<UNUserNotificationCenterDelegate>)[UIApplication sharedApplication];
  [delegate userNotificationCenter:[UNUserNotificationCenter currentNotificationCenter]
      didReceiveNotificationResponse:(UNNotificationResponse *)response
               withCompletionHandler:^{
               }];
}

void ResetUserNotificationDelegateCaptureForTest() {
  g_test_user_notification_delegate = [[FIRMessagingTestFakeUserNotificationDelegate alloc] init];
  [UNUserNotificationCenter currentNotificationCenter].delegate = g_test_user_notification_delegate;
  [[[UIApplication sharedApplication] delegate] application:[UIApplication sharedApplication]
                              didFinishLaunchingWithOptions:@{}];
}

int GetUserNotificationDelegateResponseCountForTest() {
  return g_test_user_notification_delegate != nil ? g_test_user_notification_delegate.responseCount
                                                  : 0;
}
#endif  // TARGET_OS_IOS

}  // namespace messaging
}  // namespace firebase
