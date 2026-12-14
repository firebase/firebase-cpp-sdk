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
#import <objc/runtime.h>

#include "app/src/log.h"
#include "messaging/src/include/firebase/messaging.h"

#import "messaging/src/ios/fake/FIRMessaging.h"

extern "C" void FirebaseMessagingHookAppDelegate(Class app_delegate);

#if __has_feature(objc_arc)
#define FCM_TEST_AUTORELEASE(obj) (obj)
#else
#define FCM_TEST_AUTORELEASE(obj) [(obj) autorelease]
#endif

#if FIREBASE_PLATFORM_IOS
@interface FCMTestNotificationContent : NSObject
@property(nonatomic, copy) NSDictionary *userInfo;
@end

@implementation FCMTestNotificationContent
#if !__has_feature(objc_arc)
- (void)dealloc {
  [_userInfo release];
  [super dealloc];
}
#endif
@end

@interface FCMTestNotificationRequest : NSObject
@property(nonatomic, retain) FCMTestNotificationContent *content;
@end

@implementation FCMTestNotificationRequest
#if !__has_feature(objc_arc)
- (void)dealloc {
  [_content release];
  [super dealloc];
}
#endif
@end

@interface FCMTestNotification : NSObject
@property(nonatomic, retain) FCMTestNotificationRequest *request;
@end

@implementation FCMTestNotification
#if !__has_feature(objc_arc)
- (void)dealloc {
  [_request release];
  [super dealloc];
}
#endif
@end

@interface FCMTestNotificationResponse : NSObject
@property(nonatomic, retain) FCMTestNotification *notification;
@end

@implementation FCMTestNotificationResponse
#if !__has_feature(objc_arc)
- (void)dealloc {
  [_notification release];
  [super dealloc];
}
#endif
@end

@interface FCMTestPartialNotificationDelegate : NSObject <UNUserNotificationCenterDelegate>
@property(nonatomic, assign) int willPresentCount;
@property(nonatomic, assign) UNNotificationPresentationOptions optionsToReturn;
@end

@implementation FCMTestPartialNotificationDelegate
- (void)userNotificationCenter:(UNUserNotificationCenter *)center
       willPresentNotification:(UNNotification *)notification
         withCompletionHandler:
             (void (^)(UNNotificationPresentationOptions options))completionHandler {
  (void)center;
  (void)notification;
  self.willPresentCount += 1;
  if (completionHandler) {
    completionHandler(self.optionsToReturn);
  }
}
@end

@interface FCMTestChainingNotificationDelegate : NSObject <UNUserNotificationCenterDelegate>
@property(nonatomic, assign) id<UNUserNotificationCenterDelegate> previousDelegate;
@property(nonatomic, assign) int willPresentCount;
@property(nonatomic, assign) int didReceiveResponseCount;
@end

@implementation FCMTestChainingNotificationDelegate
- (void)userNotificationCenter:(UNUserNotificationCenter *)center
       willPresentNotification:(UNNotification *)notification
         withCompletionHandler:
             (void (^)(UNNotificationPresentationOptions options))completionHandler {
  self.willPresentCount += 1;
  if ([self.previousDelegate
          respondsToSelector:
              @selector(userNotificationCenter:willPresentNotification:withCompletionHandler:)]) {
    [self.previousDelegate userNotificationCenter:center
                          willPresentNotification:notification
                            withCompletionHandler:completionHandler];
  } else if (completionHandler) {
    completionHandler(UNNotificationPresentationOptionNone);
  }
}

- (void)userNotificationCenter:(UNUserNotificationCenter *)center
    didReceiveNotificationResponse:(UNNotificationResponse *)response
             withCompletionHandler:(void (^)(void))completionHandler {
  self.didReceiveResponseCount += 1;
  if ([self.previousDelegate
          respondsToSelector:@selector(userNotificationCenter:didReceiveNotificationResponse:
                                       withCompletionHandler:)]) {
    [self.previousDelegate userNotificationCenter:center
                   didReceiveNotificationResponse:response
                            withCompletionHandler:completionHandler];
  } else if (completionHandler) {
    completionHandler();
  }
}
@end
#endif  // FIREBASE_PLATFORM_IOS

#if FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
@interface FCMTestLaunchAppDelegate : NSObject <UIApplicationDelegate>
#if FIREBASE_PLATFORM_IOS
@property(nonatomic, assign) BOOL installChainingDelegate;
@property(nonatomic, assign) BOOL capturedApplicationAsPrevious;
@property(nonatomic, retain) FCMTestChainingNotificationDelegate *installedChainingDelegate;
#endif  // FIREBASE_PLATFORM_IOS
@end

@implementation FCMTestLaunchAppDelegate
#if FIREBASE_PLATFORM_IOS
#if !__has_feature(objc_arc)
- (void)dealloc {
  [_installedChainingDelegate release];
  [super dealloc];
}
#endif

- (BOOL)application:(UIApplication *)application
    didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
  (void)launchOptions;
  if (self.installChainingDelegate) {
    id<UNUserNotificationCenterDelegate> prev =
        [UNUserNotificationCenter currentNotificationCenter].delegate;
    self.capturedApplicationAsPrevious =
        (prev == (id<UNUserNotificationCenterDelegate>)application);
    FCMTestChainingNotificationDelegate *proxy =
        FCM_TEST_AUTORELEASE([[FCMTestChainingNotificationDelegate alloc] init]);
    proxy.previousDelegate = prev;
    self.installedChainingDelegate = proxy;
    [UNUserNotificationCenter currentNotificationCenter].delegate = proxy;
  }
  return YES;
}
#endif  // FIREBASE_PLATFORM_IOS
@end
#endif  // FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS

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

static NSDictionary *MessageToUserInfo(const Message &message) {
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

#if FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
static int g_register_for_remote_notifications_count = 0;
static int g_request_authorization_count = 0;
static bool g_ios_spies_installed = false;

static void SpyRegisterForRemoteNotifications(id self, SEL _cmd) {
  (void)self;
  (void)_cmd;
  ++g_register_for_remote_notifications_count;
}

static void SpyRequestAuthorization(id self, SEL _cmd, UNAuthorizationOptions options,
                                    void (^completionHandler)(BOOL granted, NSError *error)) {
  (void)self;
  (void)_cmd;
  (void)options;
  (void)completionHandler;
  ++g_request_authorization_count;
}

static void InstallIosNotificationSpiesIfNeeded() {
  if (g_ios_spies_installed) {
    return;
  }
  g_ios_spies_installed = true;
  Method register_method =
      class_getInstanceMethod([UIApplication class], @selector(registerForRemoteNotifications));
  if (register_method != nullptr) {
    method_setImplementation(register_method, (IMP)SpyRegisterForRemoteNotifications);
  }
  Class center_class = NSClassFromString(@"UNUserNotificationCenter");
  if (center_class != nil) {
    Method auth_method = class_getInstanceMethod(
        center_class, @selector(requestAuthorizationWithOptions:completionHandler:));
    if (auth_method != nullptr) {
      method_setImplementation(auth_method, (IMP)SpyRequestAuthorization);
    }
  }
}

static FCMTestLaunchAppDelegate *GetTestAppDelegate() {
  static FCMTestLaunchAppDelegate *delegate = nil;
  if (delegate == nil) {
    FirebaseMessagingHookAppDelegate([FCMTestLaunchAppDelegate class]);
    delegate = [[FCMTestLaunchAppDelegate alloc] init];
  }
  return delegate;
}
#endif  // FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS

#if FIREBASE_PLATFORM_IOS
static FCMTestPartialNotificationDelegate *g_partial_user_delegate = nil;
static FCMTestChainingNotificationDelegate *g_chaining_user_delegate = nil;

static void ResetTestUserDelegates() {
#if !__has_feature(objc_arc)
  [g_partial_user_delegate release];
  [g_chaining_user_delegate release];
#endif
  g_partial_user_delegate = nil;
  g_chaining_user_delegate = nil;
  GetTestAppDelegate().installedChainingDelegate = nil;
}
#endif  // FIREBASE_PLATFORM_IOS

void InitializeMessagingTest() {
#if FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
  InstallIosNotificationSpiesIfNeeded();
  ResetIosNotificationSpies();
#endif  // FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
}

void TerminateMessagingTest() {
  [FIRMessaging messaging].FCMToken = nil;
#if FIREBASE_PLATFORM_IOS
  if (NSClassFromString(@"UNUserNotificationCenter") != nil) {
    [UNUserNotificationCenter currentNotificationCenter].delegate = nil;
  }
  ResetTestUserDelegates();
#endif  // FIREBASE_PLATFORM_IOS
#if FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
  ResetIosNotificationSpies();
#endif  // FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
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

void OnMessageReceived(const Message &message) {
  NSDictionary *userData = MessageToUserInfo(message);
  [[[UIApplication sharedApplication] delegate] application:[UIApplication sharedApplication]
                               didReceiveRemoteNotification:userData];
}

void OnMessageSent(const char *message_id) {}

void OnMessageSentError(const char *message_id, const char *error) {}

#if FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS
void ResetIosNotificationSpies() {
  g_register_for_remote_notifications_count = 0;
  g_request_authorization_count = 0;
}

int GetRegisterForRemoteNotificationsCount() { return g_register_for_remote_notifications_count; }

int GetRequestAuthorizationCount() { return g_request_authorization_count; }

void SimulateDidRegisterForRemoteNotifications() {
  id<UIApplicationDelegate> delegate = GetTestAppDelegate();
  [delegate application:[UIApplication sharedApplication]
      didRegisterForRemoteNotificationsWithDeviceToken:[NSData data]];
}
#endif  // FIREBASE_PLATFORM_IOS || FIREBASE_PLATFORM_TVOS

#if FIREBASE_PLATFORM_IOS
void SimulateLaunchWithNotification(const Message &message) {
  FCMTestLaunchAppDelegate *delegate = GetTestAppDelegate();
  delegate.installChainingDelegate = NO;
  NSDictionary *launchOptions =
      @{UIApplicationLaunchOptionsRemoteNotificationKey : MessageToUserInfo(message)};
  [delegate application:[UIApplication sharedApplication]
      didFinishLaunchingWithOptions:launchOptions];
}

void InstallPartialUserNotificationCenterDelegate() {
  ResetTestUserDelegates();
  g_partial_user_delegate = [[FCMTestPartialNotificationDelegate alloc] init];
  g_partial_user_delegate.optionsToReturn = UNNotificationPresentationOptionBadge;
  [UNUserNotificationCenter currentNotificationCenter].delegate = g_partial_user_delegate;
}

uint64_t GetPartialDelegatePresentationOptions() {
  return static_cast<uint64_t>(UNNotificationPresentationOptionBadge);
}

void InstallChainingUserNotificationCenterDelegate() {
  id<UNUserNotificationCenterDelegate> prev =
      [UNUserNotificationCenter currentNotificationCenter].delegate;
  ResetTestUserDelegates();
  g_chaining_user_delegate = [[FCMTestChainingNotificationDelegate alloc] init];
  g_chaining_user_delegate.previousDelegate = prev;
  [UNUserNotificationCenter currentNotificationCenter].delegate = g_chaining_user_delegate;
}

bool SimulateLaunchWithChainingDelegate() {
  [UNUserNotificationCenter currentNotificationCenter].delegate = nil;
  ResetTestUserDelegates();
  FCMTestLaunchAppDelegate *delegate = GetTestAppDelegate();
  delegate.installChainingDelegate = YES;
  delegate.capturedApplicationAsPrevious = NO;
  [delegate application:[UIApplication sharedApplication] didFinishLaunchingWithOptions:@{}];
  delegate.installChainingDelegate = NO;
  return !delegate.capturedApplicationAsPrevious;
}

void ClearUserNotificationCenterDelegate() {
  [UNUserNotificationCenter currentNotificationCenter].delegate = nil;
}

bool IsApplicationUserNotificationCenterDelegate() {
  return [UNUserNotificationCenter currentNotificationCenter].delegate ==
         (id<UNUserNotificationCenterDelegate>)[UIApplication sharedApplication];
}

NotificationDispatchResult DispatchWillPresentNotification(const Message &message) {
  FCMTestNotificationContent *content =
      FCM_TEST_AUTORELEASE([[FCMTestNotificationContent alloc] init]);
  content.userInfo = MessageToUserInfo(message);
  FCMTestNotificationRequest *request =
      FCM_TEST_AUTORELEASE([[FCMTestNotificationRequest alloc] init]);
  request.content = content;
  FCMTestNotification *notification = FCM_TEST_AUTORELEASE([[FCMTestNotification alloc] init]);
  notification.request = request;

  __block NotificationDispatchResult result;
  id<UNUserNotificationCenterDelegate> delegate =
      [UNUserNotificationCenter currentNotificationCenter].delegate;
  [delegate userNotificationCenter:[UNUserNotificationCenter currentNotificationCenter]
           willPresentNotification:(UNNotification *)notification
             withCompletionHandler:^(UNNotificationPresentationOptions options) {
               result.completion_handler_call_count += 1;
               result.presentation_options = static_cast<uint64_t>(options);
             }];
  return result;
}

NotificationDispatchResult DispatchDidReceiveNotificationResponse(const Message &message) {
  FCMTestNotificationContent *content =
      FCM_TEST_AUTORELEASE([[FCMTestNotificationContent alloc] init]);
  content.userInfo = MessageToUserInfo(message);
  FCMTestNotificationRequest *request =
      FCM_TEST_AUTORELEASE([[FCMTestNotificationRequest alloc] init]);
  request.content = content;
  FCMTestNotification *notification = FCM_TEST_AUTORELEASE([[FCMTestNotification alloc] init]);
  notification.request = request;
  FCMTestNotificationResponse *response =
      FCM_TEST_AUTORELEASE([[FCMTestNotificationResponse alloc] init]);
  response.notification = notification;

  __block NotificationDispatchResult result;
  id<UNUserNotificationCenterDelegate> delegate =
      [UNUserNotificationCenter currentNotificationCenter].delegate;
  [delegate userNotificationCenter:[UNUserNotificationCenter currentNotificationCenter]
      didReceiveNotificationResponse:(UNNotificationResponse *)response
               withCompletionHandler:^{
                 result.completion_handler_call_count += 1;
               }];
  return result;
}

int GetTestUserDelegateWillPresentCount() {
  if (g_partial_user_delegate != nil) {
    return g_partial_user_delegate.willPresentCount;
  }
  if (g_chaining_user_delegate != nil) {
    return g_chaining_user_delegate.willPresentCount;
  }
  return 0;
}

int GetTestUserDelegateDidReceiveResponseCount() {
  if (g_chaining_user_delegate != nil) {
    return g_chaining_user_delegate.didReceiveResponseCount;
  }
  return 0;
}
#endif  // FIREBASE_PLATFORM_IOS

}  // namespace messaging
}  // namespace firebase
