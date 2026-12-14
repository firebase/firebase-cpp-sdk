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

#import <Foundation/Foundation.h>

#import "FIRAnalytics+Consent.h"
#import "FIRAnalytics+OnDevice.h"
#import "FIRAnalytics.h"
#if __has_include("FIRAnalytics+AppDelegate.h")
#import "FIRAnalytics+AppDelegate.h"
#endif

#include <cassert>
#include <cstdint>
#include "analytics/src/analytics_common.h"
#include "analytics/src/include/firebase/analytics.h"

// Include the generated Swift header for the C++ bridge.
#include "firebase_analytics-Swift.h"

#include "app/src/assert.h"
#include "app/src/include/firebase/internal/mutex.h"
#include "app/src/include/firebase/version.h"
#include "app/src/log.h"
#include "app/src/no_destructor.h"
#include "app/src/thread.h"
#include "app/src/time.h"
#include "app/src/util.h"
#include "app/src/util_ios.h"

namespace firebase {
namespace analytics {

// Used to workaround b/143656277 and b/110166640
class AnalyticsDataResetter {
 private:
  enum ResetState {
    kResetStateNone = 0,
    kResetStateRequested,
    kResetStateRetry,
  };

 public:
  // Initialize the class.
  AnalyticsDataResetter() : reset_state_(kResetStateNone), reset_timestamp_(0) {}

  // Reset analytics data.
  void Reset() {
    MutexLock lock(mutex_);
    reset_timestamp_ = firebase::internal::GetTimestampEpoch();
    reset_state_ = kResetStateRequested;
    instance_id_ = util::StringFromNSString([FIRAnalytics appInstanceID]);
    [FIRAnalytics resetAnalyticsData];
  }

  // Get the instance ID, returning a non-empty string if it's valid or an empty string if it's
  // still being reset.
  std::string GetInstanceId() {
    MutexLock lock(mutex_);
    std::string current_instance_id = util::StringFromNSString([FIRAnalytics appInstanceID]);
    uint64_t reset_time_elapsed_milliseconds = GetResetTimeElapsedMilliseconds();
    switch (reset_state_) {
      case kResetStateNone:
        break;
      case kResetStateRequested:
        if (reset_time_elapsed_milliseconds >= kResetRetryIntervalMilliseconds) {
          // Firebase Analytics on iOS can take a while to initialize, in this case we try to reset
          // again if the instance ID hasn't changed for a while.
          reset_state_ = kResetStateRetry;
          reset_timestamp_ = firebase::internal::GetTimestampEpoch();
          [FIRAnalytics resetAnalyticsData];
          return std::string();
        }
        FIREBASE_CASE_FALLTHROUGH;

      case kResetStateRetry:
        if ((current_instance_id.empty() || current_instance_id == instance_id_) &&
            reset_time_elapsed_milliseconds < kResetTimeoutMilliseconds) {
          return std::string();
        }
        break;
    }
    instance_id_ = current_instance_id;
    return current_instance_id;
  }

 private:
  // Get the time elapsed in milliseconds since reset was requested.
  uint64_t GetResetTimeElapsedMilliseconds() const {
    return firebase::internal::GetTimestampEpoch() - reset_timestamp_;
  }

 private:
  Mutex mutex_;
  // Reset attempt.
  ResetState reset_state_;
  // When a reset was last requested.
  uint64_t reset_timestamp_;
  // Instance ID before it was reset.
  std::string instance_id_;

  // Time to wait before trying to reset again.
  static const uint64_t kResetRetryIntervalMilliseconds;
  // Time to wait before giving up on resetting the ID.
  static const uint64_t kResetTimeoutMilliseconds;
};

DEFINE_FIREBASE_VERSION_STRING(FirebaseAnalytics);

const uint64_t AnalyticsDataResetter::kResetRetryIntervalMilliseconds = 1000;
const uint64_t AnalyticsDataResetter::kResetTimeoutMilliseconds = 5000;

static const double kMillisecondsPerSecond = 1000.0;
static Mutex& AnalyticsMutex() {
  static NoDestructor<Mutex> mutex;
  return *mutex;
}
static bool g_initialized = false;
static AnalyticsDataResetter* g_resetter = nullptr;

// Initialize the API.
void Initialize(const ::firebase::App& app) {
  {
    MutexLock lock(AnalyticsMutex());
    g_initialized = true;
    g_resetter = new AnalyticsDataResetter();
    internal::RegisterTerminateOnDefaultAppDestroy();
    internal::FutureData::Create();
  }
#if FIREBASE_IOS_UISCENE_SUPPORTED
  util::FlushPendingColdLaunchSceneEventsForHandler("analytics");
#endif  // FIREBASE_IOS_UISCENE_SUPPORTED
}

namespace internal {

// Determine whether the analytics module is initialized.
bool IsInitialized() { return g_initialized; }

}  // namespace internal

// Terminate the API.
void Terminate() {
  MutexLock lock(AnalyticsMutex());
  internal::FutureData::Destroy();
  internal::UnregisterTerminateOnDefaultAppDestroy();
  delete g_resetter;
  g_resetter = nullptr;
  g_initialized = false;
}

// Enable / disable measurement and reporting.
void SetAnalyticsCollectionEnabled(bool enabled) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  [FIRAnalytics setAnalyticsCollectionEnabled:enabled];
}

void SetConsent(const std::map<ConsentType, ConsentStatus>& consent_settings) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  NSMutableDictionary* consent_settings_dict =
      [[NSMutableDictionary alloc] initWithCapacity:consent_settings.size()];
  for (auto it = consent_settings.begin(); it != consent_settings.end(); ++it) {
    FIRConsentType consent_type;
    switch (it->first) {
      case kConsentTypeAdStorage:
        consent_type = FIRConsentTypeAdStorage;
        break;
      case kConsentTypeAnalyticsStorage:
        consent_type = FIRConsentTypeAnalyticsStorage;
        break;
      case kConsentTypeAdUserData:
        consent_type = FIRConsentTypeAdUserData;
        break;
      case kConsentTypeAdPersonalization:
        consent_type = FIRConsentTypeAdPersonalization;
        break;
      default:
        LogError("Unknown ConsentType value: %d", it->first);
        return;
    };
    FIRConsentStatus consent_status;
    switch (it->second) {
      case kConsentStatusGranted:
        consent_status = FIRConsentStatusGranted;
        break;
      case kConsentStatusDenied:
        consent_status = FIRConsentStatusDenied;
        break;
      default:
        LogError("Unknown ConsentStatus value: %d", it->second);
        return;
    };
    [consent_settings_dict setObject:consent_status forKey:consent_type];
  }
  [FIRAnalytics setConsent:consent_settings_dict];
}

// Due to overloads of LogEvent(), it's possible for users to call variants that require a
// string with a nullptr.  To prevent a crash and instead yield a warning, pass an empty string
// to logEventWithName: methods instead.  See b/30061553 for the background.
NSString* SafeString(const char* event_name) { return @(event_name ? event_name : ""); }

// Log an event with one string parameter.
void LogEvent(const char* name, const char* parameter_name, const char* parameter_value) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  [FIRAnalytics logEventWithName:@(name)
                      parameters:@{SafeString(parameter_name) : SafeString(parameter_value)}];
}

// Log an event with one double parameter.
void LogEvent(const char* name, const char* parameter_name, const double parameter_value) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  [FIRAnalytics
      logEventWithName:@(name)
            parameters:@{SafeString(parameter_name) : [NSNumber numberWithDouble:parameter_value]}];
}

// Log an event with one 64-bit integer parameter.
void LogEvent(const char* name, const char* parameter_name, const int64_t parameter_value) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  [FIRAnalytics logEventWithName:@(name)
                      parameters:@{
                        SafeString(parameter_name) : [NSNumber numberWithLongLong:parameter_value]
                      }];
}

/// Log an event with one integer parameter (stored as a 64-bit integer).
void LogEvent(const char* name, const char* parameter_name, const int parameter_value) {
  LogEvent(name, parameter_name, static_cast<int64_t>(parameter_value));
}

/// Log an event with no parameters.
void LogEvent(const char* name) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  [FIRAnalytics logEventWithName:@(name) parameters:@{}];
}

Future<void> LogAppleTransaction(const char* transaction_id) {
  MutexLock lock(AnalyticsMutex());
  FIREBASE_ASSERT_RETURN(Future<void>(), internal::IsInitialized());

  auto* api = internal::FutureData::Get()->api();
  const auto future_handle = api->SafeAlloc<void>(internal::kAnalyticsFnLogAppleTransaction);

  if (!transaction_id) {
    api->Complete(future_handle, -1, "Transaction ID is null");
    return Future<void>(api, future_handle.get());
  }

  [AppleTransactionVerifier
      verifyWithTransactionId:SafeString(transaction_id)
                   completion:^(BOOL isFound) {
                     MutexLock lock(AnalyticsMutex());
                     if (!internal::IsInitialized()) return;

                     auto* api = internal::FutureData::Get()->api();
                     if (isFound) {
                       api->Complete(future_handle, 0, "");
                     } else {
                       api->Complete(future_handle, -1, "StoreKit 2 transaction not found.");
                     }
                   }];

  return Future<void>(api, future_handle.get());
}

Future<void> LogAppleTransactionLastResult() {
  MutexLock lock(AnalyticsMutex());
  FIREBASE_ASSERT_RETURN(Future<void>(), internal::IsInitialized());
  return static_cast<const Future<void>&>(
      internal::FutureData::Get()->api()->LastResult(internal::kAnalyticsFnLogAppleTransaction));
}

// Declared here so that it can be used, defined below.
NSDictionary* MapToDictionary(const std::map<Variant, Variant>& map);

// Converts the given vector of Maps into an ObjC NSArray of ObjC NSDictionaries.
NSArray* VectorOfMapsToArray(const std::vector<Variant>& vector) {
  NSMutableArray* array = [NSMutableArray arrayWithCapacity:vector.size()];
  for (const Variant& element : vector) {
    if (element.is_map()) {
      NSDictionary* dict = MapToDictionary(element.map());
      [array addObject:dict];
    } else {
      LogError("VectorOfMapsToArray: Unsupported type (%s) within vector.",
               Variant::TypeName(element.type()));
    }
  }
  return array;
}

// Converts and adds the Variant to the given Dictionary.
bool AddVariantToDictionary(NSMutableDictionary* dict, NSString* key, const Variant& value) {
  if (value.is_int64()) {
    [dict setObject:[NSNumber numberWithLongLong:value.int64_value()] forKey:key];
  } else if (value.is_double()) {
    [dict setObject:[NSNumber numberWithDouble:value.double_value()] forKey:key];
  } else if (value.is_string()) {
    [dict setObject:SafeString(value.string_value()) forKey:key];
  } else if (value.is_bool()) {
    // Just use integer 0 or 1.
    [dict setObject:[NSNumber numberWithLongLong:value.bool_value() ? 1 : 0] forKey:key];
  } else if (value.is_null()) {
    // Just use integer 0 for null.
    [dict setObject:[NSNumber numberWithLongLong:0] forKey:key];
  } else if (value.is_vector()) {
    NSArray* array = VectorOfMapsToArray(value.vector());
    [dict setObject:array forKey:key];
  } else if (value.is_map()) {
    NSDictionary* inner_dict = MapToDictionary(value.map());
    [dict setObject:inner_dict forKey:key];
  } else {
    // A Variant type that couldn't be handled was passed in.
    return false;
  }
  return true;
}

// Converts the given map into an ObjC dictionary of ObjC objects.
NSDictionary* MapToDictionary(const std::map<Variant, Variant>& map) {
  NSMutableDictionary* dict = [NSMutableDictionary dictionaryWithCapacity:map.size()];
  for (const auto& pair : map) {
    // Only add elements that use a string key
    if (!pair.first.is_string()) {
      continue;
    }
    NSString* key = SafeString(pair.first.string_value());
    const Variant& value = pair.second;
    if (!AddVariantToDictionary(dict, key, value)) {
      LogError("MapToDictionary: Unsupported type (%s) within map with key %s.",
               Variant::TypeName(value.type()), key);
    }
  }
  return dict;
}

// Log an event with associated parameters.
void LogEvent(const char* name, const Parameter* parameters, size_t number_of_parameters) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  NSMutableDictionary* parameters_dict =
      [NSMutableDictionary dictionaryWithCapacity:number_of_parameters];
  for (size_t i = 0; i < number_of_parameters; ++i) {
    const Parameter& parameter = parameters[i];
    NSString* parameter_name = SafeString(parameter.name);
    if (!AddVariantToDictionary(parameters_dict, parameter_name, parameter.value)) {
      // A Variant type that couldn't be handled was passed in.
      LogError("LogEvent(%s): %s is not a valid parameter value type. "
               "No event was logged.",
               parameter.name, Variant::TypeName(parameter.value.type()));
    }
  }
  [FIRAnalytics logEventWithName:@(name) parameters:parameters_dict];
}

// log an event and the associated parameters via a vector.
void LogEvent(const char* name, const std::vector<Parameter>& parameters) {
  LogEvent(name, parameters.data(), parameters.size());
}

// Sets the default event parameter
void SetDefaultEventParameters(const Parameter* parameters, size_t number_of_parameters) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());

  if (!parameters || number_of_parameters == 0) {
    [FIRAnalytics setDefaultEventParameters:nil];
    return;
  }

  NSMutableDictionary* parameters_dict =
      [NSMutableDictionary dictionaryWithCapacity:number_of_parameters];
  for (size_t i = 0; i < number_of_parameters; ++i) {
    const Parameter& parameter = parameters[i];
    NSString* parameter_name = SafeString(parameter.name);
    if (!AddVariantToDictionary(parameters_dict, parameter_name, parameter.value)) {
      // A Variant type that couldn't be handled was passed in.
      LogError("SetDefaultEventParameters(%s): %s is not a valid parameter value type. "
               "The parameter was not added.",
               parameter.name, Variant::TypeName(parameter.value.type()));
    }
  }
  [FIRAnalytics setDefaultEventParameters:parameters_dict];
}

// Sets the default event parameters via a vector
void SetDefaultEventParameters(const std::vector<Parameter>& parameters) {
  SetDefaultEventParameters(parameters.data(), parameters.size());
}

/// Initiates on-device conversion measurement given a user email address on iOS (no-op on
/// Android). On iOS, requires dependency GoogleAppMeasurementOnDeviceConversion to be linked
/// in, otherwise it is a no-op.
void InitiateOnDeviceConversionMeasurementWithEmailAddress(const char* email_address) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  [FIRAnalytics initiateOnDeviceConversionMeasurementWithEmailAddress:@(email_address)];
}

/// Initiates on-device conversion measurement given a phone number on iOS (no-op on
/// Android). On iOS, requires dependency GoogleAppMeasurementOnDeviceConversion to be linked
/// in, otherwise it is a no-op.
void InitiateOnDeviceConversionMeasurementWithPhoneNumber(const char* phone_number) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  [FIRAnalytics initiateOnDeviceConversionMeasurementWithPhoneNumber:@(phone_number)];
}

/// Initiates on-device conversion measurement given a hashed user email address
/// on iOS (no-op on Android). On iOS, requires dependency
/// GoogleAppMeasurementOnDeviceConversion to be linked in, otherwise it is a
/// no-op.
void InitiateOnDeviceConversionMeasurementWithHashedEmailAddress(
    std::vector<unsigned char> hashed_email) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  NSData* hashed_email_data =
      firebase::util::BytesToNSData(hashed_email.data(), hashed_email.size());
  [FIRAnalytics initiateOnDeviceConversionMeasurementWithHashedEmailAddress:hashed_email_data];
}

/// Initiates on-device conversion measurement given a hashed phone number on
/// iOS (no-op on Android). On iOS, requires dependency
/// GoogleAppMeasurementOnDeviceConversion to be linked in, otherwise it is a
/// no-op.
void InitiateOnDeviceConversionMeasurementWithHashedPhoneNumber(
    std::vector<unsigned char> hashed_phone) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  NSData* hashed_phone_data =
      firebase::util::BytesToNSData(hashed_phone.data(), hashed_phone.size());
  [FIRAnalytics initiateOnDeviceConversionMeasurementWithHashedPhoneNumber:hashed_phone_data];
}

// Set a user property to the given value.
void SetUserProperty(const char* name, const char* value) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  [FIRAnalytics setUserPropertyString:(value ? @(value) : nil) forName:@(name)];
}

// Sets the user ID property. This feature must be used in accordance with
// <a href="https://www.google.com/policies/privacy">
// Google's Privacy Policy</a>
void SetUserId(const char* user_id) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  [FIRAnalytics setUserID:(user_id ? @(user_id) : nil)];
}

// Sets the duration of inactivity that terminates the current session.
void SetSessionTimeoutDuration(int64_t milliseconds) {
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  [FIRAnalytics
      setSessionTimeoutInterval:static_cast<NSTimeInterval>(milliseconds) / kMillisecondsPerSecond];
}

void ResetAnalyticsData() {
  MutexLock lock(AnalyticsMutex());
  FIREBASE_ASSERT_RETURN_VOID(internal::IsInitialized());
  g_resetter->Reset();
}

// No-Op on iOS and Android. Only used in Windows desktop apps.
void SetLogCallback(const LogCallback&) {}

// No-Op on iOS and Android. Only used in Windows desktop apps.
void NotifyAppLifecycleChange(AppLifecycleState) {}

// NO-OP in Android and iOS. Only used in Windows.
bool IsDesktopInitialized() { return false; }

// NO-OP in Android and iOS. Only used in Windows.
void SetDesktopDebugMode(bool) {}

Future<std::string> GetAnalyticsInstanceId() {
  MutexLock lock(AnalyticsMutex());
  FIREBASE_ASSERT_RETURN(Future<std::string>(), internal::IsInitialized());
  auto* api = internal::FutureData::Get()->api();
  const auto future_handle =
      api->SafeAlloc<std::string>(internal::kAnalyticsFnGetAnalyticsInstanceId);
  static int kPollTimeMs = 100;
  Thread get_id_thread(
      [](SafeFutureHandle<std::string>* handle) {
        for (;;) {
          {
            MutexLock lock(AnalyticsMutex());
            if (!internal::IsInitialized()) break;
            std::string instance_id = g_resetter->GetInstanceId();
            if (!instance_id.empty()) {
              internal::FutureData::Get()->api()->CompleteWithResult(*handle, 0, "", instance_id);
              break;
            }
          }
          firebase::internal::Sleep(kPollTimeMs);
        }
        delete handle;
      },
      new SafeFutureHandle<std::string>(future_handle));
  get_id_thread.Detach();
  return Future<std::string>(api, future_handle.get());
}

Future<std::string> GetAnalyticsInstanceIdLastResult() {
  MutexLock lock(AnalyticsMutex());
  FIREBASE_ASSERT_RETURN(Future<std::string>(), internal::IsInitialized());
  return static_cast<const Future<std::string>&>(
      internal::FutureData::Get()->api()->LastResult(internal::kAnalyticsFnGetAnalyticsInstanceId));
}

Future<int64_t> GetSessionId() {
  MutexLock lock(AnalyticsMutex());
  FIREBASE_ASSERT_RETURN(Future<int64_t>(), internal::IsInitialized());
  auto* api = internal::FutureData::Get()->api();
  const auto future_handle = api->SafeAlloc<int64_t>(internal::kAnalyticsFnGetSessionId);
  [FIRAnalytics sessionIDWithCompletion:^(int64_t session_id, NSError* _Nullable error) {
    MutexLock lock(AnalyticsMutex());
    if (!internal::IsInitialized()) return;
    if (error) {
      api->Complete(future_handle, -1, util::NSStringToString(error.localizedDescription).c_str());
    } else {
      api->CompleteWithResult(future_handle, 0, "", session_id);
    }
  }];
  return MakeFuture<int64_t>(api, future_handle);
}

Future<int64_t> GetSessionIdLastResult() {
  MutexLock lock(AnalyticsMutex());
  FIREBASE_ASSERT_RETURN(Future<int64_t>(), internal::IsInitialized());
  return static_cast<const Future<int64_t>&>(
      internal::FutureData::Get()->api()->LastResult(internal::kAnalyticsFnGetSessionId));
}

}  // namespace analytics
}  // namespace firebase

#if FIREBASE_IOS_UISCENE_SUPPORTED
@interface FIRCPPAnalyticsSceneLoader : NSObject
@end

@implementation FIRCPPAnalyticsSceneLoader

+ (void)load {
  static dispatch_once_t once_token;
  dispatch_once(&once_token, ^{
    firebase::util::SceneEventHandler handler;
    handler.name = "analytics";
    handler.on_open_url = ^bool(NSURL* url, bool is_cold_launch, bool gul_scene_proxy_active) {
      (void)is_cold_launch;
      (void)gul_scene_proxy_active;
      if (!firebase::util::IsPlatformAppConfigured()) {
        return false;
      }
      firebase::util::DispatchAsyncSafeMainQueue(^{
        if ([FIRAnalytics respondsToSelector:@selector(handleOpenURL:)]) {
          [FIRAnalytics handleOpenURL:url];
        }
      });
      return true;
    };
    handler.on_continue_user_activity = ^bool(NSUserActivity* activity, bool is_cold_launch) {
      (void)is_cold_launch;
      if (!firebase::util::IsPlatformAppConfigured()) {
        return false;
      }
      firebase::util::DispatchAsyncSafeMainQueue(^{
        if ([FIRAnalytics respondsToSelector:@selector(handleUserActivity:)]) {
          [FIRAnalytics handleUserActivity:activity];
        }
      });
      return true;
    };
    firebase::util::RegisterSceneEventHandler(handler);
  });
}

@end
#endif  // FIREBASE_IOS_UISCENE_SUPPORTED
