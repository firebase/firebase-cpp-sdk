/*
 * Copyright 2017 Google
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

#import "auth/src/ios/fake/FIRAuthDataResult.h"

#import "auth/src/ios/fake/FIRUser.h"
#import "auth/src/ios/fake/FIRAdditionalUserInfo.h"

NS_ASSUME_NONNULL_BEGIN

@implementation FIRAuthDataResult

- (instancetype)init {
  return [self initWithTenantID:nil];
}

- (instancetype)initWithTenantID:(nullable NSString *)tenantID {
  self = [super init];
  if (self) {
    _user = [[FIRUser alloc] initWithTenantID:tenantID];
    _additionalUserInfo = [[FIRAdditionalUserInfo alloc] init];
  }
  return self;
}

@end

NS_ASSUME_NONNULL_END
