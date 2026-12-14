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

#import "storage/src/ios/fake/FIRStorageFake.h"

#include <mutex>

NS_ASSUME_NONNULL_BEGIN

@interface FIRStorageObservableTaskFake () {
  std::mutex _mutex;
  BOOL _cancelled;
  BOOL _paused;
  BOOL _completed;
  NSUInteger _nextHandleId;
  NSMutableDictionary<NSString*, void (^)(FIRStorageTaskSnapshot*)>* _progressObservers;
  NSMutableDictionary<NSString*, void (^)(FIRStorageTaskSnapshot*)>* _pauseObservers;
  void (^_Nullable _completionAction)(NSError* _Nullable);
}
@property(nonatomic, readwrite, strong) FIRStorageTaskSnapshotFake* snapshot;
- (instancetype)initWithReference:(FIRStorageReferenceFake*)reference
                 completionAction:(void (^)(NSError* _Nullable))completionAction;
@end

@interface FIRStorageUploadTaskFake ()
@property(nonatomic, readwrite, copy, nullable) NSData* capturedUploadData;
@property(nonatomic, readwrite, copy, nullable) NSURL* capturedUploadFileURL;
@property(nonatomic, readwrite, strong, nullable) FIRStorageMetadata* capturedMetadata;
@end

@interface FIRStorageFake () {
  std::mutex _stateMutex;
  NSPointerArray* _weakTasks;
  NSMutableArray<void (^)(NSError* _Nullable)>* _latchedActions;
  NSData* _Nullable _lastUploadedData;
  NSString* _Nullable _lastUpdatedContentType;
  dispatch_queue_t _bgQueue;
}
- (void)recordWeakTask:(FIRStorageObservableTaskFake*)task;
- (void)recordUploadedData:(NSData*)data;
- (void)recordUpdatedContentType:(nullable NSString*)contentType;
- (void)scheduleBlock:(void (^)(NSError* _Nullable))action;
@end

@implementation FIRStorageTaskSnapshotFake
@end

@implementation FIRStorageListResultFake
@end

@implementation FIRStorageObservableTaskFake

- (instancetype)initWithReference:(FIRStorageReferenceFake*)reference
                 completionAction:(void (^)(NSError* _Nullable))completionAction {
  self = [super init];
  if (self) {
    _progressObservers = [[NSMutableDictionary alloc] init];
    _pauseObservers = [[NSMutableDictionary alloc] init];
    _completionAction = [completionAction copy];
    _snapshot = [[FIRStorageTaskSnapshotFake alloc] init];
    _snapshot.reference = reference;
    _snapshot.status = FIRStorageTaskStatusResume;
    _snapshot.progress = [NSProgress progressWithTotalUnitCount:0];
  }
  return self;
}

- (BOOL)cancelled {
  std::lock_guard<std::mutex> lock(_mutex);
  return _cancelled;
}

- (BOOL)paused {
  std::lock_guard<std::mutex> lock(_mutex);
  return _paused;
}

- (NSUInteger)activeObserverCount {
  std::lock_guard<std::mutex> lock(_mutex);
  return _progressObservers.count + _pauseObservers.count;
}

- (void)enqueue {}

- (void)pause {
  NSArray<void (^)(FIRStorageTaskSnapshot*)>* observers = nil;
  FIRStorageTaskSnapshotFake* snap = nil;
  {
    std::lock_guard<std::mutex> lock(_mutex);
    if (_completed || _paused) return;
    _paused = YES;
    _snapshot.status = FIRStorageTaskStatusPause;
    snap = _snapshot;
    observers = [_pauseObservers.allValues copy];
  }
  for (void (^handler)(FIRStorageTaskSnapshot*) in observers) {
    handler((FIRStorageTaskSnapshot*)snap);
  }
}

- (void)resume {
  std::lock_guard<std::mutex> lock(_mutex);
  if (_completed || !_paused) return;
  _paused = NO;
  _snapshot.status = FIRStorageTaskStatusResume;
}

- (void)cancel {
  void (^action)(NSError* _Nullable) = nil;
  {
    std::lock_guard<std::mutex> lock(_mutex);
    if (_completed) return;
    _cancelled = YES;
    _paused = NO;
    _completed = YES;
    _snapshot.status = FIRStorageTaskStatusFailure;
    action = _completionAction;
    _completionAction = nil;
  }
  if (action != nil) {
    NSError* cancelError = [NSError errorWithDomain:FIRStorageErrorCodeDomain
                                               code:FIRStorageErrorCodeCancelled
                                           userInfo:nil];
    action(cancelError);
  }
}

- (NSString*)observeStatus:(FIRStorageTaskStatus)status
                   handler:(void (^)(FIRStorageTaskSnapshot*))handler {
  std::lock_guard<std::mutex> lock(_mutex);
  NSString* handle = [NSString stringWithFormat:@"obs_%lu", (unsigned long)++_nextHandleId];
  if (status == FIRStorageTaskStatusProgress) {
    _progressObservers[handle] = [handler copy];
  } else if (status == FIRStorageTaskStatusPause) {
    _pauseObservers[handle] = [handler copy];
  }
  return handle;
}

- (void)removeObserverWithHandle:(NSString*)handle {
  if (handle == nil) return;
  std::lock_guard<std::mutex> lock(_mutex);
  [_progressObservers removeObjectForKey:handle];
  [_pauseObservers removeObjectForKey:handle];
}

- (void)removeAllObserversForStatus:(FIRStorageTaskStatus)status {
  std::lock_guard<std::mutex> lock(_mutex);
  if (status == FIRStorageTaskStatusProgress) {
    [_progressObservers removeAllObjects];
  } else if (status == FIRStorageTaskStatusPause) {
    [_pauseObservers removeAllObjects];
  }
}

- (void)removeAllObservers {
  std::lock_guard<std::mutex> lock(_mutex);
  [_progressObservers removeAllObjects];
  [_pauseObservers removeAllObjects];
}

- (void)emitProgressCompleted:(int64_t)completed total:(int64_t)total {
  NSArray<void (^)(FIRStorageTaskSnapshot*)>* observers = nil;
  FIRStorageTaskSnapshotFake* snap = nil;
  {
    std::lock_guard<std::mutex> lock(_mutex);
    if (_completed) return;
    NSProgress* progress = [NSProgress progressWithTotalUnitCount:total];
    progress.completedUnitCount = completed;
    _snapshot.progress = progress;
    _snapshot.status = FIRStorageTaskStatusProgress;
    snap = _snapshot;
    observers = [_progressObservers.allValues copy];
  }
  for (void (^handler)(FIRStorageTaskSnapshot*) in observers) {
    handler((FIRStorageTaskSnapshot*)snap);
  }
}

- (void)finishManuallyWithError:(nullable NSError*)error {
  void (^action)(NSError* _Nullable) = nil;
  {
    std::lock_guard<std::mutex> lock(_mutex);
    if (_completed) return;
    _completed = YES;
    _snapshot.status =
        error == nil ? FIRStorageTaskStatusSuccess : FIRStorageTaskStatusFailure;
    action = _completionAction;
    _completionAction = nil;
  }
  if (action != nil) {
    action(error);
  }
}

@end

@implementation FIRStorageDownloadTaskFake
@end

@implementation FIRStorageUploadTaskFake
@end

@implementation FIRStorageReferenceFake

- (instancetype)initWithStorage:(FIRStorageFake*)storage
                         bucket:(NSString*)bucket
                       fullPath:(NSString*)fullPath {
  self = [super init];
  if (self) {
    _storage = storage;
    _bucket = [bucket copy];
    NSString* trimmed = [fullPath stringByTrimmingCharactersInSet:
                                      [NSCharacterSet characterSetWithCharactersInString:@"/"]];
    _fullPath = [trimmed copy];
    _name = [trimmed lastPathComponent] ?: @"";
  }
  return self;
}

- (FIRStorageReferenceFake*)root {
  return [[FIRStorageReferenceFake alloc] initWithStorage:_storage
                                                   bucket:_bucket
                                                 fullPath:@""];
}

- (nullable FIRStorageReferenceFake*)parent {
  if (_fullPath.length == 0) return nil;
  NSString* parentPath = [_fullPath stringByDeletingLastPathComponent];
  return [[FIRStorageReferenceFake alloc] initWithStorage:_storage
                                                   bucket:_bucket
                                                 fullPath:parentPath];
}

- (FIRStorageReferenceFake*)child:(NSString*)path {
  NSString* trimmed = [path stringByTrimmingCharactersInSet:
                                [NSCharacterSet characterSetWithCharactersInString:@"/"]];
  NSString* combined =
      _fullPath.length == 0 ? trimmed
                            : [NSString stringWithFormat:@"%@/%@", _fullPath, trimmed];
  return [[FIRStorageReferenceFake alloc] initWithStorage:_storage
                                                   bucket:_bucket
                                                 fullPath:combined];
}

- (FIRStorageMetadata*)makeMetadataWithContentType:(nullable NSString*)contentType
                                              size:(int64_t)size {
  NSMutableDictionary<NSString*, NSObject*>* dict = [@{
    @"bucket" : _bucket ?: @"",
    @"name" : _fullPath ?: @"",
    @"size" : @(size),
    @"contentType" : contentType ?: @"application/octet-stream",
  } mutableCopy];
  return [[FIRStorageMetadata alloc] initWithDictionary:dict];
}

- (FIRStorageUploadTaskFake*)
       putData:(NSData*)uploadData
      metadata:(nullable FIRStorageMetadata*)metadata
    completion:(nullable void (^)(FIRStorageMetadata* _Nullable,
                                  NSError* _Nullable))completion {
  NSData* dataCopy = [uploadData copy];
  NSString* contentType = [metadata.contentType copy];
  [_storage recordUploadedData:dataCopy];

  __weak FIRStorageReferenceFake* weakSelf = self;
  __block FIRStorageUploadTaskFake* task = nil;
  void (^complete)(NSError* _Nullable) = ^(NSError* _Nullable overrideErr) {
    FIRStorageReferenceFake* strongSelf = weakSelf;
    NSError* err = overrideErr ?: strongSelf.storage.nextError;
    if (completion != nil) {
      if (err != nil) {
        completion(nil, err);
      } else {
        FIRStorageMetadata* resultMeta =
            [strongSelf makeMetadataWithContentType:contentType
                                               size:static_cast<int64_t>(dataCopy.length)];
        completion(resultMeta, nil);
      }
    }
  };

  task = [[FIRStorageUploadTaskFake alloc] initWithReference:self completionAction:complete];
  task.capturedUploadData = dataCopy;
  task.capturedMetadata = metadata;
  [_storage recordWeakTask:task];

  __weak FIRStorageUploadTaskFake* weakTask = task;
  [_storage scheduleBlock:^(NSError* _Nullable err) {
    [weakTask finishManuallyWithError:err];
  }];
  return task;
}

- (FIRStorageUploadTaskFake*)
       putFile:(NSURL*)fileURL
      metadata:(nullable FIRStorageMetadata*)metadata
    completion:(nullable void (^)(FIRStorageMetadata* _Nullable,
                                  NSError* _Nullable))completion {
  NSString* contentType = [metadata.contentType copy];
  NSData* fileBytes = [NSData dataWithContentsOfURL:fileURL];
  if (fileBytes != nil) {
    [_storage recordUploadedData:fileBytes];
  }

  __weak FIRStorageReferenceFake* weakSelf = self;
  void (^complete)(NSError* _Nullable) = ^(NSError* _Nullable overrideErr) {
    FIRStorageReferenceFake* strongSelf = weakSelf;
    NSError* err = overrideErr ?: strongSelf.storage.nextError;
    if (completion != nil) {
      if (err != nil) {
        completion(nil, err);
      } else {
        FIRStorageMetadata* resultMeta =
            [strongSelf makeMetadataWithContentType:contentType
                                               size:static_cast<int64_t>(fileBytes.length)];
        completion(resultMeta, nil);
      }
    }
  };

  FIRStorageUploadTaskFake* task =
      [[FIRStorageUploadTaskFake alloc] initWithReference:self completionAction:complete];
  task.capturedUploadFileURL = fileURL;
  task.capturedMetadata = metadata;
  [_storage recordWeakTask:task];

  __weak FIRStorageUploadTaskFake* weakTask = task;
  [_storage scheduleBlock:^(NSError* _Nullable err) {
    [weakTask finishManuallyWithError:err];
  }];
  return task;
}

- (FIRStorageDownloadTaskFake*)
    dataWithMaxSize:(int64_t)maxSize
         completion:(void (^)(NSData* _Nullable, NSError* _Nullable))completion {
  NSData* payload = [_storage.cannedDownloadData copy] ?: [NSData data];
  __weak FIRStorageFake* weakStorage = _storage;
  void (^complete)(NSError* _Nullable) = ^(NSError* _Nullable overrideErr) {
    NSError* err = overrideErr ?: weakStorage.nextError;
    if (err != nil) {
      completion(nil, err);
    } else if (static_cast<int64_t>(payload.length) > maxSize) {
      NSError* sizeErr =
          [NSError errorWithDomain:FIRStorageErrorCodeDomain
                              code:FIRStorageErrorCodeDownloadSizeExceeded
                          userInfo:nil];
      completion(nil, sizeErr);
    } else {
      completion(payload, nil);
    }
  };

  FIRStorageDownloadTaskFake* task =
      [[FIRStorageDownloadTaskFake alloc] initWithReference:self completionAction:complete];
  [_storage recordWeakTask:task];

  __weak FIRStorageDownloadTaskFake* weakTask = task;
  [_storage scheduleBlock:^(NSError* _Nullable err) {
    [weakTask finishManuallyWithError:err];
  }];
  return task;
}

- (FIRStorageDownloadTaskFake*)
    writeToFile:(NSURL*)fileURL
     completion:(nullable void (^)(NSURL* _Nullable,
                                   NSError* _Nullable))completion {
  NSData* payload = [_storage.cannedDownloadData copy] ?: [NSData data];
  __weak FIRStorageFake* weakStorage = _storage;
  void (^complete)(NSError* _Nullable) = ^(NSError* _Nullable overrideErr) {
    NSError* err = overrideErr ?: weakStorage.nextError;
    if (completion == nil) return;
    if (err != nil) {
      completion(nil, err);
    } else {
      [payload writeToURL:fileURL atomically:YES];
      completion(fileURL, nil);
    }
  };

  FIRStorageDownloadTaskFake* task =
      [[FIRStorageDownloadTaskFake alloc] initWithReference:self completionAction:complete];
  [_storage recordWeakTask:task];

  __weak FIRStorageDownloadTaskFake* weakTask = task;
  [_storage scheduleBlock:^(NSError* _Nullable err) {
    [weakTask finishManuallyWithError:err];
  }];
  return task;
}

- (void)downloadURLWithCompletion:(void (^)(NSURL* _Nullable,
                                            NSError* _Nullable))completion {
  NSString* urlStr =
      [NSString stringWithFormat:@"https://firebasestorage.googleapis.com/v0/b/%@/o/%@?alt=media",
                                 _bucket, _fullPath];
  __weak FIRStorageFake* weakStorage = _storage;
  [_storage scheduleBlock:^(NSError* _Nullable overrideErr) {
    NSError* err = overrideErr ?: weakStorage.nextError;
    if (err != nil) {
      completion(nil, err);
    } else {
      completion([NSURL URLWithString:urlStr], nil);
    }
  }];
}

- (void)metadataWithCompletion:(void (^)(FIRStorageMetadata* _Nullable,
                                         NSError* _Nullable))completion {
  // Capture self strongly for this one-shot async block: FIRStorageReferenceFake
  // does not retain _latchedActions or GCD blocks, so there is no retain cycle.
  FIRStorageReferenceFake* ref = self;
  [_storage scheduleBlock:^(NSError* _Nullable overrideErr) {
    NSError* err = overrideErr ?: ref.storage.nextError;
    if (err != nil) {
      completion(nil, err);
    } else {
      completion([ref makeMetadataWithContentType:@"text/plain" size:12], nil);
    }
  }];
}

- (void)updateMetadata:(FIRStorageMetadata*)metadata
            completion:(nullable void (^)(FIRStorageMetadata* _Nullable,
                                          NSError* _Nullable))completion {
  NSString* contentType = [metadata.contentType copy];
  [_storage recordUpdatedContentType:contentType];
  FIRStorageReferenceFake* ref = self;
  [_storage scheduleBlock:^(NSError* _Nullable overrideErr) {
    NSError* err = overrideErr ?: ref.storage.nextError;
    if (completion == nil) return;
    if (err != nil) {
      completion(nil, err);
    } else {
      completion([ref makeMetadataWithContentType:contentType size:12], nil);
    }
  }];
}

- (void)deleteWithCompletion:(nullable void (^)(NSError* _Nullable))completion {
  __weak FIRStorageFake* weakStorage = _storage;
  [_storage scheduleBlock:^(NSError* _Nullable overrideErr) {
    NSError* err = overrideErr ?: weakStorage.nextError;
    if (completion != nil) {
      completion(err);
    }
  }];
}

- (void)listWithMaxResults:(int64_t)maxResults
                completion:(void (^)(FIRStorageListResultFake* _Nullable,
                                     NSError* _Nullable))completion {
  [self listWithMaxResults:maxResults pageToken:@"" completion:completion];
}

- (void)listWithMaxResults:(int64_t)maxResults
                 pageToken:(NSString*)pageToken
                completion:(void (^)(FIRStorageListResultFake* _Nullable,
                                     NSError* _Nullable))completion {
  (void)maxResults;
  (void)pageToken;
  FIRStorageReferenceFake* ref = self;
  [_storage scheduleBlock:^(NSError* _Nullable overrideErr) {
    NSError* err = overrideErr ?: ref.storage.nextError;
    if (err != nil) {
      completion(nil, err);
    } else {
      FIRStorageListResultFake* result = [[FIRStorageListResultFake alloc] init];
      result.prefixes = @[ [ref child:@"sub"] ];
      result.items = @[ [ref child:@"item.txt"] ];
      result.pageToken = @"next_tok";
      completion(result, nil);
    }
  }];
}

@end

@implementation FIRStorageFake

- (instancetype)initWithBucket:(NSString*)bucket {
  self = [super init];
  if (self) {
    _bucket = [bucket copy];
    _maxUploadRetryTime = 600.0;
    _maxDownloadRetryTime = 600.0;
    _maxOperationRetryTime = 120.0;
    _deliveryMode = FIRStorageFakeDeliveryModeMainQueueAsync;
    _cannedDownloadData = [@"hello-ios-storage" dataUsingEncoding:NSUTF8StringEncoding];
    _weakTasks = [NSPointerArray weakObjectsPointerArray];
    _latchedActions = [[NSMutableArray alloc] init];
    _bgQueue = dispatch_queue_create("com.firebase.storage.fake.bg",
                                     DISPATCH_QUEUE_CONCURRENT);
  }
  return self;
}

- (NSPointerArray*)weakTasks {
  std::lock_guard<std::mutex> lock(_stateMutex);
  [_weakTasks compact];
  return _weakTasks;
}

- (nullable NSData*)lastUploadedData {
  std::lock_guard<std::mutex> lock(_stateMutex);
  return _lastUploadedData;
}

- (nullable NSString*)lastUpdatedContentType {
  std::lock_guard<std::mutex> lock(_stateMutex);
  return _lastUpdatedContentType;
}

- (void)recordWeakTask:(FIRStorageObservableTaskFake*)task {
  std::lock_guard<std::mutex> lock(_stateMutex);
  [_weakTasks addPointer:(__bridge void*)task];
}

- (void)recordUploadedData:(NSData*)data {
  std::lock_guard<std::mutex> lock(_stateMutex);
  _lastUploadedData = [data copy];
}

- (void)recordUpdatedContentType:(nullable NSString*)contentType {
  std::lock_guard<std::mutex> lock(_stateMutex);
  _lastUpdatedContentType = [contentType copy];
}

- (void)scheduleBlock:(void (^)(NSError* _Nullable))action {
  switch (_deliveryMode) {
    case FIRStorageFakeDeliveryModeSyncInline:
      action(nil);
      break;
    case FIRStorageFakeDeliveryModeMainQueueAsync:
      dispatch_async(dispatch_get_main_queue(), ^{
        action(nil);
      });
      break;
    case FIRStorageFakeDeliveryModeBackgroundQueueAsync:
      dispatch_async(_bgQueue, ^{
        action(nil);
      });
      break;
    case FIRStorageFakeDeliveryModeManualLatch: {
      std::lock_guard<std::mutex> lock(_stateMutex);
      [_latchedActions addObject:[action copy]];
      break;
    }
  }
}

- (void)releaseAllLatchedOperationsWithError:(nullable NSError*)error {
  NSArray<void (^)(NSError* _Nullable)>* actions = nil;
  {
    std::lock_guard<std::mutex> lock(_stateMutex);
    actions = [_latchedActions copy];
    [_latchedActions removeAllObjects];
  }
  for (void (^action)(NSError* _Nullable) in actions) {
    action(error);
  }
}

- (NSUInteger)latchedOperationCount {
  std::lock_guard<std::mutex> lock(_stateMutex);
  return _latchedActions.count;
}

- (FIRStorageReferenceFake*)reference {
  return [[FIRStorageReferenceFake alloc] initWithStorage:self
                                                   bucket:_bucket
                                                 fullPath:@""];
}

- (FIRStorageReferenceFake*)referenceWithPath:(NSString*)path {
  return [[FIRStorageReferenceFake alloc] initWithStorage:self
                                                   bucket:_bucket
                                                 fullPath:path];
}

- (FIRStorageReferenceFake*)referenceForURL:(NSString*)url {
  NSString* path = url;
  NSString* prefix = [NSString stringWithFormat:@"gs://%@/", _bucket];
  if ([url hasPrefix:prefix]) {
    path = [url substringFromIndex:prefix.length];
  }
  return [[FIRStorageReferenceFake alloc] initWithStorage:self
                                                   bucket:_bucket
                                                 fullPath:path];
}

- (void)useEmulatorWithHost:(NSString*)host port:(NSInteger)port {
  (void)host;
  (void)port;
}

@end

NS_ASSUME_NONNULL_END
