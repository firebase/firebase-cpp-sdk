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

#ifndef FIREBASE_STORAGE_SRC_IOS_FAKE_FIR_STORAGE_FAKE_H_
#define FIREBASE_STORAGE_SRC_IOS_FAKE_FIR_STORAGE_FAKE_H_

#import <Foundation/Foundation.h>
#import "FirebaseStorage-Swift.h"

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, FIRStorageFakeDeliveryMode) {
  FIRStorageFakeDeliveryModeMainQueueAsync = 0,
  FIRStorageFakeDeliveryModeBackgroundQueueAsync = 1,
  FIRStorageFakeDeliveryModeSyncInline = 2,
  FIRStorageFakeDeliveryModeManualLatch = 3,
};

@class FIRStorageFake;
@class FIRStorageReferenceFake;
@class FIRStorageTaskSnapshotFake;

@interface FIRStorageObservableTaskFake : NSObject <FIRStorageTaskManagement>
@property(nonatomic, readonly, strong) FIRStorageTaskSnapshotFake* snapshot;
@property(nonatomic, readonly) BOOL cancelled;
@property(nonatomic, readonly) BOOL paused;
@property(nonatomic, readonly) NSUInteger activeObserverCount;

- (NSString*)observeStatus:(FIRStorageTaskStatus)status
                   handler:(void (^)(FIRStorageTaskSnapshot*))handler;
- (void)removeObserverWithHandle:(NSString*)handle;
- (void)removeAllObserversForStatus:(FIRStorageTaskStatus)status;
- (void)removeAllObservers;

// Test controls.
- (void)emitProgressCompleted:(int64_t)completed total:(int64_t)total;
- (void)finishManuallyWithError:(nullable NSError*)error;
@end

@interface FIRStorageDownloadTaskFake : FIRStorageObservableTaskFake
@end

@interface FIRStorageUploadTaskFake : FIRStorageObservableTaskFake
@property(nonatomic, readonly, copy, nullable) NSData* capturedUploadData;
@property(nonatomic, readonly, copy, nullable) NSURL* capturedUploadFileURL;
@property(nonatomic, readonly, strong, nullable) FIRStorageMetadata* capturedMetadata;
@end

@interface FIRStorageTaskSnapshotFake : NSObject
@property(nonatomic, strong, nullable) FIRStorageObservableTaskFake* task;
@property(nonatomic, strong, nullable) FIRStorageMetadata* metadata;
@property(nonatomic, strong, nullable) FIRStorageReferenceFake* reference;
@property(nonatomic, strong, nullable) NSProgress* progress;
@property(nonatomic, strong, nullable) NSError* error;
@property(nonatomic) FIRStorageTaskStatus status;
@end

@interface FIRStorageListResultFake : NSObject
@property(nonatomic, copy) NSArray<FIRStorageReferenceFake*>* prefixes;
@property(nonatomic, copy) NSArray<FIRStorageReferenceFake*>* items;
@property(nonatomic, copy, nullable) NSString* pageToken;
@end

@interface FIRStorageReferenceFake : NSObject
@property(nonatomic, readonly, strong) FIRStorageFake* storage;
@property(nonatomic, readonly, copy) NSString* bucket;
@property(nonatomic, readonly, copy) NSString* fullPath;
@property(nonatomic, readonly, copy) NSString* name;

- (instancetype)initWithStorage:(FIRStorageFake*)storage
                         bucket:(NSString*)bucket
                       fullPath:(NSString*)fullPath;
- (FIRStorageReferenceFake*)root;
- (nullable FIRStorageReferenceFake*)parent;
- (FIRStorageReferenceFake*)child:(NSString*)path;

- (FIRStorageUploadTaskFake*)
       putData:(NSData*)uploadData
      metadata:(nullable FIRStorageMetadata*)metadata
    completion:(nullable void (^)(FIRStorageMetadata* _Nullable,
                                  NSError* _Nullable))completion;
- (FIRStorageUploadTaskFake*)
       putFile:(NSURL*)fileURL
      metadata:(nullable FIRStorageMetadata*)metadata
    completion:(nullable void (^)(FIRStorageMetadata* _Nullable,
                                  NSError* _Nullable))completion;
- (FIRStorageDownloadTaskFake*)
    dataWithMaxSize:(int64_t)maxSize
         completion:(void (^)(NSData* _Nullable, NSError* _Nullable))completion;
- (FIRStorageDownloadTaskFake*)
    writeToFile:(NSURL*)fileURL
     completion:(nullable void (^)(NSURL* _Nullable,
                                   NSError* _Nullable))completion;
- (void)downloadURLWithCompletion:(void (^)(NSURL* _Nullable,
                                            NSError* _Nullable))completion;
- (void)metadataWithCompletion:(void (^)(FIRStorageMetadata* _Nullable,
                                         NSError* _Nullable))completion;
- (void)updateMetadata:(FIRStorageMetadata*)metadata
            completion:(nullable void (^)(FIRStorageMetadata* _Nullable,
                                          NSError* _Nullable))completion;
- (void)deleteWithCompletion:(nullable void (^)(NSError* _Nullable))completion;
- (void)listWithMaxResults:(int64_t)maxResults
                completion:(void (^)(FIRStorageListResultFake* _Nullable,
                                     NSError* _Nullable))completion;
- (void)listWithMaxResults:(int64_t)maxResults
                 pageToken:(NSString*)pageToken
                completion:(void (^)(FIRStorageListResultFake* _Nullable,
                                     NSError* _Nullable))completion;
@end

@interface FIRStorageFake : NSObject
@property(nonatomic) NSTimeInterval maxUploadRetryTime;
@property(nonatomic) NSTimeInterval maxDownloadRetryTime;
@property(nonatomic) NSTimeInterval maxOperationRetryTime;
@property(nonatomic, copy) NSString* bucket;
@property(nonatomic) FIRStorageFakeDeliveryMode deliveryMode;
@property(nonatomic, copy) NSData* cannedDownloadData;
@property(nonatomic, strong, nullable) NSError* nextError;

// Weak tracking of tasks created by this fake (for zero ARC retain-cycle assertions).
@property(nonatomic, readonly) NSPointerArray* weakTasks;
@property(nonatomic, readonly, copy, nullable) NSData* lastUploadedData;
@property(nonatomic, readonly, copy, nullable) NSString* lastUpdatedContentType;

- (instancetype)initWithBucket:(NSString*)bucket;
- (FIRStorageReferenceFake*)reference;
- (FIRStorageReferenceFake*)referenceWithPath:(NSString*)path;
- (FIRStorageReferenceFake*)referenceForURL:(NSString*)url;
- (void)useEmulatorWithHost:(NSString*)host port:(NSInteger)port;

// Releases all manually latched tasks/operations (for ManualLatch mode).
- (void)releaseAllLatchedOperationsWithError:(nullable NSError*)error;
- (NSUInteger)latchedOperationCount;
@end

NS_ASSUME_NONNULL_END

#endif  // FIREBASE_STORAGE_SRC_IOS_FAKE_FIR_STORAGE_FAKE_H_
