/*
 * Copyright 2016 Google LLC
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

#include "app/src/util_ios.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "app/src/assert.h"
#include "app/src/include/firebase/internal/common.h"
#include "app/src/log.h"
#include "app/src/no_destructor.h"
#include "app/src/scene_event_policy.h"

#include <assert.h>
#include <stdlib.h>

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/message.h>
#import <objc/runtime.h>

#if FIREBASE_IOS_UISCENE_SUPPORTED
#include <os/lock.h>
#if FIREBASE_PLATFORM_IOS
#import <UserNotifications/UserNotifications.h>
#endif  // FIREBASE_PLATFORM_IOS
#endif  // FIREBASE_IOS_UISCENE_SUPPORTED

using firebase::GetLogLevel;
using firebase::kLogLevelDebug;

// Key used in Info.plist to specify a custom AppDelegate class name.
static NSString *const kFirebaseAppDelegateClassNameKey = @"FirebaseAppDelegateClassName";

#define MAX_PENDING_APP_DELEGATE_BLOCKS 8
#define MAX_SEEN_DELEGATE_CLASSES 32

static IMP g_original_setDelegate_imp = NULL;
static void (^g_pending_app_delegate_blocks[MAX_PENDING_APP_DELEGATE_BLOCKS])(Class) = {nil};
static int g_pending_block_count = 0;
static Class g_seen_delegate_classes[MAX_SEEN_DELEGATE_CLASSES] = {nil};
static int g_seen_delegate_classes_count = 0;

static void Firebase_setDelegate(id self, SEL _cmd, id<UIApplicationDelegate> delegate) {
  Class new_class = nil;
  if (delegate) {
    new_class = [delegate class];
    if (GetLogLevel() <= kLogLevelDebug)
      NSLog(@"Firebase: UIApplication setDelegate: called with class %s (Swizzled)",
            class_getName(new_class));
  } else {
    if (GetLogLevel() <= kLogLevelDebug)
      NSLog(@"Firebase: UIApplication setDelegate: called with nil delegate (Swizzled)");
  }

  if (new_class) {
    // 1. Superclass Check
    bool superclass_already_seen = false;
    Class current_super = class_getSuperclass(new_class);
    while (current_super) {
      for (int i = 0; i < g_seen_delegate_classes_count; i++) {
        if (g_seen_delegate_classes[i] == current_super) {
          superclass_already_seen = true;
          if (GetLogLevel() <= kLogLevelDebug)
            NSLog(@"Firebase: Delegate class %s has superclass %s which was already seen. Skipping "
                  @"processing for %s.",
                  class_getName(new_class), class_getName(current_super), class_getName(new_class));
          break;
        }
      }
      if (superclass_already_seen) break;
      current_super = class_getSuperclass(current_super);
    }

    if (!superclass_already_seen) {
      // 2. Direct Class Check (if no superclass was seen)
      bool direct_class_already_seen = false;
      for (int i = 0; i < g_seen_delegate_classes_count; i++) {
        if (g_seen_delegate_classes[i] == new_class) {
          direct_class_already_seen = true;
          if (GetLogLevel() <= kLogLevelDebug)
            NSLog(@"Firebase: Delegate class %s already seen directly. Skipping processing.",
                  class_getName(new_class));
          break;
        }
      }

      if (!direct_class_already_seen) {
        // 3. Process as New Class
        if (g_seen_delegate_classes_count < MAX_SEEN_DELEGATE_CLASSES) {
          g_seen_delegate_classes[g_seen_delegate_classes_count] = new_class;
          g_seen_delegate_classes_count++;
          if (GetLogLevel() <= kLogLevelDebug)
            NSLog(@"Firebase: Added new delegate class %s to seen list (total seen: %d).",
                  class_getName(new_class), g_seen_delegate_classes_count);

          if (g_pending_block_count > 0) {
            if (GetLogLevel() <= kLogLevelDebug)
              NSLog(@"Firebase: Executing %d pending block(s) for new delegate class: %s.",
                    g_pending_block_count, class_getName(new_class));
            for (int i = 0; i < g_pending_block_count; i++) {
              if (g_pending_app_delegate_blocks[i]) {
                g_pending_app_delegate_blocks[i](new_class);
                // Pending blocks persist to run for future new delegate classes.
              }
            }
          }
        } else {
          NSLog(@"Firebase Error: Exceeded MAX_SEEN_DELEGATE_CLASSES (%d). Cannot add new delegate "
                @"class %s or run pending blocks for it.",
                MAX_SEEN_DELEGATE_CLASSES, class_getName(new_class));
        }
      }
    }
  }

  // Call the original setDelegate: implementation
  if (g_original_setDelegate_imp) {
    ((void (*)(id, SEL, id<UIApplicationDelegate>))g_original_setDelegate_imp)(self, _cmd,
                                                                               delegate);
  } else {
    NSLog(@"Firebase Error: Original setDelegate: IMP not found, cannot call original method.");
  }
}

@implementation FIRSAMAppDelegate
- (BOOL)application:(UIApplication *)application
    didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
  return NO;
}
- (BOOL)application:(UIApplication *)application
              openURL:(NSURL *)url
    sourceApplication:(NSString *)sourceApplication
           annotation:(id)annotation {
  return NO;
}
- (BOOL)application:(UIApplication *)application
            openURL:(NSURL *)url
            options:(NSDictionary *)options {
  return NO;
}
- (void)applicationDidBecomeActive:(UIApplication *)application {
}
- (void)applicationDidEnterBackground:(UIApplication *)application {
}
- (void)application:(UIApplication *)application
    didRegisterForRemoteNotificationsWithDeviceToken:(NSData *)deviceToken {
}
- (void)application:(UIApplication *)application
    didFailToRegisterForRemoteNotificationsWithError:(NSError *)error {
}
- (void)application:(UIApplication *)application
    didReceiveRemoteNotification:(NSDictionary *)userInfo {
}
- (void)application:(UIApplication *)application
    didReceiveRemoteNotification:(NSDictionary *)userInfo
          fetchCompletionHandler:(void (^)(UIBackgroundFetchResult result))handler {
}
#if defined(__IPHONE_12_0) && __IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_12_0
- (BOOL)application:(UIApplication *)application
    continueUserActivity:(NSUserActivity *)userActivity
      restorationHandler:
          (void (^)(NSArray<id<UIUserActivityRestoring>> *restorationHandler))restorationHandler {
  return NO;
}
#else
- (BOOL)application:(UIApplication *)application
    continueUserActivity:(NSUserActivity *)userActivity
      restorationHandler:(void (^)(NSArray *))restorationHandler {
  return NO;
}
#endif  // defined(__IPHONE_12_0) && __IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_12_0
#if FIREBASE_IOS_UISCENE_SUPPORTED
- (UISceneConfiguration *)application:(UIApplication *)application
    configurationForConnectingSceneSession:(UISceneSession *)connectingSceneSession
                                   options:(UISceneConnectionOptions *)options
    API_AVAILABLE(ios(13.0), tvos(13.0)) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnonnull"
  return nil;
#pragma clang diagnostic pop
}
#endif  // FIREBASE_IOS_UISCENE_SUPPORTED
@end

#if FIREBASE_IOS_UISCENE_SUPPORTED
@implementation FIRSAMSceneDelegate
- (void)scene:(UIScene *)scene
    willConnectToSession:(UISceneSession *)session
                 options:(UISceneConnectionOptions *)connectionOptions {
}
- (void)scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)URLContexts {
}
- (void)scene:(UIScene *)scene continueUserActivity:(NSUserActivity *)userActivity {
}
@end
#endif  // FIREBASE_IOS_UISCENE_SUPPORTED

@implementation UIApplication (FirebaseAppDelegateSwizzling)

+ (void)load {
  static dispatch_once_t onceToken;
  dispatch_once(&onceToken, ^{
    NSString *appDelegateClassName =
        [[NSBundle mainBundle] objectForInfoDictionaryKey:kFirebaseAppDelegateClassNameKey];

    if (appDelegateClassName && [appDelegateClassName isKindOfClass:[NSString class]] &&
        appDelegateClassName.length > 0) {
      Class specificClass = NSClassFromString(appDelegateClassName);
      if (specificClass) {
        if (GetLogLevel() <= kLogLevelDebug)
          NSLog(@"Firebase: Info.plist key '%@' found. Targeting AppDelegate class: %@. Swizzling "
                @"of [UIApplication setDelegate:] will be skipped.",
                kFirebaseAppDelegateClassNameKey, appDelegateClassName);

        // Set this class as the sole "seen" delegate for Firebase processing.
        // g_seen_delegate_classes_count should be 0 here in +load, but clear just in case.
        for (int i = 0; i < g_seen_delegate_classes_count; i++) {
          g_seen_delegate_classes[i] = nil;
        }
        g_seen_delegate_classes[0] = specificClass;
        g_seen_delegate_classes_count = 1;
        if (GetLogLevel() <= kLogLevelDebug)
          NSLog(@"Firebase: %@ is now the only delegate class Firebase will initially process.",
                appDelegateClassName);

        // If there are already blocks pending (e.g., from other Firebase components' +load
        // methods), execute them now for the specified delegate. These blocks will remain in the
        // pending queue, mirroring the behavior of the original swizzled setDelegate: method which
        // also does not clear pending blocks after execution (as they might apply to future
        // delegates). In this Info.plist mode, however, Firebase won't process further setDelegate:
        // calls.
        if (g_pending_block_count > 0) {
          if (GetLogLevel() <= kLogLevelDebug)
            NSLog(@"Firebase: +load (Info.plist Mode) - Executing %d PENDING block(s) for "
                  @"specified delegate: %@. (Blocks are not removed from queue).",
                  g_pending_block_count, NSStringFromClass(specificClass));
          for (int i = 0; i < g_pending_block_count; i++) {
            if (g_pending_app_delegate_blocks[i]) {
              g_pending_app_delegate_blocks[i](specificClass);
            }
          }
          if (GetLogLevel() <= kLogLevelDebug)
            NSLog(@"Firebase: +load (Info.plist Mode) - Pending blocks executed for specific "
                  @"delegate.");
        }
        // Skip swizzling. g_original_setDelegate_imp remains NULL.
        return;
      } else {
        NSLog(@"Firebase Error: Info.plist key '%@' specifies class '%@', which was not found. "
              @"Proceeding with default swizzling.",
              kFirebaseAppDelegateClassNameKey, appDelegateClassName);
      }
    } else {
      if (appDelegateClassName) {  // Key is present but value is invalid (e.g., empty string or
                                   // wrong type).
        NSLog(@"Firebase Error: Info.plist key '%@' has an invalid value ('%@'). Proceeding "
              @"with default swizzling.",
              kFirebaseAppDelegateClassNameKey, appDelegateClassName);
      } else {  // Key is not present.
        // This is the default case, no special logging needed here beyond the swizzling log itself.
      }
    }

    // Standard behavior: Swizzle [UIApplication setDelegate:]
    if (GetLogLevel() <= kLogLevelDebug)
      NSLog(@"Firebase: Proceeding with swizzling of [UIApplication setDelegate:].");
    Class uiApplicationClass = [UIApplication class];
    SEL originalSelector = @selector(setDelegate:);
    Method originalMethod = class_getInstanceMethod(uiApplicationClass, originalSelector);

    if (!originalMethod) {
      NSLog(
          @"Firebase Error: Original [UIApplication setDelegate:] method not found for swizzling.");
      return;
    }

    IMP previousImp = method_setImplementation(originalMethod, (IMP)Firebase_setDelegate);
    if (previousImp) {
      g_original_setDelegate_imp = previousImp;
      if (GetLogLevel() <= kLogLevelDebug)
        NSLog(@"Firebase: Successfully swizzled [UIApplication setDelegate:] and stored original "
              @"IMP.");
    } else {
      NSLog(@"Firebase Error: Swizzled [UIApplication setDelegate:], but original IMP was NULL (or "
            @"method_setImplementation failed to return the previous IMP).");
    }
  });
}

@end

namespace firebase {
namespace util {

void RunOnAppDelegateClasses(void (^block)(Class)) {
  if (g_seen_delegate_classes_count > 0) {
    if (GetLogLevel() <= kLogLevelDebug)
      NSLog(@"Firebase: RunOnAppDelegateClasses executing block for %d already seen delegate "
            @"class(es).",
            g_seen_delegate_classes_count);
    for (int i = 0; i < g_seen_delegate_classes_count; i++) {
      if (g_seen_delegate_classes[i]) {  // Safety check
        block(g_seen_delegate_classes[i]);
      }
    }
  } else {
    if (GetLogLevel() <= kLogLevelDebug)
      NSLog(@"Firebase: RunOnAppDelegateClasses - no delegate classes seen yet. Block will be "
            @"queued for future delegates.");
  }

  // Always try to queue the block for any future new delegate classes.
  if (g_pending_block_count < MAX_PENDING_APP_DELEGATE_BLOCKS) {
    g_pending_app_delegate_blocks[g_pending_block_count] = [block copy];
    g_pending_block_count++;
    if (GetLogLevel() <= kLogLevelDebug)
      NSLog(@"Firebase: RunOnAppDelegateClasses - added block to pending list (total pending: %d). "
            @"This block will run on future new delegate classes.",
            g_pending_block_count);
  } else {
    NSLog(@"Firebase Error: RunOnAppDelegateClasses - pending block queue is full (max %d). Cannot "
          @"add new block for future execution. Discarding block.",
          MAX_PENDING_APP_DELEGATE_BLOCKS);
  }
}

NSDictionary *StringMapToNSDictionary(const std::map<std::string, std::string> &string_map) {
  NSMutableDictionary *dictionary = [[NSMutableDictionary alloc] init];
  for (auto &kv : string_map) {
    dictionary[[NSString stringWithUTF8String:kv.first.c_str()]] =
        [NSString stringWithUTF8String:kv.second.c_str()];
  }
  return dictionary;
}

NSDictionary *CharArrayMapToNSDictionary(const std::map<const char *, const char *> &string_map) {
  NSMutableDictionary *dictionary = [[NSMutableDictionary alloc] init];
  for (auto &kv : string_map) {
    dictionary[[NSString stringWithUTF8String:kv.first]] =
        [NSString stringWithUTF8String:kv.second];
  }
  return dictionary;
}

NSData *StringToNSData(const std::string &str) {
  return BytesToNSData(str.data(), static_cast<int>(str.length()));
}

NSData *BytesToNSData(const char *bytes, const int len) {
  return [NSData dataWithBytes:bytes length:len];
}

NSData *BytesToNSData(const unsigned char *bytes, const int len) {
  return [NSData dataWithBytes:bytes length:len];
}

std::string NSDataToString(NSData *data) {
  return std::string(static_cast<const char *>(data.bytes), data.length);
}

NSString *StringToNSString(const std::string &str) { return CStringToNSString(str.c_str()); }

NSString *CStringToNSString(const char *c_str) {
  return [NSString stringWithCString:c_str encoding:NSUTF8StringEncoding];
}

std::string NSStringToString(NSString *str) {
  return str ? std::string([str cStringUsingEncoding:NSUTF8StringEncoding]) : std::string();
}

NSMutableArray *StringVectorToNSMutableArray(const std::vector<std::string> &vector) {
  NSMutableArray<NSString *> *array = [[NSMutableArray alloc] initWithCapacity:vector.size()];
  for (auto &element : vector) {
    [array addObject:StringToNSString(element)];
  }
  return array;
}

NSMutableArray *StringUnorderedSetToNSMutableArray(const std::unordered_set<std::string> &set) {
  NSMutableArray<NSString *> *array = [[NSMutableArray alloc] initWithCapacity:set.size()];
  for (auto &element : set) {
    [array addObject:StringToNSString(element)];
  }
  return array;
}

void NSArrayOfNSStringToVectorOfString(NSArray *array, std::vector<std::string> *string_vector) {
  string_vector->reserve(array.count);
  for (id object in array) {
    if (![object isKindOfClass:[NSString class]]) {
      FIREBASE_ASSERT_MESSAGE(false, "Object in Array is not of type NSString");
    } else {
      string_vector->push_back(NSStringToString((NSString *)object));
    }
  }
}

NSMutableArray *StdVectorToNSMutableArray(const std::vector<Variant> &vector) {
  NSMutableArray *array = [[NSMutableArray alloc] initWithCapacity:vector.size()];
  for (auto &variant : vector) {
    [array addObject:VariantToId(variant)];
  }
  return array;
}

NSMutableDictionary *StdMapToNSMutableDictionary(const std::map<Variant, Variant> &map) {
  NSMutableDictionary *dictionary = [[NSMutableDictionary alloc] initWithCapacity:map.size()];
  for (auto &pair : map) {
    [dictionary setObject:VariantToId(pair.second) forKey:VariantToId(pair.first)];
  }
  return dictionary;
}

void NSArrayToStdVector(NSArray *array, std::vector<Variant> *vector) {
  vector->reserve(array.count);
  for (id object in array) {
    vector->push_back(IdToVariant(object));
  }
}

void NSDictionaryToStdMap(NSDictionary *dictionary, std::map<Variant, Variant> *map) {
  for (id key in dictionary) {
    id value = [dictionary objectForKey:key];
    map->insert(std::make_pair(IdToVariant(key), IdToVariant(value)));
  }
}

id VariantToId(const Variant &variant) {
  switch (variant.type()) {
    case Variant::kTypeNull: {
      return [NSNull null];
    }
    case Variant::kTypeInt64: {
      return [NSNumber numberWithLongLong:variant.int64_value()];
    }
    case Variant::kTypeDouble: {
      return [NSNumber numberWithDouble:variant.double_value()];
    }
    case Variant::kTypeBool: {
      return [NSNumber numberWithBool:variant.bool_value()];
    }
    case Variant::kTypeStaticString:
    case Variant::kTypeMutableString: {
      return @(variant.string_value());
    }
    case Variant::kTypeVector: {
      return StdVectorToNSMutableArray(variant.vector());
    }
    case Variant::kTypeMap: {
      return StdMapToNSMutableDictionary(variant.map());
    }
    default: {
      FIREBASE_ASSERT_MESSAGE(false, "Variant has invalid type");
      return [NSNull null];
    }
  }
}

static bool IdIsBoolean(id value) {
  if ([value isKindOfClass:[NSNumber class]]) {
    const char *type = [value objCType];
    return strcmp(type, @encode(BOOL)) == 0 || strcmp(type, @encode(signed char)) == 0;
  }
  return false;
}

static bool IdIsInteger(id value) {
  if ([value isKindOfClass:[NSNumber class]]) {
    const char *type = [value objCType];
    return strcmp(type, @encode(int)) == 0 || strcmp(type, @encode(short)) == 0 ||
           strcmp(type, @encode(long)) == 0 || strcmp(type, @encode(long long)) == 0 ||
           strcmp(type, @encode(unsigned char)) == 0 || strcmp(type, @encode(unsigned int)) == 0 ||
           strcmp(type, @encode(unsigned short)) == 0 ||
           strcmp(type, @encode(unsigned long)) == 0 ||
           strcmp(type, @encode(unsigned long long)) == 0;
  }
  return false;
}

static bool IdIsFloatingPoint(id value) {
  if ([value isKindOfClass:[NSNumber class]]) {
    const char *type = [value objCType];
    return strcmp(type, @encode(float)) == 0 || strcmp(type, @encode(double)) == 0;
  }
  return false;
}

Variant IdToVariant(id value) {
  if (value == nil || value == [NSNull null]) {
    return Variant();
  } else if (IdIsInteger(value)) {
    NSNumber *number = (NSNumber *)value;
    return Variant(number.longLongValue);
  } else if (IdIsFloatingPoint(value)) {
    NSNumber *number = (NSNumber *)value;
    return Variant(number.doubleValue);
  } else if (IdIsBoolean(value)) {
    NSNumber *number = (NSNumber *)value;
    return Variant(number.boolValue != NO ? true : false);
  } else if ([value isKindOfClass:[NSString class]]) {
    return Variant::FromMutableString([value UTF8String]);
  } else if ([value isKindOfClass:[NSArray class]]) {
    Variant variant = Variant::EmptyVector();
    NSArrayToStdVector((NSArray *)value, &variant.vector());
    return variant;
  } else if ([value isKindOfClass:[NSDictionary class]]) {
    Variant variant = Variant::EmptyMap();
    NSDictionaryToStdMap((NSDictionary *)value, &variant.map());
    return variant;
  } else if ([value isKindOfClass:[NSDate class]]) {
    // Convert NSDates to millis since epoch.
    NSDate *date = (NSDate *)value;
    NSTimeInterval seconds = date.timeIntervalSince1970;
    int64_t millis = static_cast<int64_t>(seconds * 1000);
    return Variant(millis);
  } else {
    NSString *className = NSStringFromClass([value class]);
    LogWarning("Unsupported NSObject type %s.", className.UTF8String);
    FIREBASE_ASSERT_MESSAGE(false, "id has invalid type.");
    return Variant();
  }
}

void DispatchAsyncSafeMainQueue(void (^block)(void)) {
  if ([NSThread isMainThread]) {
    block();
  } else {
    dispatch_async(dispatch_get_main_queue(), block);
  }
}

void RunOnMainThread(void (*function_ptr)(void *function_data), void *function_data) {
  dispatch_async(dispatch_get_main_queue(), ^{
    function_ptr(function_data);
  });
}

void RunOnBackgroundThread(void (*function_ptr)(void *function_data), void *function_data) {
  dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
    function_ptr(function_data);
  });
}

const int ClassMethodImplementationCache::kRandomNameGenerationRetries = 1000;

ClassMethodImplementationCache::ClassMethodImplementationCache() {
  selector_implementation_names_per_selector_ = [[NSMutableDictionary alloc] init];
}

ClassMethodImplementationCache::~ClassMethodImplementationCache() {
  selector_implementation_names_per_selector_ = nil;
}

// Replaces an existing method implementation on a class, caching the original implementation or
// adding the method to the class if it doesn't exist.
//
// If we need to add the method, we will use the type encoding of the selector |name| on
// |type_encoding_class|.  The |type_encoding_class| is only used if a method isn't found for the
// specified selector |name| and therefore a new method needs to be added to the class.
//
// The cached method method implementation can be retrieved using GetMethod().
void ClassMethodImplementationCache::ReplaceOrAddMethod(Class clazz, SEL name, IMP imp,
                                                        Class type_encoding_class,
                                                        bool add_method) {
  const char *class_name = class_getName(clazz);
  Method method = class_getInstanceMethod(clazz, name);
  NSString *selector_name_nsstring = NSStringFromSelector(name);
  const char *selector_name = selector_name_nsstring.UTF8String;  // Used for logging later

  IMP current_actual_imp = method ? method_getImplementation(method) : nil;

  // === Begin idempotency check ===
  if (current_actual_imp == imp) {
    // Assuming GetLogLevel() and kLogLevelDebug are available here.
    // Based on previous file content, GetLogLevel is available in this file from util_ios.h.
    if (GetLogLevel() <= kLogLevelDebug)
      NSLog(@"Firebase: Method %s on class %s is already swizzled with the target IMP. Skipping "
            @"re-swizzle.",
            selector_name, class_name);

    return;  // Already swizzled to the desired implementation
  }
  // === End idempotency check ===

  // If we reach here, current_actual_imp is different from imp, or the method didn't exist.
  // We now assign original_method_implementation to be current_actual_imp for the rest of the
  // function.
  IMP original_method_implementation = current_actual_imp;

  // Get the type encoding of the selector from a type_encoding_class (which is a class which
  // implements a stub for the method).
  const char *type_encoding =
      method_getTypeEncoding(class_getInstanceMethod(type_encoding_class, name));
  assert(type_encoding);

  NSString *new_method_name_nsstring = nil;
  if (GetLogLevel() <= kLogLevelDebug)
    NSLog(@"Firebase: Attempting to register method for %s selector %s", class_name, selector_name);

  if (original_method_implementation) {
    // Try adding a method with randomized prefix on the name.
    int retry = kRandomNameGenerationRetries;
    while (retry--) {
      // Cache the old method implementation in a new method so that we can lookup the original
      // implementation from the instance of the class.
      new_method_name_nsstring = GenerateRandomSelectorName(name);
      SEL new_selector = NSSelectorFromString(new_method_name_nsstring);
      if (class_addMethod(clazz, new_selector, original_method_implementation, type_encoding)) {
        break;
      }
    }
    const char *new_method_name = new_method_name_nsstring.UTF8String;
    if (retry == 0) {
      NSLog(
          @"Firebase Error: Failed to add method %s on class %s as the %s method already exists on "
          @"the class. To resolve this issue, change the name of the method %s on the class %s.",
          new_method_name, class_name, new_method_name, new_method_name, class_name);
      return;
    }
    method_setImplementation(method, imp);
    // Save the selector name that points at the original method implementation.
    SetMethod(name, new_method_name_nsstring);
    if (GetLogLevel() <= kLogLevelDebug)
      NSLog(@"Firebase: Registered method for %s selector %s (original method %s 0x%08x)",
            class_name, selector_name, new_method_name,
            static_cast<int>(reinterpret_cast<intptr_t>(original_method_implementation)));

  } else if (add_method) {
    if (GetLogLevel() <= kLogLevelDebug)
      NSLog(@"Firebase: Adding method for %s selector %s", class_name, selector_name);

    // The class doesn't implement the selector so simply install our method implementation.
    if (!class_addMethod(clazz, name, imp, type_encoding)) {
      NSLog(@"Firebase Error: Failed to add new method %s on class %s.", selector_name, class_name);
    }
  } else {
    if (GetLogLevel() <= kLogLevelDebug)
      NSLog(@"Firebase: Method implementation for %s selector %s not found, ignoring.", class_name,
            selector_name);
  }
}

// Get the original method implementation for the specific selector.
IMP ClassMethodImplementationCache::GetMethod(Class clazz, SEL name) {
  assert(selector_implementation_names_per_selector_);

  NSString *selector_name_nsstring = NSStringFromSelector(name);
  const char *selector_name = selector_name_nsstring.UTF8String;
  NSDictionary *selector_implementation_names =
      selector_implementation_names_per_selector_[selector_name_nsstring];
  const char *class_name = class_getName(clazz);
  if (!selector_implementation_names) {
    if (GetLogLevel() <= kLogLevelDebug)
      NSLog(@"Firebase: Method not cached for class %s selector %s.", class_name, selector_name);

    return nil;
  }

  // Search for one of our randomly generated selector names on this class.
  IMP method_implementation = nil;
  NSString *selector_implementation_name_nsstring = nil;
  Class search_class = nil;
  for (NSString *key in selector_implementation_names) {
    selector_implementation_name_nsstring = key;
    // This object may have been dynamically subclassed like (http://goto/scion-app-delegate-proxy)
    // or replaced entirely so search each superclass to see whether they respond to the
    // implementation selector.
    const char *selector_implementation_name = selector_implementation_name_nsstring.UTF8String;
    SEL selector_implementation = NSSelectorFromString(selector_implementation_name_nsstring);
    search_class = clazz;
    for (; search_class; search_class = class_getSuperclass(search_class)) {
      const char *search_class_name = class_getName(search_class);
      if (GetLogLevel() <= kLogLevelDebug)
        NSLog(@"Firebase: Searching for selector %s (%s) on class %s", selector_name,
              selector_implementation_name, search_class_name);

      Method method = class_getInstanceMethod(search_class, selector_implementation);
      method_implementation = method ? method_getImplementation(method) : nil;
      if (method_implementation) break;
    }
    if (method_implementation) break;
  }
  if (!method_implementation) {
    if (GetLogLevel() <= kLogLevelDebug)
      NSLog(@"Firebase: Class %s does not respond to selector %s (%s)", class_name, selector_name,
            selector_implementation_name_nsstring.UTF8String);

    return nil;
  }
  if (GetLogLevel() <= kLogLevelDebug)
    NSLog(@"Firebase: Found %s (%s, 0x%08x) on class %s (%s)", selector_name,
          selector_implementation_name_nsstring.UTF8String,
          static_cast<int>(reinterpret_cast<intptr_t>(method_implementation)), class_name,
          class_getName(search_class));

  return method_implementation;
}

ClassMethodImplementationCache *ClassMethodImplementationCache::GetCreateCache(
    ClassMethodImplementationCache **cache) {
  assert(cache);
  if (!(*cache)) *cache = new ClassMethodImplementationCache();
  return *cache;
}

void ClassMethodImplementationCache::SetMethod(SEL name, NSString *implementation_selector_name) {
  NSString *selector_name = NSStringFromSelector(name);
  NSMutableDictionary *implementation_selector_names =
      selector_implementation_names_per_selector_[selector_name];
  // Create the dictionary of implementation selector names and add it to the dictionary if it's
  // not already present.
  if (!implementation_selector_names) {
    implementation_selector_names = [[NSMutableDictionary alloc] init];
    selector_implementation_names_per_selector_[selector_name] = implementation_selector_names;
  }
  implementation_selector_names[implementation_selector_name] = implementation_selector_name;
}

// Generate a random method name from the specified selector name.  This is
// used to store the implementation of an overridden method.
NSString *ClassMethodImplementationCache::GenerateRandomSelectorName(SEL name) {
  NSString *selector_name = NSStringFromSelector(name);
  NSDictionary *implementation_selector_names =
      selector_implementation_names_per_selector_[selector_name];
  int retry = kRandomNameGenerationRetries;
  while (retry--) {
    // Cache the old method implementation in a new method so that we can lookup the original
    // implementation from the instance of the class.
    NSString *random_selector_name =
        [[NSString alloc] initWithFormat:@"FIRA%x%@", arc4random(), selector_name];
    if (!implementation_selector_names[random_selector_name]) {
      return random_selector_name;
    }
  }
  return nil;
}

#if FIREBASE_IOS_UISCENE_SUPPORTED

namespace {

static NSString *const kFirebaseAppDelegateProxyEnabledKey = @"FirebaseAppDelegateProxyEnabled";
static NSString *const kGoogleUtilitiesAppDelegateProxyEnabledKey =
    @"GoogleUtilitiesAppDelegateProxyEnabled";
static NSString *const kFirebaseSceneDelegateClassNameKey = @"FirebaseSceneDelegateClassName";
static NSString *const kUIApplicationSceneManifestKey = @"UIApplicationSceneManifest";
static NSString *const kUISceneConfigurationsKey = @"UISceneConfigurations";
static NSString *const kUISceneDelegateClassNameKey = @"UISceneDelegateClassName";

static std::atomic<IMP> g_original_scene_setDelegate_imp{nullptr};
static std::atomic<bool> g_application_did_finish_launching{false};
static std::atomic<bool> g_platform_app_configured{false};

static os_unfair_lock g_scene_swizzle_lock = OS_UNFAIR_LOCK_INIT;
static os_unfair_lock g_scene_registry_lock = OS_UNFAIR_LOCK_INIT;

struct ActiveSceneDispatchFrame {
  __unsafe_unretained id scene = nil;
  SEL selector = nullptr;
  bool is_cold_launch = false;
  NSMutableSet<NSString *> *handled_urls_by_app_delegate = nil;
  NSMutableSet<NSString *> *handled_activities_by_app_delegate = nil;
  ActiveSceneDispatchFrame *previous = nullptr;
};

// Trivially destructible pointer stack: emits zero __cxa_thread_atexit / _tlv_atexit symbols.
static thread_local ActiveSceneDispatchFrame *g_active_scene_frame = nullptr;

struct SwizzledMethodRecord {
  Class cls = Nil;
  SEL sel = nullptr;
  bool wrapped_gul_app_delegate_donor = false;
};

struct SceneSwizzleState {
  std::vector<SwizzledMethodRecord> swizzled_methods;
};

struct SceneEventHandlerEntry {
  std::string name;
  uint64_t bit = 0;
  bool (^on_open_url)(NSURL *url, bool is_cold_launch, bool gul_scene_proxy_active) = nil;
  bool (^on_continue_user_activity)(NSUserActivity *activity, bool is_cold_launch) = nil;
  void (^on_notification_response)(NSDictionary *user_info,
                                   NSString *_Nullable action_identifier) = nil;
};

struct SceneRegistryState {
  std::vector<Class> seen_scene_delegate_classes;
  std::vector<void (^)(Class)> pending_scene_delegate_blocks;
  std::vector<SceneEventHandlerEntry> handlers;
  internal::SceneEventDedupCache dedup_cache;
  internal::ColdLaunchEventBuffer<NSURL *> cold_launch_urls;
  internal::ColdLaunchEventBuffer<NSUserActivity *> cold_launch_activities;
};

static SceneSwizzleState &GetSceneSwizzleState() {
  static NoDestructor<SceneSwizzleState> state;
  return *state;
}

static SceneRegistryState &GetSceneRegistryState() {
  static NoDestructor<SceneRegistryState> state;
  return *state;
}

static bool IsRunningInAppExtension() {
  NSString *bundle_path = [[NSBundle mainBundle] bundlePath];
  return bundle_path != nil && [bundle_path hasSuffix:@".appex"];
}

static bool IsProxyKeyDisabled(NSDictionary *_Nullable info_dict, NSString *key) {
  if (info_dict == nil) return false;
  id value = info_dict[key];
  if (value != nil && [value isKindOfClass:[NSNumber class]]) {
    return ![(NSNumber *)value boolValue];
  }
  return false;
}

static bool IsDynamicWrapperClass(Class cls) {
  if (cls == Nil) return false;
  const char *name = class_getName(cls);
  if (name == nullptr) return false;
  return std::strncmp(name, "NSKVONotifying_", 15) == 0 || std::strncmp(name, "GUL_", 4) == 0;
}

static bool IsDisallowedBaseDelegateClass(Class cls) {
  if (cls == Nil) return true;
  return cls == [NSObject class] || cls == [UIResponder class] || cls == [NSProxy class];
}

static Class _Nullable UnwrapBaseDelegateClass(Class _Nullable raw_class) {
  Class cls = raw_class;
  while (cls != Nil && IsDynamicWrapperClass(cls)) {
    cls = class_getSuperclass(cls);
  }
  if (IsDisallowedBaseDelegateClass(cls)) {
    return Nil;
  }
  return cls;
}

static Class _Nullable ResolveClassByName(NSString *_Nullable raw_name) {
  if (raw_name == nil || ![raw_name isKindOfClass:[NSString class]] || raw_name.length == 0) {
    return Nil;
  }
  id executable_obj = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleExecutable"];
  std::string executable_name = [executable_obj isKindOfClass:[NSString class]]
                                    ? StringFromNSString((NSString *)executable_obj)
                                    : std::string();
  std::vector<std::string> candidates =
      internal::BuildSceneDelegateClassCandidates(StringFromNSString(raw_name), executable_name);
  for (const std::string &candidate : candidates) {
    Class cls = NSClassFromString(StringToNSString(candidate));
    if (cls != Nil) {
      return cls;
    }
  }
  return Nil;
}

static bool ClassDirectlyImplementsSelectorWithIMP(Class cls, SEL sel, IMP expected_imp) {
  if (cls == Nil || sel == nullptr || expected_imp == nullptr) return false;
  Method method = class_getInstanceMethod(cls, sel);
  if (method == NULL) return false;
  Class super_cls = class_getSuperclass(cls);
  Method super_method = super_cls != Nil ? class_getInstanceMethod(super_cls, sel) : NULL;
  if (method == super_method) {
    return false;
  }
  return method_getImplementation(method) == expected_imp;
}

static bool IsMethodSwizzled(Class cls, SEL sel) {
  if (cls == Nil || sel == nullptr) return false;
  bool found = false;
  os_unfair_lock_lock(&g_scene_swizzle_lock);
  for (const auto &record : GetSceneSwizzleState().swizzled_methods) {
    if (record.cls == cls && record.sel == sel) {
      found = true;
      break;
    }
  }
  os_unfair_lock_unlock(&g_scene_swizzle_lock);
  return found;
}

static bool WasGULAppDelegateDonorWrapped(Class cls, SEL sel) {
  if (cls == Nil || sel == nullptr) return false;
  bool found = false;
  os_unfair_lock_lock(&g_scene_swizzle_lock);
  for (const auto &record : GetSceneSwizzleState().swizzled_methods) {
    if (record.cls == cls && record.sel == sel && record.wrapped_gul_app_delegate_donor) {
      found = true;
      break;
    }
  }
  os_unfair_lock_unlock(&g_scene_swizzle_lock);
  return found;
}

static bool IsGULSceneProxyActiveForOpenURL(id delegate) {
  if (delegate == nil) return false;
  Class gul_swizzler = NSClassFromString(@"GULSceneDelegateSwizzler");
  if (gul_swizzler == Nil) return false;
  SEL sel = @selector(scene:openURLContexts:);
  Method donor_method = class_getInstanceMethod(gul_swizzler, sel);
  if (donor_method == NULL) return false;
  IMP donor_imp = method_getImplementation(donor_method);
  if (donor_imp == NULL) return false;

  Class cls = object_getClass(delegate);
  while (cls != Nil && !IsDisallowedBaseDelegateClass(cls)) {
    const char *name = class_getName(cls);
    if (name != nullptr && std::strncmp(name, "GUL_", 4) == 0 &&
        ClassDirectlyImplementsSelectorWithIMP(cls, sel, donor_imp)) {
      return true;
    }
    cls = class_getSuperclass(cls);
  }
  return false;
}

static bool IsGULAppDelegateProxyActiveForSelector(id delegate, SEL sel) {
  if (delegate == nil || sel == nullptr) return false;
  Class gul_swizzler = NSClassFromString(@"GULAppDelegateSwizzler");
  IMP donor_imp = NULL;
  if (gul_swizzler != Nil) {
    Method donor_method = class_getInstanceMethod(gul_swizzler, sel);
    if (donor_method != NULL) {
      donor_imp = method_getImplementation(donor_method);
    }
  }

  Class cls = object_getClass(delegate);
  while (cls != Nil && !IsDisallowedBaseDelegateClass(cls)) {
    const char *name = class_getName(cls);
    if (name != nullptr && std::strncmp(name, "GUL_", 4) == 0) {
      if ((donor_imp != NULL && ClassDirectlyImplementsSelectorWithIMP(cls, sel, donor_imp)) ||
          WasGULAppDelegateDonorWrapped(cls, sel)) {
        return true;
      }
    }
    cls = class_getSuperclass(cls);
  }
  return false;
}

static bool HasActiveSceneFrame(id scene, SEL sel) {
  for (ActiveSceneDispatchFrame *f = g_active_scene_frame; f != nullptr; f = f->previous) {
    if (f->scene == scene && f->selector == sel) {
      return true;
    }
  }
  return false;
}

static bool HasEnclosingWillConnectFrame(id scene) {
  SEL will_connect_sel = @selector(scene:willConnectToSession:options:);
  for (ActiveSceneDispatchFrame *f = g_active_scene_frame; f != nullptr; f = f->previous) {
    if (f->scene == scene && f->selector == will_connect_sel) {
      return true;
    }
  }
  return false;
}

static void RecordAppDelegateHandledURL(NSString *_Nullable canonical_url) {
  if (canonical_url == nil || canonical_url.length == 0) return;
  NSString *copied = [canonical_url copy];
  for (ActiveSceneDispatchFrame *f = g_active_scene_frame; f != nullptr; f = f->previous) {
    if (f->handled_urls_by_app_delegate == nil) {
      f->handled_urls_by_app_delegate = [[NSMutableSet alloc] init];
    }
    [f->handled_urls_by_app_delegate addObject:copied];
  }
}

static void RecordAppDelegateHandledActivityURL(NSString *_Nullable canonical_url) {
  if (canonical_url == nil || canonical_url.length == 0) return;
  NSString *copied = [canonical_url copy];
  for (ActiveSceneDispatchFrame *f = g_active_scene_frame; f != nullptr; f = f->previous) {
    if (f->handled_activities_by_app_delegate == nil) {
      f->handled_activities_by_app_delegate = [[NSMutableSet alloc] init];
    }
    [f->handled_activities_by_app_delegate addObject:copied];
  }
}

static bool HasCustomForwardInvocation(id target) {
  Class live_class = object_getClass(target);
  if (live_class == Nil) return false;
  IMP fwd = class_getMethodImplementation(live_class, @selector(forwardInvocation:));
  IMP nsobject_fwd = class_getMethodImplementation([NSObject class], @selector(forwardInvocation:));
  IMP nsproxy_fwd = class_getMethodImplementation([NSProxy class], @selector(forwardInvocation:));
  return fwd != NULL && fwd != nsobject_fwd && fwd != nsproxy_fwd;
}

static id _Nullable FastForwardingTarget(id target, SEL sel) {
  Class live_class = object_getClass(target);
  if (live_class == Nil ||
      !class_respondsToSelector(live_class, @selector(forwardingTargetForSelector:))) {
    return nil;
  }
  id forward_target = [target forwardingTargetForSelector:sel];
  if (forward_target != nil && forward_target != target &&
      [forward_target respondsToSelector:sel]) {
    return forward_target;
  }
  return nil;
}

API_AVAILABLE(ios(13.0), tvos(13.0))
static void InvokeOriginalOrForwardWillConnect(id self, SEL sel, IMP original_imp, UIScene *scene,
                                               UISceneSession *session,
                                               UISceneConnectionOptions *connection_options) {
  if (original_imp != NULL) {
    ((SceneDelegateWillConnectToSessionOptionsFunc)original_imp)(self, sel, scene, session,
                                                                 connection_options);
    return;
  }
  id target = FastForwardingTarget(self, sel);
  if (target != nil) {
    [(id<UISceneDelegate>)target scene:scene
                  willConnectToSession:session
                               options:connection_options];
    return;
  }
  if (HasCustomForwardInvocation(self)) {
    NSMethodSignature *signature = [self methodSignatureForSelector:sel];
    if (signature != nil && signature.numberOfArguments >= 5) {
      NSInvocation *invocation = [NSInvocation invocationWithMethodSignature:signature];
      [invocation setSelector:sel];
      [invocation setTarget:self];
      [invocation setArgument:&scene atIndex:2];
      [invocation setArgument:&session atIndex:3];
      [invocation setArgument:&connection_options atIndex:4];
      [self forwardInvocation:invocation];
    }
  }
}

API_AVAILABLE(ios(13.0), tvos(13.0))
static void InvokeOriginalOrForwardOpenURLContexts(id self, SEL sel, IMP original_imp,
                                                   UIScene *scene,
                                                   NSSet<UIOpenURLContext *> *url_contexts) {
  if (original_imp != NULL) {
    ((SceneDelegateOpenUrlContextsFunc)original_imp)(self, sel, scene, url_contexts);
    return;
  }
  id target = FastForwardingTarget(self, sel);
  if (target != nil) {
    [(id<UISceneDelegate>)target scene:scene openURLContexts:url_contexts];
    return;
  }
  if (HasCustomForwardInvocation(self)) {
    NSMethodSignature *signature = [self methodSignatureForSelector:sel];
    if (signature != nil && signature.numberOfArguments >= 4) {
      NSInvocation *invocation = [NSInvocation invocationWithMethodSignature:signature];
      [invocation setSelector:sel];
      [invocation setTarget:self];
      [invocation setArgument:&scene atIndex:2];
      [invocation setArgument:&url_contexts atIndex:3];
      [self forwardInvocation:invocation];
    }
  }
}

API_AVAILABLE(ios(13.0), tvos(13.0))
static void InvokeOriginalOrForwardContinueUserActivity(id self, SEL sel, IMP original_imp,
                                                        UIScene *scene,
                                                        NSUserActivity *user_activity) {
  if (original_imp != NULL) {
    ((SceneDelegateContinueUserActivityFunc)original_imp)(self, sel, scene, user_activity);
    return;
  }
  id target = FastForwardingTarget(self, sel);
  if (target != nil) {
    [(id<UISceneDelegate>)target scene:scene continueUserActivity:user_activity];
    return;
  }
  if (HasCustomForwardInvocation(self)) {
    NSMethodSignature *signature = [self methodSignatureForSelector:sel];
    if (signature != nil && signature.numberOfArguments >= 4) {
      NSInvocation *invocation = [NSInvocation invocationWithMethodSignature:signature];
      [invocation setSelector:sel];
      [invocation setTarget:self];
      [invocation setArgument:&scene atIndex:2];
      [invocation setArgument:&user_activity atIndex:3];
      [self forwardInvocation:invocation];
    }
  }
}

API_AVAILABLE(ios(13.0), tvos(13.0))
static NSArray<NSURL *> *SnapshotURLsFromContexts(NSSet<UIOpenURLContext *> *_Nullable contexts) {
  if (contexts == nil || contexts.count == 0) {
    return @[];
  }
  NSMutableArray<NSURL *> *urls = [[NSMutableArray alloc] initWithCapacity:contexts.count];
  for (UIOpenURLContext *context in contexts) {
    NSURL *url = context.URL;
    if (url != nil && url.absoluteString.length > 0) {
      [urls addObject:[url copy]];
    }
  }
  return urls;
}

API_AVAILABLE(ios(13.0), tvos(13.0))
static NSUserActivity *_Nullable SnapshotWebUserActivity(NSUserActivity *_Nullable activity) {
  if (activity == nil || ![activity.activityType isEqualToString:NSUserActivityTypeBrowsingWeb]) {
    return nil;
  }
  NSURL *webpage_url = activity.webpageURL;
  if (webpage_url == nil || webpage_url.absoluteString.length == 0) {
    return nil;
  }
  NSUserActivity *detached =
      [[NSUserActivity alloc] initWithActivityType:NSUserActivityTypeBrowsingWeb];
  detached.webpageURL = [webpage_url copy];
  if (activity.referrerURL != nil) {
    detached.referrerURL = [activity.referrerURL copy];
  }
  return detached;
}

API_AVAILABLE(ios(13.0), tvos(13.0))
static NSArray<NSUserActivity *> *SnapshotWebUserActivitiesFromSet(
    NSSet<NSUserActivity *> *_Nullable activities) {
  if (activities == nil || activities.count == 0) {
    return @[];
  }
  NSMutableArray<NSUserActivity *> *snapshots =
      [[NSMutableArray alloc] initWithCapacity:activities.count];
  for (NSUserActivity *activity in activities) {
    NSUserActivity *detached = SnapshotWebUserActivity(activity);
    if (detached != nil) {
      [snapshots addObject:detached];
    }
  }
  return snapshots;
}

static void DispatchUrlEvent(NSURL *url, bool is_cold_launch, bool gul_scene_proxy_active) {
  std::string key = StringFromNSUrl(url);
  if (key.empty()) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();

  std::vector<SceneEventHandlerEntry> handlers_snapshot;
  bool suppressed = false;
  os_unfair_lock_lock(&g_scene_registry_lock);
  auto &state = GetSceneRegistryState();
  if (!is_cold_launch &&
      state.dedup_cache.IsSuppressed(internal::SceneEventKind::kOpenUrl, key, now)) {
    suppressed = true;
  } else {
    handlers_snapshot = state.handlers;
  }
  os_unfair_lock_unlock(&g_scene_registry_lock);

  if (suppressed) {
    return;
  }

  uint64_t required_mask = 0;
  uint64_t delivered_mask = 0;
  for (const auto &handler : handlers_snapshot) {
    if (handler.on_open_url == nil) continue;
    required_mask |= handler.bit;
    if (handler.on_open_url(url, is_cold_launch, gul_scene_proxy_active)) {
      delivered_mask |= handler.bit;
    }
  }

  if (is_cold_launch) {
    NSURL *evicted = nil;
    bool buffered = false;
    os_unfair_lock_lock(&g_scene_registry_lock);
    auto &state_after = GetSceneRegistryState();
    if (required_mask != 0 && (delivered_mask & required_mask) != required_mask) {
      buffered = state_after.cold_launch_urls.Push(url, delivered_mask, required_mask, &evicted);
    }
    if (delivered_mask != 0 || buffered) {
      state_after.dedup_cache.Record(internal::SceneEventKind::kOpenUrl, key, now);
    }
    os_unfair_lock_unlock(&g_scene_registry_lock);
    // evicted is released by ARC strictly after unlock.
    (void)evicted;
  }
}

static void DispatchUserActivityEvent(NSUserActivity *detached_activity, bool is_cold_launch) {
  std::string key = StringFromNSUrl(detached_activity.webpageURL);
  if (key.empty()) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();

  std::vector<SceneEventHandlerEntry> handlers_snapshot;
  bool suppressed = false;
  os_unfair_lock_lock(&g_scene_registry_lock);
  auto &state = GetSceneRegistryState();
  if (!is_cold_launch &&
      state.dedup_cache.IsSuppressed(internal::SceneEventKind::kContinueUserActivity, key, now)) {
    suppressed = true;
  } else {
    handlers_snapshot = state.handlers;
  }
  os_unfair_lock_unlock(&g_scene_registry_lock);

  if (suppressed) {
    return;
  }

  uint64_t required_mask = 0;
  uint64_t delivered_mask = 0;
  for (const auto &handler : handlers_snapshot) {
    if (handler.on_continue_user_activity == nil) continue;
    required_mask |= handler.bit;
    if (handler.on_continue_user_activity(detached_activity, is_cold_launch)) {
      delivered_mask |= handler.bit;
    }
  }

  if (is_cold_launch) {
    NSUserActivity *evicted = nil;
    bool buffered = false;
    os_unfair_lock_lock(&g_scene_registry_lock);
    auto &state_after = GetSceneRegistryState();
    if (required_mask != 0 && (delivered_mask & required_mask) != required_mask) {
      buffered = state_after.cold_launch_activities.Push(detached_activity, delivered_mask,
                                                         required_mask, &evicted);
    }
    if (delivered_mask != 0 || buffered) {
      state_after.dedup_cache.Record(internal::SceneEventKind::kContinueUserActivity, key, now);
    }
    os_unfair_lock_unlock(&g_scene_registry_lock);
    // evicted is released by ARC strictly after unlock.
    (void)evicted;
  }
}

#if FIREBASE_PLATFORM_IOS
static void DispatchNotificationResponse(NSDictionary *user_info,
                                         NSString *_Nullable action_identifier) {
  if (user_info == nil) return;
  std::vector<SceneEventHandlerEntry> handlers_snapshot;
  os_unfair_lock_lock(&g_scene_registry_lock);
  handlers_snapshot = GetSceneRegistryState().handlers;
  os_unfair_lock_unlock(&g_scene_registry_lock);

  for (const auto &handler : handlers_snapshot) {
    if (handler.on_notification_response != nil) {
      handler.on_notification_response(user_info, action_identifier);
    }
  }
}
#endif  // FIREBASE_PLATFORM_IOS

static void ProcessSceneDelegateClass(Class _Nullable raw_class);
static void MaybeAttachLazyGULAppDelegateObservers();

using OriginalImpSlot = std::shared_ptr<std::atomic<IMP>>;

static bool InstallTrampolineForSelector(Class raw_class, SEL sel, Class encoding_class,
                                         bool add_if_missing, bool unwrap_dynamic_wrappers,
                                         bool wrapped_gul_app_delegate_donor,
                                         id (^block_factory)(OriginalImpSlot original_imp_slot)) {
  Class cls = unwrap_dynamic_wrappers ? UnwrapBaseDelegateClass(raw_class) : raw_class;
  if (cls == Nil || IsDisallowedBaseDelegateClass(cls) || sel == nullptr) {
    return false;
  }

  OriginalImpSlot original_imp_slot;
  id trampoline_block = nil;
  IMP failed_trampoline_imp = NULL;
  bool missing_encoding = false;
  bool failed_add = false;

  os_unfair_lock_lock(&g_scene_swizzle_lock);
  auto &swizzle_state = GetSceneSwizzleState();
  for (const auto &record : swizzle_state.swizzled_methods) {
    if (record.cls == cls && record.sel == sel) {
      os_unfair_lock_unlock(&g_scene_swizzle_lock);
      return false;
    }
  }

  Method method = class_getInstanceMethod(cls, sel);
  Class super_cls = class_getSuperclass(cls);
  Method super_method = super_cls != Nil ? class_getInstanceMethod(super_cls, sel) : NULL;
  const bool is_inherited = (method != NULL && method == super_method);
  IMP original_imp = method != NULL ? method_getImplementation(method) : NULL;

  if (original_imp == NULL && !add_if_missing) {
    os_unfair_lock_unlock(&g_scene_swizzle_lock);
    return false;
  }

  const char *type_encoding = NULL;
  if (method != NULL) {
    type_encoding = method_getTypeEncoding(method);
  } else if (encoding_class != Nil) {
    Method encoding_method = class_getInstanceMethod(encoding_class, sel);
    if (encoding_method != NULL) {
      type_encoding = method_getTypeEncoding(encoding_method);
    }
  }

  if (type_encoding == NULL) {
    missing_encoding = true;
  } else {
    original_imp_slot = std::make_shared<std::atomic<IMP>>(original_imp);
    trampoline_block = block_factory(original_imp_slot);
    IMP trampoline_imp = imp_implementationWithBlock(trampoline_block);
    if (original_imp == NULL || is_inherited) {
      if (class_addMethod(cls, sel, trampoline_imp, type_encoding)) {
        swizzle_state.swizzled_methods.push_back(
            SwizzledMethodRecord{cls, sel, wrapped_gul_app_delegate_donor});
      } else {
        failed_add = true;
        failed_trampoline_imp = trampoline_imp;
      }
    } else {
      IMP previous_imp = method_setImplementation(method, trampoline_imp);
      if (previous_imp != NULL && previous_imp != original_imp) {
        original_imp_slot->store(previous_imp, std::memory_order_release);
      }
      swizzle_state.swizzled_methods.push_back(
          SwizzledMethodRecord{cls, sel, wrapped_gul_app_delegate_donor});
    }
  }
  os_unfair_lock_unlock(&g_scene_swizzle_lock);

  // Release failed trampoline block and log strictly outside os_unfair_lock.
  if (failed_trampoline_imp != NULL) {
    imp_removeBlock(failed_trampoline_imp);
  }
  (void)trampoline_block;

  if (missing_encoding) {
    NSLog(@"Firebase Error: Missing Objective-C type encoding for selector %s on class %s.",
          sel_getName(sel), class_getName(cls));
    return false;
  }
  if (failed_add) {
    NSLog(@"Firebase Error: Failed to add selector %s to class %s.", sel_getName(sel),
          class_getName(cls));
    return false;
  }
  return true;
}

static void InstallAppDelegateSyncObserver(Class target_class, SEL sel,
                                           bool unwrap_dynamic_wrappers,
                                           bool wrapped_gul_app_delegate_donor) {
  if (sel == @selector(application:openURL:options:)) {
    InstallTrampolineForSelector(
        target_class, sel, [FIRSAMAppDelegate class], /*add_if_missing=*/false,
        unwrap_dynamic_wrappers, wrapped_gul_app_delegate_donor,
        ^id(OriginalImpSlot original_imp_slot) {
          return ^BOOL(id self, UIApplication *application, NSURL *url, NSDictionary *options) {
            BOOL result = NO;
            IMP original_imp = original_imp_slot->load(std::memory_order_acquire);
            if (original_imp != NULL) {
              result = ((AppDelegateApplicationOpenUrlOptionsFunc)original_imp)(
                  self, sel, application, url, options);
            }
            if (g_active_scene_frame != nullptr && url != nil &&
                IsGULAppDelegateProxyActiveForSelector(self, sel)) {
              RecordAppDelegateHandledURL(url.absoluteString);
            }
            return result;
          };
        });
  } else if (sel == @selector(application:continueUserActivity:restorationHandler:)) {
    InstallTrampolineForSelector(
        target_class, sel, [FIRSAMAppDelegate class], /*add_if_missing=*/false,
        unwrap_dynamic_wrappers, wrapped_gul_app_delegate_donor,
        ^id(OriginalImpSlot original_imp_slot) {
          return ^BOOL(id self, UIApplication *application, NSUserActivity *user_activity,
                       void (^restoration_handler)(NSArray *)) {
            BOOL result = NO;
            IMP original_imp = original_imp_slot->load(std::memory_order_acquire);
            if (original_imp != NULL) {
              result =
                  ((AppDelegateApplicationContinueUserActivityRestorationHandlerFunc)original_imp)(
                      self, sel, application, user_activity, restoration_handler);
            }
            if (g_active_scene_frame != nullptr && user_activity != nil &&
                [user_activity.activityType isEqualToString:NSUserActivityTypeBrowsingWeb] &&
                user_activity.webpageURL.absoluteString.length > 0 &&
                IsGULAppDelegateProxyActiveForSelector(self, sel)) {
              RecordAppDelegateHandledActivityURL(user_activity.webpageURL.absoluteString);
            }
            return result;
          };
        });
  }
}

static void MaybeAttachLazyGULAppDelegateObserversForClass(Class _Nullable raw_class) {
  if (raw_class == Nil) return;
  Class gul_app_swizzler = NSClassFromString(@"GULAppDelegateSwizzler");
  if (gul_app_swizzler == Nil) return;

  Class base_class = UnwrapBaseDelegateClass(raw_class);
  const SEL selectors[2] = {
      @selector(application:openURL:options:),
      @selector(application:continueUserActivity:restorationHandler:),
  };

  for (SEL sel : selectors) {
    Method donor_method = class_getInstanceMethod(gul_app_swizzler, sel);
    if (donor_method == NULL) continue;
    IMP donor_imp = method_getImplementation(donor_method);
    if (donor_imp == NULL) continue;

    if (base_class != Nil && IsMethodSwizzled(base_class, sel)) {
      continue;
    }

    Class cls = raw_class;
    while (cls != Nil && !IsDisallowedBaseDelegateClass(cls)) {
      const char *name = class_getName(cls);
      if (name != nullptr && std::strncmp(name, "GUL_", 4) == 0 &&
          ClassDirectlyImplementsSelectorWithIMP(cls, sel, donor_imp)) {
        InstallAppDelegateSyncObserver(cls, sel, /*unwrap_dynamic_wrappers=*/false,
                                       /*wrapped_gul_app_delegate_donor=*/true);
        break;
      }
      cls = class_getSuperclass(cls);
    }
  }
}

static void MaybeAttachLazyGULAppDelegateObservers() {
  if (IsRunningInAppExtension() || ![NSThread isMainThread]) {
    return;
  }
  id app_delegate = [[UIApplication sharedApplication] delegate];
  if (app_delegate != nil) {
    MaybeAttachLazyGULAppDelegateObserversForClass(object_getClass(app_delegate));
  }
}

API_AVAILABLE(ios(13.0), tvos(13.0))
static void HookAppDelegateSceneAndSyncObservers(Class _Nullable raw_class) {
  if (raw_class == Nil) return;
  SEL config_sel = @selector(application:configurationForConnectingSceneSession:options:);
  InstallTrampolineForSelector(
      raw_class, config_sel, [FIRSAMAppDelegate class], /*add_if_missing=*/false,
      /*unwrap_dynamic_wrappers=*/true, /*wrapped_gul_app_delegate_donor=*/false,
      ^id(OriginalImpSlot original_imp_slot) {
        return ^UISceneConfiguration *(id self, UIApplication *application,
                                       UISceneSession *connecting_scene_session,
                                       UISceneConnectionOptions *options) {
          IMP original_imp = original_imp_slot->load(std::memory_order_acquire);
          UISceneConfiguration *config =
              original_imp != NULL
                  ? ((AppDelegateConfigurationForConnectingSceneSessionOptionsFunc)original_imp)(
                        self, config_sel, application, connecting_scene_session, options)
                  : nil;
          if (config != nil && config.delegateClass != Nil) {
            ProcessSceneDelegateClass(config.delegateClass);
          }
          return config;
        };
      });

  InstallAppDelegateSyncObserver(raw_class, @selector(application:openURL:options:),
                                 /*unwrap_dynamic_wrappers=*/true,
                                 /*wrapped_gul_app_delegate_donor=*/false);
  InstallAppDelegateSyncObserver(
      raw_class, @selector(application:continueUserActivity:restorationHandler:),
      /*unwrap_dynamic_wrappers=*/true, /*wrapped_gul_app_delegate_donor=*/false);
  MaybeAttachLazyGULAppDelegateObserversForClass(raw_class);
}

API_AVAILABLE(ios(13.0), tvos(13.0))
static void InstallSceneDelegateTrampolines(Class base_class) {
  Class encoding_class = [FIRSAMSceneDelegate class];

  SEL will_connect_sel = @selector(scene:willConnectToSession:options:);
  InstallTrampolineForSelector(
      base_class, will_connect_sel, encoding_class, /*add_if_missing=*/true,
      /*unwrap_dynamic_wrappers=*/false, /*wrapped_gul_app_delegate_donor=*/false,
      ^id(OriginalImpSlot original_imp_slot) {
        return ^(id self, UIScene *scene, UISceneSession *session,
                 UISceneConnectionOptions *connection_options) {
          IMP original_imp = original_imp_slot->load(std::memory_order_acquire);
          if (HasActiveSceneFrame(scene, will_connect_sel)) {
            InvokeOriginalOrForwardWillConnect(self, will_connect_sel, original_imp, scene, session,
                                               connection_options);
            return;
          }

          NSArray<NSURL *> *url_snapshots =
              SnapshotURLsFromContexts(connection_options.URLContexts);
          NSArray<NSUserActivity *> *activity_snapshots =
              SnapshotWebUserActivitiesFromSet(connection_options.userActivities);
#if FIREBASE_PLATFORM_IOS
          NSDictionary *notif_user_info = nil;
          NSString *notif_action_identifier = nil;
          UNNotificationResponse *notification_response = connection_options.notificationResponse;
          if (notification_response != nil) {
            NSDictionary *raw_user_info =
                notification_response.notification.request.content.userInfo;
            if ([raw_user_info isKindOfClass:[NSDictionary class]]) {
              notif_user_info = [raw_user_info copy];
            }
            NSString *raw_action = notification_response.actionIdentifier;
            if ([raw_action isKindOfClass:[NSString class]]) {
              notif_action_identifier = [raw_action copy];
            }
          }
#endif  // FIREBASE_PLATFORM_IOS
          const bool gul_scene_proxy_active = IsGULSceneProxyActiveForOpenURL(self);
          MaybeAttachLazyGULAppDelegateObservers();

          ActiveSceneDispatchFrame frame;
          frame.scene = scene;
          frame.selector = will_connect_sel;
          frame.is_cold_launch = true;
          frame.previous = g_active_scene_frame;
          g_active_scene_frame = &frame;
          @try {
            InvokeOriginalOrForwardWillConnect(self, will_connect_sel, original_imp, scene, session,
                                               connection_options);
          } @finally {
            g_active_scene_frame = frame.previous;
          }

#if FIREBASE_PLATFORM_IOS
          if (notif_user_info != nil) {
            DispatchNotificationResponse(notif_user_info, notif_action_identifier);
          }
#endif  // FIREBASE_PLATFORM_IOS

          for (NSURL *url in url_snapshots) {
            NSString *canonical = url.absoluteString;
            if (canonical.length == 0) continue;
            if (frame.handled_urls_by_app_delegate != nil &&
                [frame.handled_urls_by_app_delegate containsObject:canonical]) {
              continue;
            }
            DispatchUrlEvent(url, /*is_cold_launch=*/true, gul_scene_proxy_active);
          }

          for (NSUserActivity *activity in activity_snapshots) {
            NSString *canonical = activity.webpageURL.absoluteString;
            if (canonical.length == 0) continue;
            if (frame.handled_activities_by_app_delegate != nil &&
                [frame.handled_activities_by_app_delegate containsObject:canonical]) {
              continue;
            }
            DispatchUserActivityEvent(activity, /*is_cold_launch=*/true);
          }
        };
      });

  SEL open_urls_sel = @selector(scene:openURLContexts:);
  InstallTrampolineForSelector(
      base_class, open_urls_sel, encoding_class, /*add_if_missing=*/true,
      /*unwrap_dynamic_wrappers=*/false, /*wrapped_gul_app_delegate_donor=*/false,
      ^id(OriginalImpSlot original_imp_slot) {
        return ^(id self, UIScene *scene, NSSet<UIOpenURLContext *> *url_contexts) {
          IMP original_imp = original_imp_slot->load(std::memory_order_acquire);
          if (HasActiveSceneFrame(scene, open_urls_sel) || HasEnclosingWillConnectFrame(scene)) {
            InvokeOriginalOrForwardOpenURLContexts(self, open_urls_sel, original_imp, scene,
                                                   url_contexts);
            return;
          }

          NSArray<NSURL *> *url_snapshots = SnapshotURLsFromContexts(url_contexts);
          const bool gul_scene_proxy_active = IsGULSceneProxyActiveForOpenURL(self);
          MaybeAttachLazyGULAppDelegateObservers();

          ActiveSceneDispatchFrame frame;
          frame.scene = scene;
          frame.selector = open_urls_sel;
          frame.is_cold_launch = false;
          frame.previous = g_active_scene_frame;
          g_active_scene_frame = &frame;
          @try {
            InvokeOriginalOrForwardOpenURLContexts(self, open_urls_sel, original_imp, scene,
                                                   url_contexts);
          } @finally {
            g_active_scene_frame = frame.previous;
          }

          for (NSURL *url in url_snapshots) {
            NSString *canonical = url.absoluteString;
            if (canonical.length == 0) continue;
            if (frame.handled_urls_by_app_delegate != nil &&
                [frame.handled_urls_by_app_delegate containsObject:canonical]) {
              continue;
            }
            DispatchUrlEvent(url, /*is_cold_launch=*/false, gul_scene_proxy_active);
          }
        };
      });

  SEL continue_activity_sel = @selector(scene:continueUserActivity:);
  InstallTrampolineForSelector(
      base_class, continue_activity_sel, encoding_class, /*add_if_missing=*/true,
      /*unwrap_dynamic_wrappers=*/false, /*wrapped_gul_app_delegate_donor=*/false,
      ^id(OriginalImpSlot original_imp_slot) {
        return ^(id self, UIScene *scene, NSUserActivity *user_activity) {
          IMP original_imp = original_imp_slot->load(std::memory_order_acquire);
          if (HasActiveSceneFrame(scene, continue_activity_sel) ||
              HasEnclosingWillConnectFrame(scene)) {
            InvokeOriginalOrForwardContinueUserActivity(self, continue_activity_sel, original_imp,
                                                        scene, user_activity);
            return;
          }

          NSUserActivity *activity_snapshot = SnapshotWebUserActivity(user_activity);
          MaybeAttachLazyGULAppDelegateObservers();

          ActiveSceneDispatchFrame frame;
          frame.scene = scene;
          frame.selector = continue_activity_sel;
          frame.is_cold_launch = false;
          frame.previous = g_active_scene_frame;
          g_active_scene_frame = &frame;
          @try {
            InvokeOriginalOrForwardContinueUserActivity(self, continue_activity_sel, original_imp,
                                                        scene, user_activity);
          } @finally {
            g_active_scene_frame = frame.previous;
          }

          if (activity_snapshot != nil) {
            NSString *canonical = activity_snapshot.webpageURL.absoluteString;
            if (canonical.length > 0 &&
                (frame.handled_activities_by_app_delegate == nil ||
                 ![frame.handled_activities_by_app_delegate containsObject:canonical])) {
              DispatchUserActivityEvent(activity_snapshot, /*is_cold_launch=*/false);
            }
          }
        };
      });
}

static void ProcessSceneDelegateClass(Class _Nullable raw_class) {
  Class base_class = UnwrapBaseDelegateClass(raw_class);
  if (base_class == Nil) {
    return;
  }

  if (@available(iOS 13.0, tvOS 13.0, *)) {
    InstallSceneDelegateTrampolines(base_class);
  } else {
    return;
  }

  std::vector<void (^)(Class)> blocks_to_run;
  os_unfair_lock_lock(&g_scene_registry_lock);
  auto &state = GetSceneRegistryState();
  bool already_seen = false;
  for (Class existing : state.seen_scene_delegate_classes) {
    if (existing == base_class) {
      already_seen = true;
      break;
    }
  }
  if (!already_seen) {
    state.seen_scene_delegate_classes.push_back(base_class);
    blocks_to_run = state.pending_scene_delegate_blocks;
  }
  os_unfair_lock_unlock(&g_scene_registry_lock);

  for (void (^block)(Class) : blocks_to_run) {
    if (block != nil) {
      block(base_class);
    }
  }
}

API_AVAILABLE(ios(13.0), tvos(13.0))
static void ScanConnectedScenesOnMainThread() {
  if (IsRunningInAppExtension()) return;
  NSSet<UIScene *> *connected_scenes = [[UIApplication sharedApplication] connectedScenes];
  for (UIScene *scene in connected_scenes) {
    id delegate = scene.delegate;
    if (delegate != nil) {
      ProcessSceneDelegateClass(object_getClass(delegate));
    }
  }
}

API_AVAILABLE(ios(13.0), tvos(13.0))
static void Firebase_UIScene_setDelegate(id self, SEL _cmd, id<UISceneDelegate> delegate) {
  if (delegate != nil) {
    ProcessSceneDelegateClass(object_getClass(delegate));
  }
  IMP original_imp = g_original_scene_setDelegate_imp.load(std::memory_order_acquire);
  if (original_imp != NULL) {
    ((void (*)(id, SEL, id<UISceneDelegate>))original_imp)(self, _cmd, delegate);
  } else {
    NSLog(@"Firebase Error: Original [UIScene setDelegate:] IMP not found.");
  }
}

static void SetupSceneDelegateDiscovery() {
  if (IsRunningInAppExtension()) {
    return;
  }
  NSDictionary *info_dict = [[NSBundle mainBundle] infoDictionary];
  if (!internal::IsSceneDelegateProxyEnabledForInfoDictionary(info_dict)) {
    if (GetLogLevel() <= kLogLevelDebug) {
      NSLog(@"Firebase: UISceneDelegate proxy disabled via Info.plist.");
    }
    return;
  }

  if (@available(iOS 13.0, tvOS 13.0, *)) {
    // Path 1a: Pre-register explicit FirebaseSceneDelegateClassName if provided.
    id explicit_class_name = info_dict[kFirebaseSceneDelegateClassNameKey];
    if (explicit_class_name != nil) {
      if ([explicit_class_name isKindOfClass:[NSString class]] &&
          ((NSString *)explicit_class_name).length > 0) {
        Class explicit_class = ResolveClassByName((NSString *)explicit_class_name);
        if (explicit_class != Nil) {
          if (GetLogLevel() <= kLogLevelDebug) {
            NSLog(@"Firebase: Pre-registering UISceneDelegate class '%@' from '%@'.",
                  explicit_class_name, kFirebaseSceneDelegateClassNameKey);
          }
          ProcessSceneDelegateClass(explicit_class);
        } else {
          NSLog(@"Firebase Error: Info.plist key '%@' specifies class '%@', which was not found. "
                @"Continuing with automatic UISceneDelegate discovery.",
                kFirebaseSceneDelegateClassNameKey, explicit_class_name);
        }
      } else {
        NSLog(@"Firebase Error: Info.plist key '%@' has an invalid value ('%@'). "
              @"Continuing with automatic UISceneDelegate discovery.",
              kFirebaseSceneDelegateClassNameKey, explicit_class_name);
      }
    }

    // Path 1b: Scan UIApplicationSceneManifest -> UISceneConfigurations.
    id manifest = info_dict[kUIApplicationSceneManifestKey];
    if ([manifest isKindOfClass:[NSDictionary class]]) {
      id configurations = ((NSDictionary *)manifest)[kUISceneConfigurationsKey];
      if ([configurations isKindOfClass:[NSDictionary class]]) {
        for (id role_key in (NSDictionary *)configurations) {
          id role_entries = ((NSDictionary *)configurations)[role_key];
          if (![role_entries isKindOfClass:[NSArray class]]) {
            continue;
          }
          for (id config_entry in (NSArray *)role_entries) {
            if (![config_entry isKindOfClass:[NSDictionary class]]) {
              continue;
            }
            id delegate_class_name = ((NSDictionary *)config_entry)[kUISceneDelegateClassNameKey];
            if (![delegate_class_name isKindOfClass:[NSString class]] ||
                ((NSString *)delegate_class_name).length == 0) {
              continue;
            }
            Class delegate_class = ResolveClassByName((NSString *)delegate_class_name);
            if (delegate_class != Nil) {
              ProcessSceneDelegateClass(delegate_class);
            } else if (GetLogLevel() <= kLogLevelDebug) {
              NSLog(@"Firebase: UISceneDelegateClassName '%@' in UIApplicationSceneManifest could "
                    @"not be resolved at +load.",
                    delegate_class_name);
            }
          }
        }
      }
    }

    // Path 2: Swizzle -[UIScene setDelegate:] using dynamic class lookup (no hard-linked UIScene).
    Class ui_scene_class = NSClassFromString(@"UIScene");
    if (ui_scene_class != Nil) {
      Method original_method = class_getInstanceMethod(ui_scene_class, @selector(setDelegate:));
      if (original_method != NULL) {
        IMP expected_imp = method_getImplementation(original_method);
        g_original_scene_setDelegate_imp.store(expected_imp, std::memory_order_release);
        IMP previous_imp =
            method_setImplementation(original_method, (IMP)Firebase_UIScene_setDelegate);
        if (previous_imp != NULL && previous_imp != expected_imp) {
          g_original_scene_setDelegate_imp.store(previous_imp, std::memory_order_release);
        }
      } else {
        NSLog(@"Firebase Error: Original [UIScene setDelegate:] method not found for swizzling.");
      }
    }

    // Path 3: Observe AppDelegate scene configuration and synchronous bridge methods.
    RunOnAppDelegateClasses(^(Class app_delegate_class) {
      if (@available(iOS 13.0, tvOS 13.0, *)) {
        HookAppDelegateSceneAndSyncObservers(app_delegate_class);
      }
    });

    // Path 4: Track launch completion and UISceneWillConnectNotification fallback.
    [[NSNotificationCenter defaultCenter]
        addObserverForName:UIApplicationDidFinishLaunchingNotification
                    object:nil
                     queue:nil
                usingBlock:^(NSNotification *_Nonnull notification) {
                  (void)notification;
                  g_application_did_finish_launching.store(true, std::memory_order_release);
                }];

    // If this framework is loaded dynamically after UIApplicationDidFinishLaunchingNotification
    // has already fired, mark launch complete once the main queue runs so late-registered
    // observers still trigger connected-scene scanning.
    dispatch_async(dispatch_get_main_queue(), ^{
      g_application_did_finish_launching.store(true, std::memory_order_release);
    });

    if (ui_scene_class != Nil) {
      [[NSNotificationCenter defaultCenter]
          addObserverForName:UISceneWillConnectNotification
                      object:nil
                       queue:nil
                  usingBlock:^(NSNotification *_Nonnull notification) {
                    if (@available(iOS 13.0, tvOS 13.0, *)) {
                      if (![notification.object isKindOfClass:ui_scene_class]) {
                        return;
                      }
                      UIScene *scene = (UIScene *)notification.object;
                      id delegate = scene.delegate;
                      if (delegate != nil) {
                        ProcessSceneDelegateClass(object_getClass(delegate));
                      }
                    }
                  }];
    }
  }
}

}  // namespace

bool IsSceneDelegateProxyEnabled() {
  if (IsRunningInAppExtension()) {
    return false;
  }
  return internal::IsSceneDelegateProxyEnabledForInfoDictionary(
      [[NSBundle mainBundle] infoDictionary]);
}

void RunOnSceneDelegateClasses(void (^block)(Class)) {
  if (block == nil || !IsSceneDelegateProxyEnabled() || IsRunningInAppExtension()) {
    return;
  }
  void (^copied_block)(Class) = [block copy];

  std::vector<Class> existing_classes;
  os_unfair_lock_lock(&g_scene_registry_lock);
  auto &state = GetSceneRegistryState();
  existing_classes = state.seen_scene_delegate_classes;
  state.pending_scene_delegate_blocks.push_back(copied_block);
  os_unfair_lock_unlock(&g_scene_registry_lock);

  for (Class cls : existing_classes) {
    if (cls != Nil) {
      copied_block(cls);
    }
  }

  if (g_application_did_finish_launching.load(std::memory_order_acquire)) {
    if (@available(iOS 13.0, tvOS 13.0, *)) {
      DispatchAsyncSafeMainQueue(^{
        if (@available(iOS 13.0, tvOS 13.0, *)) {
          ScanConnectedScenesOnMainThread();
        }
      });
    }
  }
}

void RegisterSceneEventHandler(const SceneEventHandler &handler) {
  if (handler.name == nullptr || handler.name[0] == '\0') {
    NSLog(@"Firebase Error: RegisterSceneEventHandler called with null or empty handler name.");
    return;
  }
  std::string name(handler.name);
  SceneEventHandlerEntry entry;
  entry.name = name;
  entry.on_open_url = handler.on_open_url ? [handler.on_open_url copy] : nil;
  entry.on_continue_user_activity =
      handler.on_continue_user_activity ? [handler.on_continue_user_activity copy] : nil;
  entry.on_notification_response =
      handler.on_notification_response ? [handler.on_notification_response copy] : nil;

  bool duplicate = false;
  bool full = false;
  os_unfair_lock_lock(&g_scene_registry_lock);
  auto &state = GetSceneRegistryState();
  for (const auto &existing : state.handlers) {
    if (existing.name == name) {
      duplicate = true;
      break;
    }
  }
  if (!duplicate) {
    if (state.handlers.size() >= internal::kMaxSceneEventHandlers) {
      full = true;
    } else {
      entry.bit = uint64_t{1} << state.handlers.size();
      state.handlers.push_back(std::move(entry));
    }
  }
  os_unfair_lock_unlock(&g_scene_registry_lock);

  if (duplicate) {
    NSLog(@"Firebase Error: SceneEventHandler '%s' is already registered.", handler.name);
  } else if (full) {
    NSLog(@"Firebase Error: SceneEventHandler registry is full (max %zu); cannot register '%s'.",
          internal::kMaxSceneEventHandlers, handler.name);
  }
}

void FlushPendingColdLaunchSceneEventsForHandler(const char *handler_name) {
  if (handler_name == nullptr || handler_name[0] == '\0') {
    return;
  }
  std::string target_name(handler_name);
  uint64_t handler_bit = 0;
  bool (^on_open_url)(NSURL *, bool, bool) = nil;
  bool (^on_continue_user_activity)(NSUserActivity *, bool) = nil;
  std::vector<internal::ColdLaunchEventBuffer<NSURL *>::PendingEntry> pending_urls;
  std::vector<internal::ColdLaunchEventBuffer<NSUserActivity *>::PendingEntry> pending_activities;

  // Phase 1: Snapshot handler callbacks and atomically claim pending events under lock.
  os_unfair_lock_lock(&g_scene_registry_lock);
  auto &state = GetSceneRegistryState();
  for (const auto &entry : state.handlers) {
    if (entry.name == target_name) {
      handler_bit = entry.bit;
      on_open_url = entry.on_open_url;
      on_continue_user_activity = entry.on_continue_user_activity;
      break;
    }
  }
  if (handler_bit != 0) {
    if (on_open_url != nil) {
      pending_urls = state.cold_launch_urls.ClaimPendingForHandler(handler_bit);
    }
    if (on_continue_user_activity != nil) {
      pending_activities = state.cold_launch_activities.ClaimPendingForHandler(handler_bit);
    }
  }
  os_unfair_lock_unlock(&g_scene_registry_lock);

  if (handler_bit == 0 || (pending_urls.empty() && pending_activities.empty())) {
    return;
  }

  // Invoke product handlers strictly outside os_unfair_lock, bypassing SceneEventDedupCache.
  // Phase 2 runs in @finally so Objective-C exceptions never strand in_flight_mask bits, while
  // retired ARC payloads stay alive until after os_unfair_lock_unlock.
  std::vector<uint64_t> claimed_url_ids;
  std::vector<uint64_t> claimed_activity_ids;
  std::vector<uint64_t> delivered_url_ids;
  std::vector<uint64_t> delivered_activity_ids;
  std::vector<NSURL *> retired_urls;
  std::vector<NSUserActivity *> retired_activities;
  @try {
    if (on_open_url != nil) {
      delivered_url_ids.reserve(pending_urls.size());
      for (const auto &item : pending_urls) {
        if (on_open_url(item.payload, /*is_cold_launch=*/true, /*gul_scene_proxy_active=*/false)) {
          delivered_url_ids.push_back(item.id);
        }
      }
    }

    if (on_continue_user_activity != nil) {
      delivered_activity_ids.reserve(pending_activities.size());
      for (const auto &item : pending_activities) {
        if (on_continue_user_activity(item.payload, /*is_cold_launch=*/true)) {
          delivered_activity_ids.push_back(item.id);
        }
      }
    }
  } @finally {
    claimed_url_ids.reserve(pending_urls.size());
    for (const auto &item : pending_urls) {
      claimed_url_ids.push_back(item.id);
    }
    claimed_activity_ids.reserve(pending_activities.size());
    for (const auto &item : pending_activities) {
      claimed_activity_ids.push_back(item.id);
    }

    os_unfair_lock_lock(&g_scene_registry_lock);
    auto &state_after = GetSceneRegistryState();
    if (!claimed_url_ids.empty()) {
      state_after.cold_launch_urls.CompleteDelivery(claimed_url_ids, delivered_url_ids, handler_bit,
                                                    &retired_urls);
    }
    if (!claimed_activity_ids.empty()) {
      state_after.cold_launch_activities.CompleteDelivery(
          claimed_activity_ids, delivered_activity_ids, handler_bit, &retired_activities);
    }
    os_unfair_lock_unlock(&g_scene_registry_lock);
  }
}

bool IsPlatformAppConfigured() {
  if (g_platform_app_configured.load(std::memory_order_acquire)) {
    return true;
  }
  Class fir_app_class = NSClassFromString(@"FIRApp");
  SEL sel = NSSelectorFromString(@"isDefaultAppConfigured");
  if (fir_app_class != Nil && [fir_app_class respondsToSelector:sel]) {
    BOOL (*func)(id, SEL) = (BOOL (*)(id, SEL))objc_msgSend;
    if (func(fir_app_class, sel)) {
      g_platform_app_configured.store(true, std::memory_order_release);
      return true;
    }
  }
  return false;
}

void NotifyPlatformAppConfigured() {
  g_platform_app_configured.store(true, std::memory_order_release);
  FlushPendingColdLaunchSceneEventsForHandler("analytics");
}

namespace internal {

void ResetSceneDelegateStateForTesting() {
  std::vector<void (^)(Class)> discarded_blocks;
  std::vector<SceneEventHandlerEntry> discarded_handlers;
  std::vector<NSURL *> discarded_urls;
  std::vector<NSUserActivity *> discarded_activities;

  os_unfair_lock_lock(&g_scene_registry_lock);
  auto &state = GetSceneRegistryState();
  state.seen_scene_delegate_classes.clear();
  discarded_blocks.swap(state.pending_scene_delegate_blocks);
  discarded_handlers.swap(state.handlers);
  state.dedup_cache.Reset();
  state.cold_launch_urls.Clear(&discarded_urls);
  state.cold_launch_activities.Clear(&discarded_activities);
  os_unfair_lock_unlock(&g_scene_registry_lock);

  g_platform_app_configured.store(false, std::memory_order_release);
  g_active_scene_frame = nullptr;
}

bool IsSceneDelegateProxyEnabledForInfoDictionary(NSDictionary *_Nullable info_dict) {
  if (IsProxyKeyDisabled(info_dict, kFirebaseAppDelegateProxyEnabledKey)) {
    return false;
  }
  if (IsProxyKeyDisabled(info_dict, kGoogleUtilitiesAppDelegateProxyEnabledKey)) {
    return false;
  }
  return true;
}

void ProcessSceneDelegateClassForTesting(Class delegate_class) {
  ProcessSceneDelegateClass(delegate_class);
}

void HookAppDelegateObserversForTesting(Class app_delegate_class) {
  if (@available(iOS 13.0, tvOS 13.0, *)) {
    HookAppDelegateSceneAndSyncObservers(app_delegate_class);
  }
}

Class _Nullable UnwrapBaseDelegateClassForTesting(Class _Nullable raw_class) {
  return UnwrapBaseDelegateClass(raw_class);
}

}  // namespace internal

#endif  // FIREBASE_IOS_UISCENE_SUPPORTED

}  // namespace util
}  // namespace firebase

#if FIREBASE_IOS_UISCENE_SUPPORTED
// Private NSObject loader avoids defining a category on UIScene (which would
// emit a hard-linked _OBJC_CLASS_$_UIScene symbol on OS versions earlier than
// iOS 13). Linked whenever app_ios.mm references util_ios symbols.
@interface FIRCPPSceneDelegateLoader : NSObject
@end

@implementation FIRCPPSceneDelegateLoader

+ (void)load {
  static dispatch_once_t once_token;
  dispatch_once(&once_token, ^{
    firebase::util::SetupSceneDelegateDiscovery();
  });
}

@end
#endif  // FIREBASE_IOS_UISCENE_SUPPORTED
