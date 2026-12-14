/*
 * Copyright 2019 Google LLC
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

#import <UIKit/UIApplication.h>
#import <XCTest/XCTest.h>
#import <objc/runtime.h>
#include "app/src/util_ios.h"

@interface SwizzlingTests : XCTestCase
@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@property(strong, nonatomic) NSMutableArray *selectorList;
@end

@implementation AppDelegate

- (instancetype)init {
  if (self = [super init]) {
    _selectorList = [[NSMutableArray alloc] init];
  }
  return self;
}

- (void)forwardInvocation:(NSInvocation *)invocation {
  // Save the selectors and arguments that were called this way, to validate against later.
  const char *selName = sel_getName([invocation selector]);
  NSMutableString *toAdd = [NSMutableString stringWithUTF8String:selName];
  int numArgs = [[invocation methodSignature] numberOfArguments];
  for (int i = 2; i < numArgs; i++) {
    __unsafe_unretained id arg;
    [invocation getArgument:&arg atIndex:i];
    [toAdd appendString:[NSString stringWithFormat:@"|%p", arg]];
  }
  [_selectorList addObject:toAdd];
}

@end

@implementation SwizzlingTests

- (void)testForwardInvocationPassThrough {
  AppDelegate *appDelegate = [[AppDelegate alloc] init];

  UIApplication *application = [UIApplication sharedApplication];
  NSURL *url = [[NSURL alloc] init];
  NSUserActivity *activity = [[NSUserActivity alloc] initWithActivityType:@"myactivity"];
  void (^handler)(NSArray *);
  NSData *data = [[NSData alloc] init];
  NSError *error = [[NSError alloc] init];
  firebase::util::UIBackgroundFetchResultFunction fetchHandler;
  NSDictionary *dict = [[NSDictionary alloc] init];
  NSString *string = @"TestString";
  id testId = data;

  NSMutableArray *expectedList = [[NSMutableArray alloc] init];

  // From instance_id.mm
  [expectedList
      addObject:[NSString
                    stringWithFormat:
                        @"application:didRegisterForRemoteNotificationsWithDeviceToken:|%p|%p",
                        application, data]];
  [appDelegate application:application didRegisterForRemoteNotificationsWithDeviceToken:data];

  // From messaging.mm
  [expectedList
      addObject:[NSString stringWithFormat:@"application:didFinishLaunchingWithOptions:|%p|%p",
                                           application, dict]];
  [appDelegate application:application didFinishLaunchingWithOptions:dict];

  [expectedList
      addObject:[NSString stringWithFormat:@"applicationDidEnterBackground:|%p", application]];
  [appDelegate applicationDidEnterBackground:application];

  [expectedList
      addObject:[NSString
                    stringWithFormat:
                        @"application:didFailToRegisterForRemoteNotificationsWithError:|%p|%p",
                        application, error]];
  [appDelegate application:application didFailToRegisterForRemoteNotificationsWithError:error];

  [expectedList
      addObject:[NSString stringWithFormat:@"application:didReceiveRemoteNotification:|%p|%p",
                                           application, dict]];
  [appDelegate application:application didReceiveRemoteNotification:dict];

  [expectedList addObject:[NSString stringWithFormat:@"application:didReceiveRemoteNotification:"
                                                     @"fetchCompletionHandler:|%p|%p|%p",
                                                     application, dict, fetchHandler]];
  [appDelegate application:application
      didReceiveRemoteNotification:dict
            fetchCompletionHandler:fetchHandler];

  XCTAssertEqualObjects([appDelegate selectorList], expectedList);
}

@end

#if FIREBASE_IOS_UISCENE_SUPPORTED

// Lightweight NSObject fakes for UIScene / UIOpenURLContext / UISceneConnectionOptions
// so tests stay 100% self-contained inside firebase_app without private UIKit initializers.
@interface FIRTestFakeScene : NSObject
@end
@implementation FIRTestFakeScene
@end

@interface FIRTestFakeSceneSession : NSObject
@end
@implementation FIRTestFakeSceneSession
@end

@interface FIRTestFakeOpenURLContext : NSObject
@property(strong, nonatomic) NSURL *URL;
@end
@implementation FIRTestFakeOpenURLContext
@end

@interface FIRTestFakeSceneConnectionOptions : NSObject
@property(copy, nonatomic) NSSet *URLContexts;
@property(copy, nonatomic) NSSet<NSUserActivity *> *userActivities;
@property(strong, nonatomic) id notificationResponse;
@end
@implementation FIRTestFakeSceneConnectionOptions
@end

// 1. Standard delegate recording original callbacks.
API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRTestStandardSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(assign, nonatomic) NSInteger willConnectCount;
@property(assign, nonatomic) NSInteger openURLCount;
@property(assign, nonatomic) NSInteger continueActivityCount;
@end
@implementation FIRTestStandardSceneDelegate
- (void)scene:(UIScene *)scene
    willConnectToSession:(UISceneSession *)session
                 options:(UISceneConnectionOptions *)connectionOptions
    API_AVAILABLE(ios(13.0), tvos(13.0)) {
  (void)scene;
  (void)session;
  (void)connectionOptions;
  _willConnectCount++;
}
- (void)scene:(UIScene *)scene
    openURLContexts:(NSSet<UIOpenURLContext *> *)URLContexts API_AVAILABLE(ios(13.0), tvos(13.0)) {
  (void)scene;
  (void)URLContexts;
  _openURLCount++;
}
- (void)scene:(UIScene *)scene
    continueUserActivity:(NSUserActivity *)userActivity API_AVAILABLE(ios(13.0), tvos(13.0)) {
  (void)scene;
  (void)userActivity;
  _continueActivityCount++;
}
@end

// 2. Delegate reproducing Apple's standard willConnectToSession: -> openURLContexts: /
// continueUserActivity: synchronous self-forwarding pattern.
API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRTestSelfForwardingSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(assign, nonatomic) NSInteger openURLCount;
@property(assign, nonatomic) NSInteger continueActivityCount;
@end
@implementation FIRTestSelfForwardingSceneDelegate
- (void)scene:(UIScene *)scene
    willConnectToSession:(UISceneSession *)session
                 options:(UISceneConnectionOptions *)connectionOptions
    API_AVAILABLE(ios(13.0), tvos(13.0)) {
  (void)session;
  if (connectionOptions.URLContexts.count > 0) {
    [self scene:scene openURLContexts:connectionOptions.URLContexts];
  }
  for (NSUserActivity *activity in connectionOptions.userActivities) {
    [self scene:scene continueUserActivity:activity];
  }
}
- (void)scene:(UIScene *)scene
    openURLContexts:(NSSet<UIOpenURLContext *> *)URLContexts API_AVAILABLE(ios(13.0), tvos(13.0)) {
  (void)scene;
  (void)URLContexts;
  _openURLCount++;
}
- (void)scene:(UIScene *)scene
    continueUserActivity:(NSUserActivity *)userActivity API_AVAILABLE(ios(13.0), tvos(13.0)) {
  (void)scene;
  (void)userActivity;
  _continueActivityCount++;
}
@end

// 3. Minimal delegate omitting all optional UISceneDelegate methods.
API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRTestMinimalSceneDelegate : UIResponder <UIWindowSceneDelegate>
@end
@implementation FIRTestMinimalSceneDelegate
@end

// 4. Fast forwarding target and delegating SceneDelegate.
@interface FIRTestFastForwardTarget : NSObject
@property(assign, nonatomic) NSInteger openURLCount;
@property(strong, nonatomic) id lastScene;
@property(strong, nonatomic) id lastContexts;
@end
@implementation FIRTestFastForwardTarget
- (void)scene:(id)scene openURLContexts:(id)URLContexts {
  _openURLCount++;
  _lastScene = scene;
  _lastContexts = URLContexts;
}
@end

API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRTestFastForwardingSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(strong, nonatomic) FIRTestFastForwardTarget *forwardTarget;
@end
@implementation FIRTestFastForwardingSceneDelegate
- (id)forwardingTargetForSelector:(SEL)aSelector {
  if (aSelector == @selector(scene:openURLContexts:)) {
    return _forwardTarget;
  }
  return [super forwardingTargetForSelector:aSelector];
}
@end

// 5a. NSObject forwardInvocation: delegate.
API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRTestInvocationSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(strong, nonatomic) NSMutableArray<NSString *> *forwardedSelectors;
@end
@implementation FIRTestInvocationSceneDelegate
- (instancetype)init {
  if ((self = [super init])) {
    _forwardedSelectors = [[NSMutableArray alloc] init];
  }
  return self;
}
- (void)forwardInvocation:(NSInvocation *)invocation {
  __unsafe_unretained id arg0 = nil;
  __unsafe_unretained id arg1 = nil;
  [invocation getArgument:&arg0 atIndex:2];
  [invocation getArgument:&arg1 atIndex:3];
  [_forwardedSelectors
      addObject:[NSString
                    stringWithFormat:@"%s|%p|%p", sel_getName(invocation.selector), arg0, arg1]];
}
@end

// 5b. NSProxy forwardInvocation: delegate (does not inherit NSObject's -methodForSelector:).
@interface FIRTestProxySceneDelegate : NSProxy
@property(strong, nonatomic) NSMutableArray<NSString *> *forwardedSelectors;
- (instancetype)initProxy;
@end
@implementation FIRTestProxySceneDelegate
- (instancetype)initProxy {
  _forwardedSelectors = [[NSMutableArray alloc] init];
  return self;
}
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel {
  if (@available(iOS 13.0, tvOS 13.0, *)) {
    return [FIRSAMSceneDelegate instanceMethodSignatureForSelector:sel];
  }
  return nil;
}
- (void)forwardInvocation:(NSInvocation *)invocation {
  __unsafe_unretained id arg0 = nil;
  __unsafe_unretained id arg1 = nil;
  [invocation getArgument:&arg0 atIndex:2];
  [invocation getArgument:&arg1 atIndex:3];
  [_forwardedSelectors
      addObject:[NSString
                    stringWithFormat:@"%s|%p|%p", sel_getName(invocation.selector), arg0, arg1]];
}
@end

// 6. Subclass [super ...] chain and sibling isolation hierarchy.
API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRTestBaseSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(assign, nonatomic) NSInteger baseOpenURLCount;
@end
@implementation FIRTestBaseSceneDelegate
- (void)scene:(UIScene *)scene
    openURLContexts:(NSSet<UIOpenURLContext *> *)URLContexts API_AVAILABLE(ios(13.0), tvos(13.0)) {
  (void)scene;
  (void)URLContexts;
  _baseOpenURLCount++;
}
@end

API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRTestOverridingSubSceneDelegate : FIRTestBaseSceneDelegate
@property(assign, nonatomic) NSInteger subOpenURLCount;
@end
@implementation FIRTestOverridingSubSceneDelegate
- (void)scene:(UIScene *)scene
    openURLContexts:(NSSet<UIOpenURLContext *> *)URLContexts API_AVAILABLE(ios(13.0), tvos(13.0)) {
  _subOpenURLCount++;
  [super scene:scene openURLContexts:URLContexts];
}
@end

API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRTestInheritingSubSceneDelegate : FIRTestBaseSceneDelegate
@end
@implementation FIRTestInheritingSubSceneDelegate
@end

API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRTestSiblingSubSceneDelegate : FIRTestBaseSceneDelegate
@end
@implementation FIRTestSiblingSubSceneDelegate
@end

// 7. Synchronous SceneDelegate -> AppDelegate bridge test classes.
@interface FIRTestBridgeAppDelegate : UIResponder <UIApplicationDelegate>
@property(assign, nonatomic) NSInteger openURLCount;
@end
@implementation FIRTestBridgeAppDelegate
- (BOOL)application:(UIApplication *)app
            openURL:(NSURL *)url
            options:(NSDictionary<UIApplicationOpenURLOptionsKey, id> *)options {
  (void)app;
  (void)url;
  (void)options;
  _openURLCount++;
  return YES;
}
@end

API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRTestBridgingSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(strong, nonatomic) id bridgeTarget;
@property(assign, nonatomic) BOOL invokeBaseObserverIMPDirectly;
@end
@implementation FIRTestBridgingSceneDelegate
- (void)scene:(UIScene *)scene
    willConnectToSession:(UISceneSession *)session
                 options:(UISceneConnectionOptions *)connectionOptions
    API_AVAILABLE(ios(13.0), tvos(13.0)) {
  (void)session;
  if (connectionOptions.URLContexts.count > 0) {
    [self scene:scene openURLContexts:connectionOptions.URLContexts];
  }
}
- (void)scene:(UIScene *)scene
    openURLContexts:(NSSet<UIOpenURLContext *> *)URLContexts API_AVAILABLE(ios(13.0), tvos(13.0)) {
  (void)scene;
  for (UIOpenURLContext *ctx in URLContexts) {
    if (_bridgeTarget != nil && ctx.URL != nil) {
      if (_invokeBaseObserverIMPDirectly) {
        IMP imp = class_getMethodImplementation([FIRTestBridgeAppDelegate class],
                                                @selector(application:openURL:options:));
        ((firebase::util::AppDelegateApplicationOpenUrlOptionsFunc)imp)(
            _bridgeTarget, @selector(application:openURL:options:),
            [UIApplication sharedApplication], ctx.URL, @{});
      } else {
        [_bridgeTarget application:[UIApplication sharedApplication] openURL:ctx.URL options:@{}];
      }
    }
  }
}
@end

// 8. Base class for GUL_ and NSKVONotifying_GUL_ proxy inspection tests.
API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRTestGULBaseSceneDelegate : UIResponder <UIWindowSceneDelegate>
@end
@implementation FIRTestGULBaseSceneDelegate
- (void)scene:(UIScene *)scene
    openURLContexts:(NSSet<UIOpenURLContext *> *)URLContexts API_AVAILABLE(ios(13.0), tvos(13.0)) {
  (void)scene;
  (void)URLContexts;
}
@end

// 9. Path 3 AppDelegate scene configuration discovery test classes.
@interface FIRTestFakeSceneConfiguration : NSObject
@property(assign, nonatomic) Class delegateClass;
@end
@implementation FIRTestFakeSceneConfiguration
@end

API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRTestDynamicConfiguredSceneDelegate : UIResponder <UIWindowSceneDelegate>
@end
@implementation FIRTestDynamicConfiguredSceneDelegate
@end

API_AVAILABLE(ios(13.0), tvos(13.0))
@interface FIRTestSceneConfiguringAppDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation FIRTestSceneConfiguringAppDelegate
- (UISceneConfiguration *)application:(UIApplication *)application
    configurationForConnectingSceneSession:(UISceneSession *)connectingSceneSession
                                   options:(UISceneConnectionOptions *)options
    API_AVAILABLE(ios(13.0), tvos(13.0)) {
  (void)application;
  (void)connectingSceneSession;
  (void)options;
  FIRTestFakeSceneConfiguration *config = [[FIRTestFakeSceneConfiguration alloc] init];
  config.delegateClass = [FIRTestDynamicConfiguredSceneDelegate class];
  return (UISceneConfiguration *)config;
}
@end

static void FIRTestDummyGULSceneOpenURL(id self, SEL _cmd, id scene, id contexts) {
  (void)self;
  (void)_cmd;
  (void)scene;
  (void)contexts;
}

static BOOL FIRTestDummyGULAppOpenURL(id self, SEL _cmd, UIApplication *app, NSURL *url,
                                      NSDictionary *options) {
  (void)self;
  (void)_cmd;
  (void)app;
  (void)url;
  (void)options;
  return YES;
}

static Class EnsureMockGULClass(const char *class_name, SEL donor_sel, IMP donor_imp,
                                const char *types) {
  Class cls = objc_getClass(class_name);
  if (cls == Nil) {
    cls = objc_allocateClassPair([NSObject class], class_name, 0);
    class_addMethod(cls, donor_sel, donor_imp, types);
    objc_registerClassPair(cls);
  }
  return cls;
}

@interface SceneDelegateSwizzlingTests : XCTestCase
@end

@implementation SceneDelegateSwizzlingTests

- (void)setUp {
  [super setUp];
  firebase::util::internal::ResetSceneDelegateStateForTesting();
}

- (void)tearDown {
  firebase::util::internal::ResetSceneDelegateStateForTesting();
  [super tearDown];
}

- (void)testColdLaunchBufferingBypassesDedupAndReplaysOnce {
  if (@available(iOS 13.0, tvOS 13.0, *)) {
    firebase::util::internal::ProcessSceneDelegateClassForTesting(
        [FIRTestStandardSceneDelegate class]);

    __block BOOL isReady = NO;
    __block NSInteger urlAttempts = 0;
    __block NSInteger urlConsumed = 0;
    __block NSInteger activityAttempts = 0;
    __block NSInteger activityConsumed = 0;
    __block NSURL *deliveredURL = nil;
    __block NSUserActivity *deliveredActivity = nil;

    firebase::util::SceneEventHandler handler;
    handler.name = "mock_analytics";
    handler.on_open_url = ^bool(NSURL *url, bool is_cold_launch, bool gul_scene_proxy_active) {
      (void)gul_scene_proxy_active;
      XCTAssertTrue(is_cold_launch);
      urlAttempts++;
      if (!isReady) return false;
      deliveredURL = url;
      urlConsumed++;
      return true;
    };
    handler.on_continue_user_activity = ^bool(NSUserActivity *activity, bool is_cold_launch) {
      XCTAssertTrue(is_cold_launch);
      activityAttempts++;
      if (!isReady) return false;
      deliveredActivity = activity;
      activityConsumed++;
      return true;
    };
    firebase::util::RegisterSceneEventHandler(handler);

    FIRTestStandardSceneDelegate *delegate = [[FIRTestStandardSceneDelegate alloc] init];
    FIRTestFakeScene *scene = [[FIRTestFakeScene alloc] init];
    FIRTestFakeSceneSession *session = [[FIRTestFakeSceneSession alloc] init];
    FIRTestFakeOpenURLContext *ctx = [[FIRTestFakeOpenURLContext alloc] init];
    NSURL *expectedURL = [NSURL URLWithString:@"https://example.com/cold?utm_campaign=launch"];
    ctx.URL = expectedURL;

    NSURL *expectedWebpageURL = [NSURL URLWithString:@"https://example.com/universal"];
    NSURL *expectedReferrerURL = [NSURL URLWithString:@"https://referrer.example.com/source"];
    NSUserActivity *webActivity =
        [[NSUserActivity alloc] initWithActivityType:NSUserActivityTypeBrowsingWeb];
    webActivity.webpageURL = expectedWebpageURL;
    webActivity.referrerURL = expectedReferrerURL;
    webActivity.userInfo = @{@"secret" : @"payload"};

    FIRTestFakeSceneConnectionOptions *options = [[FIRTestFakeSceneConnectionOptions alloc] init];
    options.URLContexts = [NSSet setWithObject:ctx];
    options.userActivities = [NSSet setWithObject:webActivity];

    [delegate scene:(UIScene *)scene
        willConnectToSession:(UISceneSession *)session
                     options:(UISceneConnectionOptions *)options];

    XCTAssertEqual(delegate.willConnectCount, 1);
    XCTAssertEqual(urlAttempts, 1);
    XCTAssertEqual(urlConsumed, 0);
    XCTAssertEqual(activityAttempts, 1);
    XCTAssertEqual(activityConsumed, 0);

    // Flushing immediately (within 500 ms dedup window) must bypass dedup cache and deliver once.
    isReady = YES;
    firebase::util::FlushPendingColdLaunchSceneEventsForHandler("mock_analytics");
    XCTAssertEqual(urlConsumed, 1);
    XCTAssertEqual(activityConsumed, 1);
    XCTAssertEqualObjects(deliveredURL.absoluteString, expectedURL.absoluteString);
    XCTAssertNotNil(deliveredActivity);
    XCTAssertTrue(deliveredActivity != webActivity);
    XCTAssertEqualObjects(deliveredActivity.activityType, NSUserActivityTypeBrowsingWeb);
    XCTAssertEqualObjects(deliveredActivity.webpageURL.absoluteString,
                          expectedWebpageURL.absoluteString);
    XCTAssertEqualObjects(deliveredActivity.referrerURL.absoluteString,
                          expectedReferrerURL.absoluteString);
    XCTAssertEqual(deliveredActivity.userInfo.count, (NSUInteger)0);

    // Subsequent flushes must be no-ops (retired on first successful flush).
    firebase::util::FlushPendingColdLaunchSceneEventsForHandler("mock_analytics");
    XCTAssertEqual(urlConsumed, 1);
    XCTAssertEqual(activityConsumed, 1);
  }
}

- (void)testImmediatePostWillConnectWarmDuplicateIsSuppressed {
  if (@available(iOS 13.0, tvOS 13.0, *)) {
    firebase::util::internal::ProcessSceneDelegateClassForTesting(
        [FIRTestStandardSceneDelegate class]);

    __block NSMutableArray<NSString *> *deliveredURLs = [[NSMutableArray alloc] init];
    firebase::util::SceneEventHandler handler;
    handler.name = "dedup_mock";
    handler.on_open_url = ^bool(NSURL *url, bool is_cold_launch, bool gul_scene_proxy_active) {
      (void)is_cold_launch;
      (void)gul_scene_proxy_active;
      [deliveredURLs addObject:url.absoluteString ?: @""];
      return true;
    };
    firebase::util::RegisterSceneEventHandler(handler);

    FIRTestStandardSceneDelegate *delegate = [[FIRTestStandardSceneDelegate alloc] init];
    FIRTestFakeScene *scene = [[FIRTestFakeScene alloc] init];
    FIRTestFakeSceneSession *session = [[FIRTestFakeSceneSession alloc] init];

    FIRTestFakeOpenURLContext *ctxA = [[FIRTestFakeOpenURLContext alloc] init];
    ctxA.URL = [NSURL URLWithString:@"https://example.com/cold-dup-a"];
    FIRTestFakeSceneConnectionOptions *options = [[FIRTestFakeSceneConnectionOptions alloc] init];
    options.URLContexts = [NSSet setWithObject:ctxA];

    [delegate scene:(UIScene *)scene
        willConnectToSession:(UISceneSession *)session
                     options:(UISceneConnectionOptions *)options];
    XCTAssertEqualObjects(deliveredURLs, @[ @"https://example.com/cold-dup-a" ]);

    // Immediate warm callback with the same URL must be suppressed by SceneEventDedupCache.
    [delegate scene:(UIScene *)scene
        openURLContexts:(NSSet<UIOpenURLContext *> *)[NSSet setWithObject:ctxA]];
    XCTAssertEqualObjects(deliveredURLs, @[ @"https://example.com/cold-dup-a" ]);

    // Distinct warm URL must still dispatch immediately.
    FIRTestFakeOpenURLContext *ctxB = [[FIRTestFakeOpenURLContext alloc] init];
    ctxB.URL = [NSURL URLWithString:@"https://example.com/warm-distinct-b"];
    [delegate scene:(UIScene *)scene
        openURLContexts:(NSSet<UIOpenURLContext *> *)[NSSet setWithObject:ctxB]];
    XCTAssertEqualObjects(
        deliveredURLs,
        (@[ @"https://example.com/cold-dup-a", @"https://example.com/warm-distinct-b" ]));
  }
}

- (void)testWarmCallbacksAllowRetapsAndFilterNonWebActivities {
  if (@available(iOS 13.0, tvOS 13.0, *)) {
    firebase::util::internal::ProcessSceneDelegateClassForTesting(
        [FIRTestStandardSceneDelegate class]);

    __block NSInteger urlCount = 0;
    __block NSInteger activityCount = 0;
    __block NSURL *deliveredURL = nil;
    __block NSUserActivity *deliveredActivity = nil;
    firebase::util::SceneEventHandler handler;
    handler.name = "warm_mock";
    handler.on_open_url = ^bool(NSURL *url, bool is_cold_launch, bool gul_scene_proxy_active) {
      (void)gul_scene_proxy_active;
      XCTAssertFalse(is_cold_launch);
      deliveredURL = url;
      urlCount++;
      return true;
    };
    handler.on_continue_user_activity = ^bool(NSUserActivity *activity, bool is_cold_launch) {
      XCTAssertFalse(is_cold_launch);
      deliveredActivity = activity;
      activityCount++;
      return true;
    };
    firebase::util::RegisterSceneEventHandler(handler);

    FIRTestStandardSceneDelegate *delegate = [[FIRTestStandardSceneDelegate alloc] init];
    FIRTestFakeScene *scene = [[FIRTestFakeScene alloc] init];
    FIRTestFakeOpenURLContext *ctx = [[FIRTestFakeOpenURLContext alloc] init];
    NSURL *expectedWarmURL = [NSURL URLWithString:@"myapp://warm-retap"];
    ctx.URL = expectedWarmURL;
    NSSet *contexts = [NSSet setWithObject:ctx];

    // Two consecutive warm URL deliveries within 100 ms must both fire.
    [delegate scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)contexts];
    [delegate scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)contexts];
    XCTAssertEqual(urlCount, 2);
    XCTAssertEqualObjects(deliveredURL.absoluteString, expectedWarmURL.absoluteString);

    // Valid web activity delivers detached snapshot; non-web and URL-less web activities are
    // ignored.
    NSURL *expectedWebpageURL = [NSURL URLWithString:@"https://example.com/valid"];
    NSURL *expectedReferrerURL = [NSURL URLWithString:@"https://referrer.example.com/warm"];
    NSUserActivity *validWeb =
        [[NSUserActivity alloc] initWithActivityType:NSUserActivityTypeBrowsingWeb];
    validWeb.webpageURL = expectedWebpageURL;
    validWeb.referrerURL = expectedReferrerURL;
    validWeb.userInfo = @{@"secret" : @"warm-payload"};
    NSUserActivity *nonWeb = [[NSUserActivity alloc] initWithActivityType:@"com.example.handoff"];
    nonWeb.webpageURL = [NSURL URLWithString:@"https://example.com/ignored"];
    NSUserActivity *urlLessWeb =
        [[NSUserActivity alloc] initWithActivityType:NSUserActivityTypeBrowsingWeb];

    [delegate scene:(UIScene *)scene continueUserActivity:validWeb];
    [delegate scene:(UIScene *)scene continueUserActivity:nonWeb];
    [delegate scene:(UIScene *)scene continueUserActivity:urlLessWeb];
    XCTAssertEqual(activityCount, 1);
    XCTAssertNotNil(deliveredActivity);
    XCTAssertTrue(deliveredActivity != validWeb);
    XCTAssertEqualObjects(deliveredActivity.activityType, NSUserActivityTypeBrowsingWeb);
    XCTAssertEqualObjects(deliveredActivity.webpageURL.absoluteString,
                          expectedWebpageURL.absoluteString);
    XCTAssertEqualObjects(deliveredActivity.referrerURL.absoluteString,
                          expectedReferrerURL.absoluteString);
    XCTAssertEqual(deliveredActivity.userInfo.count, (NSUInteger)0);
  }
}

- (void)testWillConnectSelfForwardingDispatchesOnce {
  if (@available(iOS 13.0, tvOS 13.0, *)) {
    firebase::util::internal::ProcessSceneDelegateClassForTesting(
        [FIRTestSelfForwardingSceneDelegate class]);

    __block NSInteger urlCount = 0;
    __block NSInteger activityCount = 0;
    firebase::util::SceneEventHandler handler;
    handler.name = "self_forward_mock";
    handler.on_open_url = ^bool(NSURL *url, bool is_cold_launch, bool gul_scene_proxy_active) {
      (void)url;
      (void)is_cold_launch;
      (void)gul_scene_proxy_active;
      urlCount++;
      return true;
    };
    handler.on_continue_user_activity = ^bool(NSUserActivity *activity, bool is_cold_launch) {
      (void)activity;
      (void)is_cold_launch;
      activityCount++;
      return true;
    };
    firebase::util::RegisterSceneEventHandler(handler);

    FIRTestSelfForwardingSceneDelegate *delegate =
        [[FIRTestSelfForwardingSceneDelegate alloc] init];
    FIRTestFakeScene *scene = [[FIRTestFakeScene alloc] init];
    FIRTestFakeSceneSession *session = [[FIRTestFakeSceneSession alloc] init];
    FIRTestFakeOpenURLContext *ctx = [[FIRTestFakeOpenURLContext alloc] init];
    ctx.URL = [NSURL URLWithString:@"https://example.com/self-forward"];
    NSUserActivity *webActivity =
        [[NSUserActivity alloc] initWithActivityType:NSUserActivityTypeBrowsingWeb];
    webActivity.webpageURL = [NSURL URLWithString:@"https://example.com/self-activity"];

    FIRTestFakeSceneConnectionOptions *options = [[FIRTestFakeSceneConnectionOptions alloc] init];
    options.URLContexts = [NSSet setWithObject:ctx];
    options.userActivities = [NSSet setWithObject:webActivity];

    [delegate scene:(UIScene *)scene
        willConnectToSession:(UISceneSession *)session
                     options:(UISceneConnectionOptions *)options];

    XCTAssertEqual(delegate.openURLCount, 1);
    XCTAssertEqual(delegate.continueActivityCount, 1);
    XCTAssertEqual(urlCount, 1);
    XCTAssertEqual(activityCount, 1);
  }
}

- (void)testMissingSelectorAdditionViaFIRSAMSceneDelegate {
  if (@available(iOS 13.0, tvOS 13.0, *)) {
    firebase::util::internal::ProcessSceneDelegateClassForTesting(
        [FIRTestMinimalSceneDelegate class]);

    FIRTestMinimalSceneDelegate *delegate = [[FIRTestMinimalSceneDelegate alloc] init];
    XCTAssertTrue([delegate respondsToSelector:@selector(scene:willConnectToSession:options:)]);
    XCTAssertTrue([delegate respondsToSelector:@selector(scene:openURLContexts:)]);
    XCTAssertTrue([delegate respondsToSelector:@selector(scene:continueUserActivity:)]);

    __block NSInteger urlCount = 0;
    firebase::util::SceneEventHandler handler;
    handler.name = "minimal_mock";
    handler.on_open_url = ^bool(NSURL *url, bool is_cold_launch, bool gul_scene_proxy_active) {
      (void)url;
      (void)is_cold_launch;
      (void)gul_scene_proxy_active;
      urlCount++;
      return true;
    };
    firebase::util::RegisterSceneEventHandler(handler);

    FIRTestFakeScene *scene = [[FIRTestFakeScene alloc] init];
    FIRTestFakeOpenURLContext *ctx = [[FIRTestFakeOpenURLContext alloc] init];
    ctx.URL = [NSURL URLWithString:@"myapp://minimal"];
    [delegate scene:(UIScene *)scene
        openURLContexts:(NSSet<UIOpenURLContext *> *)[NSSet setWithObject:ctx]];
    XCTAssertEqual(urlCount, 1);
  }
}

- (void)testFastForwardingAndNSProxyForwardInvocation {
  if (@available(iOS 13.0, tvOS 13.0, *)) {
    firebase::util::internal::ProcessSceneDelegateClassForTesting(
        [FIRTestFastForwardingSceneDelegate class]);
    firebase::util::internal::ProcessSceneDelegateClassForTesting(
        [FIRTestInvocationSceneDelegate class]);
    firebase::util::internal::ProcessSceneDelegateClassForTesting(
        [FIRTestProxySceneDelegate class]);

    __block NSInteger urlCount = 0;
    firebase::util::SceneEventHandler handler;
    handler.name = "forwarding_mock";
    handler.on_open_url = ^bool(NSURL *url, bool is_cold_launch, bool gul_scene_proxy_active) {
      (void)url;
      (void)is_cold_launch;
      (void)gul_scene_proxy_active;
      urlCount++;
      return true;
    };
    firebase::util::RegisterSceneEventHandler(handler);

    FIRTestFakeScene *scene = [[FIRTestFakeScene alloc] init];
    FIRTestFakeOpenURLContext *ctx = [[FIRTestFakeOpenURLContext alloc] init];
    ctx.URL = [NSURL URLWithString:@"https://example.com/forward"];
    NSSet *contexts = [NSSet setWithObject:ctx];

    // 1. Fast forwarding via forwardingTargetForSelector:.
    FIRTestFastForwardingSceneDelegate *fastDelegate =
        [[FIRTestFastForwardingSceneDelegate alloc] init];
    FIRTestFastForwardTarget *target = [[FIRTestFastForwardTarget alloc] init];
    fastDelegate.forwardTarget = target;
    [fastDelegate scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)contexts];
    XCTAssertEqual(target.openURLCount, 1);
    XCTAssertEqual(target.lastScene, scene);
    XCTAssertEqual(target.lastContexts, contexts);
    XCTAssertEqual(urlCount, 1);

    // 2. NSObject forwardInvocation: fallback.
    FIRTestInvocationSceneDelegate *invDelegate = [[FIRTestInvocationSceneDelegate alloc] init];
    [invDelegate scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)contexts];
    NSString *expectedEntry =
        [NSString stringWithFormat:@"scene:openURLContexts:|%p|%p", scene, contexts];
    XCTAssertEqualObjects(invDelegate.forwardedSelectors, @[ expectedEntry ]);
    XCTAssertEqual(urlCount, 2);

    // 3. NSProxy forwardInvocation: fallback (safe without NSObject -methodForSelector:).
    FIRTestProxySceneDelegate *proxyDelegate = [[FIRTestProxySceneDelegate alloc] initProxy];
    [(id<UISceneDelegate>)proxyDelegate scene:(UIScene *)scene
                              openURLContexts:(NSSet<UIOpenURLContext *> *)contexts];
    XCTAssertEqualObjects(proxyDelegate.forwardedSelectors, @[ expectedEntry ]);
    XCTAssertEqual(urlCount, 3);
  }
}

- (void)testSubclassSuperChainAndSiblingIsolation {
  if (@available(iOS 13.0, tvOS 13.0, *)) {
    SEL sel = @selector(scene:openURLContexts:);
    IMP originalBaseImp = class_getMethodImplementation([FIRTestBaseSceneDelegate class], sel);

    // Swizzle inheriting and overriding subclasses without swizzling Base or Sibling.
    firebase::util::internal::ProcessSceneDelegateClassForTesting(
        [FIRTestInheritingSubSceneDelegate class]);
    firebase::util::internal::ProcessSceneDelegateClassForTesting(
        [FIRTestOverridingSubSceneDelegate class]);

    // Sibling and Base must remain untouched.
    XCTAssertEqual(class_getMethodImplementation([FIRTestSiblingSubSceneDelegate class], sel),
                   originalBaseImp);

    __block NSInteger urlCount = 0;
    firebase::util::SceneEventHandler handler;
    handler.name = "subclass_mock";
    handler.on_open_url = ^bool(NSURL *url, bool is_cold_launch, bool gul_scene_proxy_active) {
      (void)url;
      (void)is_cold_launch;
      (void)gul_scene_proxy_active;
      urlCount++;
      return true;
    };
    firebase::util::RegisterSceneEventHandler(handler);

    FIRTestFakeScene *scene = [[FIRTestFakeScene alloc] init];
    FIRTestFakeOpenURLContext *ctx = [[FIRTestFakeOpenURLContext alloc] init];
    ctx.URL = [NSURL URLWithString:@"https://example.com/subclass"];
    NSSet *contexts = [NSSet setWithObject:ctx];

    // Unswizzled sibling does not trigger Firebase handler.
    FIRTestSiblingSubSceneDelegate *sibling = [[FIRTestSiblingSubSceneDelegate alloc] init];
    [sibling scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)contexts];
    XCTAssertEqual(sibling.baseOpenURLCount, 1);
    XCTAssertEqual(urlCount, 0);

    // Overriding subclass calling [super ...] fires Firebase once with zero recursion.
    FIRTestOverridingSubSceneDelegate *sub = [[FIRTestOverridingSubSceneDelegate alloc] init];
    [sub scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)contexts];
    XCTAssertEqual(sub.subOpenURLCount, 1);
    XCTAssertEqual(sub.baseOpenURLCount, 1);
    XCTAssertEqual(urlCount, 1);

    // Now swizzle Base too and re-invoke OverridingSub: still fires Firebase exactly once.
    firebase::util::internal::ProcessSceneDelegateClassForTesting([FIRTestBaseSceneDelegate class]);
    [sub scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)contexts];
    XCTAssertEqual(sub.subOpenURLCount, 2);
    XCTAssertEqual(sub.baseOpenURLCount, 2);
    XCTAssertEqual(urlCount, 2);
  }
}

- (void)testSynchronousAppDelegateBridgeDeduplication {
  if (@available(iOS 13.0, tvOS 13.0, *)) {
    firebase::util::internal::ProcessSceneDelegateClassForTesting(
        [FIRTestBridgingSceneDelegate class]);
    firebase::util::internal::HookAppDelegateObserversForTesting([FIRTestBridgeAppDelegate class]);

    // Non-scene AppDelegates must never receive a synthesized scene configuration selector.
    XCTAssertFalse([FIRTestBridgeAppDelegate
        instancesRespondToSelector:
            @selector(application:configurationForConnectingSceneSession:options:)]);

    __block NSInteger urlCount = 0;
    firebase::util::SceneEventHandler handler;
    handler.name = "bridge_mock";
    handler.on_open_url = ^bool(NSURL *url, bool is_cold_launch, bool gul_scene_proxy_active) {
      (void)url;
      (void)is_cold_launch;
      (void)gul_scene_proxy_active;
      urlCount++;
      return true;
    };
    firebase::util::RegisterSceneEventHandler(handler);

    FIRTestFakeScene *scene = [[FIRTestFakeScene alloc] init];
    FIRTestFakeSceneSession *session = [[FIRTestFakeSceneSession alloc] init];
    FIRTestFakeOpenURLContext *ctx = [[FIRTestFakeOpenURLContext alloc] init];
    ctx.URL = [NSURL URLWithString:@"https://example.com/bridge-no-gul"];
    NSSet *contexts = [NSSet setWithObject:ctx];

    // Without GULAppDelegateSwizzler active on AppDelegate, SceneDelegate must NOT suppress.
    FIRTestBridgeAppDelegate *plainAppDelegate = [[FIRTestBridgeAppDelegate alloc] init];
    FIRTestBridgingSceneDelegate *sceneDelegate = [[FIRTestBridgingSceneDelegate alloc] init];
    sceneDelegate.bridgeTarget = plainAppDelegate;
    sceneDelegate.invokeBaseObserverIMPDirectly = NO;
    [sceneDelegate scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)contexts];
    XCTAssertEqual(plainAppDelegate.openURLCount, 1);
    XCTAssertEqual(urlCount, 1);

    // With GULAppDelegateSwizzler donor IMP installed on a GUL_* subclass, suppress both
    // direct scene:openURLContexts: and nested willConnectToSession: -> openURLContexts: chains.
    SEL appOpenSel = @selector(application:openURL:options:);
    Class gulAppSwizzler = EnsureMockGULClass("GULAppDelegateSwizzler", appOpenSel,
                                              (IMP)FIRTestDummyGULAppOpenURL, "B@:@@@");
    Method donorMethod = class_getInstanceMethod(gulAppSwizzler, appOpenSel);
    IMP donorImp = method_getImplementation(donorMethod);
    const char *types = method_getTypeEncoding(donorMethod);

    const char *gulAppSubName = "GUL_FIRTestBridgeAppDelegate";
    Class gulAppSub = objc_getClass(gulAppSubName);
    if (gulAppSub == Nil) {
      gulAppSub = objc_allocateClassPair([FIRTestBridgeAppDelegate class], gulAppSubName, 0);
      class_addMethod(gulAppSub, appOpenSel, donorImp, types);
      objc_registerClassPair(gulAppSub);
    }

    FIRTestBridgeAppDelegate *gulAppDelegate = [[gulAppSub alloc] init];
    sceneDelegate.bridgeTarget = gulAppDelegate;
    sceneDelegate.invokeBaseObserverIMPDirectly = YES;

    ctx.URL = [NSURL URLWithString:@"https://example.com/bridge-with-gul-warm"];
    [sceneDelegate scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)contexts];
    XCTAssertEqual(urlCount, 1);

    FIRTestFakeSceneConnectionOptions *options = [[FIRTestFakeSceneConnectionOptions alloc] init];
    FIRTestFakeOpenURLContext *coldCtx = [[FIRTestFakeOpenURLContext alloc] init];
    coldCtx.URL = [NSURL URLWithString:@"https://example.com/bridge-with-gul-cold"];
    options.URLContexts = [NSSet setWithObject:coldCtx];
    [sceneDelegate scene:(UIScene *)scene
        willConnectToSession:(UISceneSession *)session
                     options:(UISceneConnectionOptions *)options];
    XCTAssertEqual(urlCount, 1);
  }
}

- (void)testAppDelegateConfigurationObserverAutoSwizzlesReturnedDelegateClass {
  if (@available(iOS 13.0, tvOS 13.0, *)) {
    XCTAssertFalse([FIRTestDynamicConfiguredSceneDelegate
        instancesRespondToSelector:@selector(scene:openURLContexts:)]);

    firebase::util::internal::HookAppDelegateObserversForTesting(
        [FIRTestSceneConfiguringAppDelegate class]);

    FIRTestSceneConfiguringAppDelegate *appDelegate =
        [[FIRTestSceneConfiguringAppDelegate alloc] init];
    FIRTestFakeSceneSession *session = [[FIRTestFakeSceneSession alloc] init];
    FIRTestFakeSceneConnectionOptions *options = [[FIRTestFakeSceneConnectionOptions alloc] init];

    UISceneConfiguration *config = [appDelegate application:[UIApplication sharedApplication]
                     configurationForConnectingSceneSession:(UISceneSession *)session
                                                    options:(UISceneConnectionOptions *)options];
    XCTAssertEqual(config.delegateClass, [FIRTestDynamicConfiguredSceneDelegate class]);
    XCTAssertTrue([FIRTestDynamicConfiguredSceneDelegate
        instancesRespondToSelector:@selector(scene:openURLContexts:)]);

    __block NSURL *deliveredURL = nil;
    __block NSInteger urlCount = 0;
    firebase::util::SceneEventHandler handler;
    handler.name = "path3_config_mock";
    handler.on_open_url = ^bool(NSURL *url, bool is_cold_launch, bool gul_scene_proxy_active) {
      (void)is_cold_launch;
      (void)gul_scene_proxy_active;
      deliveredURL = url;
      urlCount++;
      return true;
    };
    firebase::util::RegisterSceneEventHandler(handler);

    FIRTestDynamicConfiguredSceneDelegate *dynamicDelegate =
        [[FIRTestDynamicConfiguredSceneDelegate alloc] init];
    FIRTestFakeScene *scene = [[FIRTestFakeScene alloc] init];
    FIRTestFakeOpenURLContext *ctx = [[FIRTestFakeOpenURLContext alloc] init];
    NSURL *expectedURL = [NSURL URLWithString:@"https://example.com/path3-configured"];
    ctx.URL = expectedURL;
    [dynamicDelegate scene:(UIScene *)scene
           openURLContexts:(NSSet<UIOpenURLContext *> *)[NSSet setWithObject:ctx]];
    XCTAssertEqual(urlCount, 1);
    XCTAssertEqualObjects(deliveredURL.absoluteString, expectedURL.absoluteString);
  }
}

- (void)testGULAndKVOOverGULSceneProxyInspection {
  if (@available(iOS 13.0, tvOS 13.0, *)) {
    SEL sel = @selector(scene:openURLContexts:);
    Class gulSceneSwizzler = EnsureMockGULClass("GULSceneDelegateSwizzler", sel,
                                                (IMP)FIRTestDummyGULSceneOpenURL, "v@:@@");
    Method donorMethod = class_getInstanceMethod(gulSceneSwizzler, sel);
    IMP donorImp = method_getImplementation(donorMethod);
    const char *types = method_getTypeEncoding(donorMethod);

    const char *gulWithProxyName = "GUL_FIRTestGULBaseSceneDelegate";
    Class gulWithProxy = objc_getClass(gulWithProxyName);
    if (gulWithProxy == Nil) {
      gulWithProxy =
          objc_allocateClassPair([FIRTestGULBaseSceneDelegate class], gulWithProxyName, 0);
      class_addMethod(gulWithProxy, sel, donorImp, types);
      objc_registerClassPair(gulWithProxy);
    }

    const char *kvoOverGULName = "NSKVONotifying_GUL_FIRTestGULBaseSceneDelegate";
    Class kvoOverGUL = objc_getClass(kvoOverGULName);
    if (kvoOverGUL == Nil) {
      kvoOverGUL = objc_allocateClassPair(gulWithProxy, kvoOverGULName, 0);
      objc_registerClassPair(kvoOverGUL);
    }

    const char *gulSharedWithoutSceneProxyName = "GUL_FIRTestSharedAppAndSceneDelegate";
    Class gulSharedWithoutSceneProxy = objc_getClass(gulSharedWithoutSceneProxyName);
    if (gulSharedWithoutSceneProxy == Nil) {
      gulSharedWithoutSceneProxy = objc_allocateClassPair([FIRTestGULBaseSceneDelegate class],
                                                          gulSharedWithoutSceneProxyName, 0);
      objc_registerClassPair(gulSharedWithoutSceneProxy);
    }

    // UnwrapBaseDelegateClass must peel NSKVONotifying_ -> GUL_ -> base class.
    XCTAssertEqual(firebase::util::internal::UnwrapBaseDelegateClassForTesting(kvoOverGUL),
                   [FIRTestGULBaseSceneDelegate class]);

    firebase::util::internal::ProcessSceneDelegateClassForTesting(kvoOverGUL);

    __block BOOL lastGULProxyFlag = NO;
    __block NSInteger invocations = 0;
    firebase::util::SceneEventHandler handler;
    handler.name = "gul_inspect_mock";
    handler.on_open_url = ^bool(NSURL *url, bool is_cold_launch, bool gul_scene_proxy_active) {
      (void)url;
      (void)is_cold_launch;
      lastGULProxyFlag = gul_scene_proxy_active;
      invocations++;
      return true;
    };
    firebase::util::RegisterSceneEventHandler(handler);

    IMP swizzledBaseImp = class_getMethodImplementation([FIRTestGULBaseSceneDelegate class], sel);
    FIRTestFakeScene *scene = [[FIRTestFakeScene alloc] init];
    FIRTestFakeOpenURLContext *ctx = [[FIRTestFakeOpenURLContext alloc] init];
    ctx.URL = [NSURL URLWithString:@"https://example.com/auth-redirect"];
    NSSet *contexts = [NSSet setWithObject:ctx];

    id gulInstance = [[gulWithProxy alloc] init];
    ((firebase::util::SceneDelegateOpenUrlContextsFunc)swizzledBaseImp)(
        gulInstance, sel, (UIScene *)scene, (NSSet<UIOpenURLContext *> *)contexts);
    XCTAssertEqual(invocations, 1);
    XCTAssertTrue(lastGULProxyFlag);

    id kvoOverGULInstance = [[kvoOverGUL alloc] init];
    ((firebase::util::SceneDelegateOpenUrlContextsFunc)swizzledBaseImp)(
        kvoOverGULInstance, sel, (UIScene *)scene, (NSSet<UIOpenURLContext *> *)contexts);
    XCTAssertEqual(invocations, 2);
    XCTAssertTrue(lastGULProxyFlag);

    // Shared AppDelegate+SceneDelegate with a GUL_* subclass lacking GULSceneDelegateSwizzler's
    // donor IMP must report gul_scene_proxy_active == false so Auth does not skip URL delivery.
    id sharedInstance = [[gulSharedWithoutSceneProxy alloc] init];
    ((firebase::util::SceneDelegateOpenUrlContextsFunc)swizzledBaseImp)(
        sharedInstance, sel, (UIScene *)scene, (NSSet<UIOpenURLContext *> *)contexts);
    XCTAssertEqual(invocations, 3);
    XCTAssertFalse(lastGULProxyFlag);
  }
}

- (void)testInfoPlistProxyOptOutConjunction {
  using firebase::util::internal::IsSceneDelegateProxyEnabledForInfoDictionary;

  // nil dictionary defaults to enabled.
  XCTAssertTrue(IsSceneDelegateProxyEnabledForInfoDictionary(nil));

  // All 9 combinations of {absent, @YES, @NO} for the two keys.
  NSArray *values = @[ [NSNull null], @YES, @NO ];
  for (id firebaseVal in values) {
    for (id gulVal in values) {
      NSMutableDictionary *dict = [[NSMutableDictionary alloc] init];
      if (firebaseVal != [NSNull null]) {
        dict[@"FirebaseAppDelegateProxyEnabled"] = firebaseVal;
      }
      if (gulVal != [NSNull null]) {
        dict[@"GoogleUtilitiesAppDelegateProxyEnabled"] = gulVal;
      }
      const bool expected = !([firebaseVal isEqual:@NO] || [gulVal isEqual:@NO]);
      XCTAssertEqual(IsSceneDelegateProxyEnabledForInfoDictionary(dict), expected);
    }
  }
}

@end

#endif  // FIREBASE_IOS_UISCENE_SUPPORTED
