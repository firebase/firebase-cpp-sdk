/*
 * Copyright 2026 Google LLC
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

#import "auth/src/ios/fake/FIRActionCodeSettings.h"

NS_ASSUME_NONNULL_BEGIN

@interface FIRActionCodeSettings ()

@property(nonatomic, copy, readwrite, nullable) NSString *androidPackageName;
@property(nonatomic, copy, readwrite, nullable) NSString *androidMinimumVersion;
@property(nonatomic, assign, readwrite) BOOL androidInstallIfNotAvailable;

@end

@implementation FIRActionCodeSettings

- (instancetype)init {
  self = [super init];
  return self;
}

- (void)setAndroidPackageName:(NSString *)androidPackageName
        installIfNotAvailable:(BOOL)installIfNotAvailable
               minimumVersion:(nullable NSString *)minimumVersion {
  self.androidPackageName = androidPackageName;
  self.androidInstallIfNotAvailable = installIfNotAvailable;
  self.androidMinimumVersion = minimumVersion;
}

@end

NS_ASSUME_NONNULL_END
